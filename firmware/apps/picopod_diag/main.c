// picopod_diag: iPod emulation + USB/iAP diagnostic logger + simulator (Phase 1/2).
//
// Core 1: TinyUSB device stack, iAP protocol, simulated player (time critical).
// Core 0: flash log writer, WLAN/HTTP diagnostics, BOOTSEL button, LED, watchdog.
//
// The image runs from RAM (copy_to_ram). Core 1 never accesses XIP (MPU, common/xip_guard.h),
// so core 0 programs flash without stopping core 1 and the ISO audio stream (common/flash_io.h).

#include <string.h>

#include "board/board.h"
#include "common/xip_guard.h"
#include "config/config.h"
#include "diag/app_iface.h"
#include "diag/wifi_diag.h"
#include "hardware/structs/powman.h"
#include "hardware/watchdog.h"
#include "iap/iap.h"
#include "iap/iap_link.h"
#include "log/flashlog.h"
#include "pico/bootrom.h"
#include "pico/multicore.h"
#include "pico/stdlib.h"
#include "pico/util/queue.h"
#include "sim/player.h"
#include "usb/usb_dev.h"
#include "usb/usb_desc.h"
#include "tusb.h"

#define WATCHDOG_MS        5000
// Below MemManage (priority 0, xip_guard): a fault at the same priority escalates to HardFault, which halts
// without the "MPU FAULT" log. USB is the only interrupt on core 1, so its latency stays the same.
#define USB_IRQ_PRIORITY   0x40
#define HEARTBEAT_US       10000000u
#define REBOOT_DELAY_US    500000u

static config_t cfg;
static queue_t cmd_queue;
// Shared between the cores: 32-bit and flags only, 64-bit accesses are not atomic between the cores.
static volatile uint32_t core1_loops;
static volatile bool reboot_req;                // set by either core; core 0 picks the reboot time
static volatile bool reboot_bootsel;
static uint64_t reboot_at_us;                   // core 0 only

// ---------------------------------------------------------------------------------------
// app_iface.h

bool app_post_cmd(app_cmd_t cmd) {
    uint8_t c = (uint8_t)cmd;
    return queue_try_add(&cmd_queue, &c);
}

bool app_select_preset(uint32_t preset) {
    if (preset >= config_preset_count) return false;
    config_t c = config_from_preset(preset);
    c.wifi = cfg.wifi;   // keep WLAN on, otherwise the change could not be undone remotely
    c.log_ram_only = cfg.log_ram_only;
    if (!config_save(&c)) return false;
    flashlog_printf(PLOG_TEXT, "preset -> %s", config_presets[preset].name);
    app_request_reboot(false);
    return true;
}

bool app_set_log_ram_only(bool ram_only) {
    config_t c = cfg;
    c.log_ram_only = ram_only ? 1 : 0;
    if (!config_save(&c)) return false;
    flashlog_printf(PLOG_TEXT, "log -> %s", ram_only ? "ram only" : "flash");
    app_request_reboot(false);
    return true;
}

void app_request_reboot(bool bootsel) {
    reboot_bootsel = bootsel;
    __dmb();                                    // bootsel flag visible before the request
    reboot_req = true;
}

const config_t *app_config(void) { return &cfg; }
uint32_t app_core1_loops(void) { return core1_loops; }

// ---------------------------------------------------------------------------------------
// Core 1

// Debug hook for the development PC: a General lingo packet with command 0xEE and payload
// "PICO-BOOTSEL" reboots into the USB bootloader. Not part of iAP; no head unit sends it.
static const uint8_t bootsel_magic[] = { 0x00, 0xEE, 'P', 'I', 'C', 'O', '-', 'B', 'O', 'O', 'T', 'S', 'E', 'L' };

static void request_bootsel(void) { app_request_reboot(true); }

static void on_iap_packet(const uint8_t *p, uint16_t len) {
    if (len == sizeof bootsel_magic && memcmp(p, bootsel_magic, len) == 0) {
        flashlog_printf(PLOG_TEXT, "debug: reboot to BOOTSEL requested via HID");
        app_request_reboot(true);
        return;
    }
    iap_on_packet(p, len);
}

static void on_hid_active(bool active) { iap_on_active(active); }

static void handle_cmd(uint8_t c) {
    switch ((app_cmd_t)c) {
        case APP_CMD_PLAY: player_play(); break;
        case APP_CMD_PAUSE: player_pause(); break;
        case APP_CMD_NEXT: player_next(); break;
        case APP_CMD_PREV: player_prev(); break;
        case APP_CMD_USB_RECONNECT:
            flashlog_printf(PLOG_TEXT, "usb reconnect");
            usb_dev_reconnect();
            break;
    }
}

static void core1_main(void) {
    if (!xip_guard_enable()) flashlog_printf(PLOG_TEXT, "core1: MPU guard not available");

    static const usb_dev_hid_cb_t hid_cb = {
        .on_report = iap_link_on_report,
        .on_active = on_hid_active,
        .on_tx_done = iap_link_pump,
        .on_debug_bootsel = request_bootsel,
    };
    iap_init(&cfg);
    iap_link_init(on_iap_packet);
    usb_dev_init(&cfg, &hid_cb, player_fill_pcm);
    irq_set_priority(USBCTRL_IRQ, USB_IRQ_PRIORITY);

    while (true) {
        usb_dev_task();
        iap_link_pump();
        iap_task();
        player_task();
        uint8_t c;
        if (queue_try_remove(&cmd_queue, &c)) handle_cmd(c);
        core1_loops++;
    }
}

// ---------------------------------------------------------------------------------------
// Core 0

static void write_heartbeat(void) {
    const usb_dev_status_t *u = usb_dev_status();
    flashlog_stats_t s = flashlog_get_stats();
    plog_heartbeat_t hb = {
        .uptime_us = time_us_64(),
        .dropped = s.dropped,
        .used_bytes = s.used_bytes,
        .sof_count = 0,
        .iso_packets = u->iso_packets,
    };
    flashlog_write(PLOG_HEARTBEAT, &hb, sizeof hb);
}

static void handle_button(button_event_t ev) {
    static uint16_t button_markers;
    if (ev == BUTTON_SHORT) {
        button_markers++;
        uint8_t a = 0;
        flashlog_write(PLOG_BUTTON, &a, 1);
        flashlog_write2(PLOG_MARKER, &button_markers, 2, "button", 6);
        board_led_blink(1);
    } else if (ev == BUTTON_LONG) {
        uint8_t a = 1;
        flashlog_write(PLOG_BUTTON, &a, 1);
        uint32_t next = (cfg.preset + 1u) % config_preset_count;
        board_led_blink((uint8_t)(next + 1));
        app_select_preset(next);
        reboot_at_us = time_us_64() + 150000u * 2u * (next + 1u) + 500000u;   // let the blinks finish
    }
}

int main(void) {
    uint32_t chip_reset = powman_hw->chip_reset;
    bool wd_reboot = watchdog_enable_caused_reboot();   // timeout only, not picotool/software reboots

    config_load(&cfg);
    flashlog_init(chip_reset, (const uint8_t *)&cfg, sizeof cfg, cfg.log_ram_only != 0);
    flashlog_printf(PLOG_TEXT, "boot fw=%s preset=%s pid=%04X%s%s", FW_VERSION,
                    cfg.preset < config_preset_count ? config_presets[cfg.preset].name : "?",
                    cfg.usb_pid, cfg.log_ram_only ? " log=ram" : "", wd_reboot ? " (WATCHDOG TIMEOUT)" : "");

    player_init();
    queue_init(&cmd_queue, 1, 16);
    multicore_launch_core1(core1_main);   // USB comes up immediately, before WLAN init

    wifi_diag_init(cfg.wifi != 0);
    watchdog_enable(WATCHDOG_MS, true);

    uint64_t last_hb = time_us_64(), last_button = 0, core1_seen_at = time_us_64();
    uint32_t last_core1 = 0;
    while (true) {
        uint64_t now = time_us_64();
        flashlog_task();
        wifi_diag_poll();

        if (now - last_button >= 100000) {
            last_button = now;
            handle_button(board_button_poll());
        }
        board_led_set_mode(usb_dev_status()->hid_active);
        board_led_task();

        if (now - last_hb >= HEARTBEAT_US) {
            last_hb = now;
            write_heartbeat();
        }

        // Feed the watchdog only while core 1 makes progress.
        if (core1_loops != last_core1) { last_core1 = core1_loops; core1_seen_at = now; }
        if (now - core1_seen_at < (WATCHDOG_MS / 2) * 1000u) watchdog_update();

        if (reboot_req && !reboot_at_us) reboot_at_us = now + REBOOT_DELAY_US;
        if (reboot_at_us && now >= reboot_at_us) {
            flashlog_printf(PLOG_TEXT, "reboot%s", reboot_bootsel ? " to BOOTSEL" : "");
            flashlog_flush();
            if (reboot_bootsel) reset_usb_boot(0, 0);
            watchdog_reboot(0, 0, 10);
            while (true) tight_loop_contents();
        }
    }
}

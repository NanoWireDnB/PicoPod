// picopod: iPod emulation towards the head unit, audio from a phone via Bluetooth A2DP (Phase 3).
//
// Core 1: TinyUSB device stack, iAP protocol, player state (time critical); USB audio from bt_audio.
// Core 0: BTstack + CYW43 (poll mode), SBC decoding, flash log writer, BOOTSEL button, LED, watchdog.
// No WLAN. BOOTSEL short press: confirm a new Bluetooth pairing (LED blinks fast), otherwise log marker.
// Diagnostics: flash log (scripts/get-logs.ps1).
//
// The image runs from RAM (copy_to_ram). Core 1 never accesses XIP (MPU, common/xip_guard.h),
// so core 0 programs flash (log, pairing keys) without stopping USB audio (common/flash_io.h).
// Metadata, play state and controls: phone via AVRCP (bt/bt_player.c implements sim/player.h).

#include <string.h>

#include "board/board.h"
#include "bt/bt_audio.h"
#include "bt/bt_player.h"
#include "common/xip_guard.h"
#include "config/config.h"
#include "hardware/structs/powman.h"
#include "hardware/watchdog.h"
#include "iap/iap.h"
#include "iap/iap_link.h"
#include "log/flashlog.h"
#include "pico/bootrom.h"
#include "pico/cyw43_arch.h"
#include "pico/multicore.h"
#include "pico/stdlib.h"
#include "sim/player.h"
#include "usb/usb_dev.h"
#include "tusb.h"

#define WATCHDOG_MS        5000
#define STATS_US           10000000u
#define BT_NAME            "PicoPod"

static config_t cfg;
static volatile uint64_t core1_loops;
static volatile uint64_t reboot_at_us;
static volatile bool reboot_bootsel;

// Core 1 loop timing (diagnostics for missed ISO frames): max duration per part since the last
// report, in us. Written by core 1, read and reset by core 0 (races only lose one sample).
enum { T_LOOP, T_USB, T_LINK, T_IAP, T_PLAYER, T_COUNT };
static volatile uint32_t core1_max_us[T_COUNT];
static volatile uint32_t core1_slow_loops;      // loops longer than 500 us

static void request_reboot(bool bootsel) {
    reboot_bootsel = bootsel;
    reboot_at_us = time_us_64() + 500000;
}

// ---------------------------------------------------------------------------------------
// Core 1

// Debug hook for the development PC (same as picopod_diag): General lingo command 0xEE with payload
// "PICO-BOOTSEL" reboots into the USB bootloader. Not part of iAP; no head unit sends it.
static const uint8_t bootsel_magic[] = { 0x00, 0xEE, 'P', 'I', 'C', 'O', '-', 'B', 'O', 'O', 'T', 'S', 'E', 'L' };

static void request_bootsel(void) { request_reboot(true); }

static void on_iap_packet(const uint8_t *p, uint16_t len) {
    if (len == sizeof bootsel_magic && memcmp(p, bootsel_magic, len) == 0) {
        flashlog_printf(PLOG_TEXT, "debug: reboot to BOOTSEL requested via HID");
        request_reboot(true);
        return;
    }
    iap_on_packet(p, len);
}

static void on_hid_active(bool active) { iap_on_active(active); }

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
    usb_dev_init(&cfg, &hid_cb, bt_audio_fill_pcm);
    irq_set_priority(USBCTRL_IRQ, PICO_HIGHEST_IRQ_PRIORITY);

    while (true) {
        uint32_t t0 = time_us_32();
        usb_dev_task();
        uint32_t t1 = time_us_32();
        iap_link_pump();
        uint32_t t2 = time_us_32();
        iap_task();
        uint32_t t3 = time_us_32();
        player_task();
        uint32_t t4 = time_us_32();
        uint32_t d[T_COUNT] = { t4 - t0, t1 - t0, t2 - t1, t3 - t2, t4 - t3 };
        for (int i = 0; i < T_COUNT; i++) if (d[i] > core1_max_us[i]) core1_max_us[i] = d[i];
        if (d[T_LOOP] > 500) core1_slow_loops++;
        core1_loops++;
    }
}

// ---------------------------------------------------------------------------------------
// Core 0

static void log_core1_timing(void) {
    flashlog_printf(PLOG_TEXT, "core1 max us: loop %lu usb %lu link %lu iap %lu player %lu, slow loops %lu",
                    (unsigned long)core1_max_us[T_LOOP], (unsigned long)core1_max_us[T_USB],
                    (unsigned long)core1_max_us[T_LINK], (unsigned long)core1_max_us[T_IAP],
                    (unsigned long)core1_max_us[T_PLAYER], (unsigned long)core1_slow_loops);
    for (int i = 0; i < T_COUNT; i++) core1_max_us[i] = 0;
    core1_slow_loops = 0;
}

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

// Short press: confirm a pending Bluetooth pairing, otherwise numbered log marker.
// No long press action: the USB profile is set by flash.ps1 -Preset only (no accidental change in the car).
static void handle_button(button_event_t ev) {
    static uint16_t button_markers;
    if (ev != BUTTON_SHORT) return;
    uint8_t a = 0;
    flashlog_write(PLOG_BUTTON, &a, 1);
    if (bt_audio_pairing_confirm()) {
        board_led_blink(2);
        return;
    }
    button_markers++;
    flashlog_write2(PLOG_MARKER, &button_markers, 2, "button", 6);
    board_led_blink(1);
}

int main(void) {
    uint32_t chip_reset = powman_hw->chip_reset;
    bool wd_reboot = watchdog_enable_caused_reboot();   // timeout only, not picotool/software reboots

    config_load(&cfg);
    flashlog_init(chip_reset, (const uint8_t *)&cfg, sizeof cfg, cfg.log_ram_only != 0);
    flashlog_printf(PLOG_TEXT, "boot fw=%s app=picopod preset=%s pid=%04X%s%s", FW_VERSION,
                    cfg.preset < config_preset_count ? config_presets[cfg.preset].name : "?",
                    cfg.usb_pid, cfg.log_ram_only ? " log=ram" : "", wd_reboot ? " (WATCHDOG TIMEOUT)" : "");

    player_init();
    multicore_launch_core1(core1_main);   // USB comes up immediately, before the CYW43 firmware load

    // USB/iAP (core 1) keep working for the head unit even if Bluetooth setup fails.
    if (cyw43_arch_init() != 0) flashlog_printf(PLOG_TEXT, "cyw43 init failed");
    else if (!bt_audio_init(BT_NAME) || !bt_player_init()) flashlog_printf(PLOG_TEXT, "bt init failed");
    else bt_audio_power_on();
    watchdog_enable(WATCHDOG_MS, true);

    uint64_t last_stats = time_us_64(), last_button = 0, last_core1 = 0, core1_seen_at = time_us_64();
    while (true) {
        uint64_t now = time_us_64();
        cyw43_arch_poll();                  // BTstack run loop, CYW43 bus
        bt_audio_task();
        bt_player_task();
        flashlog_task();

        if (now - last_button >= 100000) {
            last_button = now;
            handle_button(board_button_poll());
        }
        board_led_set_mode(usb_dev_status()->hid_active);
        board_led_set_fast_blink(bt_audio_pairing_pending());
        board_led_task();

        if (now - last_stats >= STATS_US) {
            last_stats = now;
            write_heartbeat();
            bt_audio_log_stats();
            log_core1_timing();
        }

        // Feed the watchdog only while core 1 makes progress.
        if (core1_loops != last_core1) { last_core1 = core1_loops; core1_seen_at = now; }
        if (now - core1_seen_at < (WATCHDOG_MS / 2) * 1000u) watchdog_update();

        if (reboot_at_us && now >= reboot_at_us) {
            flashlog_printf(PLOG_TEXT, "reboot%s", reboot_bootsel ? " to BOOTSEL" : "");
            flashlog_flush();
            if (reboot_bootsel) reset_usb_boot(0, 0);
            watchdog_reboot(0, 0, 10);
            while (true) tight_loop_contents();
        }
    }
}

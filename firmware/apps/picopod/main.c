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
// Below MemManage (priority 0, xip_guard): a fault at the same priority escalates to HardFault, which halts
// without the "MPU FAULT" log. USB is the only interrupt on core 1, so its latency stays the same.
#define USB_IRQ_PRIORITY   0x40
#define STATS_US           10000000u
#define BT_NAME            "PicoPod"
#define REBOOT_DELAY_US    500000u

static config_t cfg;
// Core 1 -> core 0. 32-bit only: 64-bit accesses are not atomic between the cores.
static volatile uint32_t core1_loops;
static volatile bool reboot_req;                // core 1 sets it once; core 0 picks the reboot time
static volatile bool reboot_bootsel;

// Core 1 loop timing (diagnostics for missed ISO frames): max duration per part since the last
// report, in us. Written by core 1, read and reset by core 0 (races only lose one sample).
enum { T_LOOP, T_USB, T_LINK, T_IAP, T_PLAYER, T_COUNT };
static volatile uint32_t core1_max_us[T_COUNT];
static volatile uint32_t core1_slow_loops;      // loops longer than 500 us

// Stack high-water marks (diagnostics): free stack is filled with a pattern at boot and scanned from the bottom.
// The fill starts at the end of the scratch sections (never their content), below the reserved stack size, so an
// overflow beyond the reservation is visible too (that showed core 1 exceeding its former 2 KiB, 2026-12-05).
#define STACK_FILL_WORD    0x5A5AA5A5u
#define STACK_FILL_GAP_BYTES 64u                  // kept free below the current SP while filling core 0
extern uint32_t __scratch_x_end__, __StackOneTop, __scratch_y_end__, __StackTop;

static void stack_fill(uint32_t *from, uint32_t *to) {
    for (volatile uint32_t *p = from; p < to; p++) *p = STACK_FILL_WORD;
}

// Bytes between the first overwritten word and the stack top.
static uint32_t stack_used_bytes(const uint32_t *bottom, const uint32_t *top) {
    const volatile uint32_t *p = bottom;
    while (p < top && *p == STACK_FILL_WORD) p++;
    return (uint32_t)((const uint8_t *)top - (const uint8_t *)p);
}

// Core 0, before core 1 starts: core 1's stack region holds no frames yet.
static void stack_fill_core1(void) { stack_fill(&__scratch_x_end__, &__StackOneTop); }

// Core 0: everything below the current SP is unused (IRQ frames only exist while a handler runs).
static void stack_fill_core0(void) {
    uint32_t sp;
    __asm volatile("mov %0, sp" : "=r"(sp));
    stack_fill(&__scratch_y_end__, (uint32_t *)(sp - STACK_FILL_GAP_BYTES));
}

static void request_reboot(bool bootsel) {
    reboot_bootsel = bootsel;
    __dmb();                                    // bootsel flag visible before the request
    reboot_req = true;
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
    irq_set_priority(USBCTRL_IRQ, USB_IRQ_PRIORITY);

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
    flashlog_printf(PLOG_TEXT, "core1 max us: loop %lu usb %lu link %lu iap %lu player %lu, slow loops %lu, "
                    "stack c0 %lu c1 %lu",
                    (unsigned long)core1_max_us[T_LOOP], (unsigned long)core1_max_us[T_USB],
                    (unsigned long)core1_max_us[T_LINK], (unsigned long)core1_max_us[T_IAP],
                    (unsigned long)core1_max_us[T_PLAYER], (unsigned long)core1_slow_loops,
                    (unsigned long)stack_used_bytes(&__scratch_y_end__, &__StackTop),
                    (unsigned long)stack_used_bytes(&__scratch_x_end__, &__StackOneTop));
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
    stack_fill_core0();
    uint32_t chip_reset = powman_hw->chip_reset;
    bool wd_reboot = watchdog_enable_caused_reboot();   // timeout only, not picotool/software reboots

    config_load(&cfg);
    // Log off (default): no RAM-only log, nobody reads it here (picopod_diag shows its counters on the web page).
    // Without init every log call returns at once, also in the USB IRQ (code review 2, 2026-12-06).
    if (!cfg.log_ram_only) flashlog_init(chip_reset, (const uint8_t *)&cfg, sizeof cfg, false);
    flashlog_printf(PLOG_TEXT, "boot fw=%s app=picopod preset=%s pid=%04X%s%s", FW_VERSION,
                    cfg.preset < config_preset_count ? config_presets[cfg.preset].name : "?",
                    cfg.usb_pid, cfg.log_ram_only ? " log=ram" : "", wd_reboot ? " (WATCHDOG TIMEOUT)" : "");

    player_init();
    stack_fill_core1();
    multicore_launch_core1(core1_main);   // USB comes up immediately, before the CYW43 firmware load

    // Before the CYW43/Bluetooth init (~1 s, boot log 2026-12-06): a hang there, or a core 1 fault meanwhile,
    // must reset the device too. Not fed during the init, well below WATCHDOG_MS.
    watchdog_enable(WATCHDOG_MS, true);

    // USB/iAP (core 1) keep working for the head unit even if Bluetooth setup fails.
    if (cyw43_arch_init() != 0) flashlog_printf(PLOG_TEXT, "cyw43 init failed");
    else if (!bt_audio_init(BT_NAME) || !bt_player_init()) flashlog_printf(PLOG_TEXT, "bt init failed");
    else bt_audio_power_on();

    uint64_t last_stats = time_us_64(), last_button = 0, core1_seen_at = time_us_64(), reboot_at_us = 0;
    uint32_t last_core1 = 0;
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

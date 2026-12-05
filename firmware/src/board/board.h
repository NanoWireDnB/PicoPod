// Board helpers for core 0: BOOTSEL button sampling and the CYW43 LED.
#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    BUTTON_NONE = 0,
    BUTTON_SHORT,     // released after < 1.5 s
    BUTTON_LONG,      // held for >= 3 s (reported once while held)
} button_event_t;

// Samples the BOOTSEL button (core 0 only, interrupts off for ~10 us). Call every ~50-100 ms.
button_event_t board_button_poll(void);

// LED (requires cyw43 initialised). Pattern is evaluated in board_led_task().
void board_led_set_mode(bool on_steady);
void board_led_blink(uint8_t count);
// Fast blink (5 Hz) while on; takes precedence over the steady/1 Hz mode, not over board_led_blink().
void board_led_set_fast_blink(bool on);
void board_led_task(void);

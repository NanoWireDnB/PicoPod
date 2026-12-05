// BOOTSEL button read at runtime: based on pico-examples picoboard/button (BSD-3-Clause).
// The read disables flash access (QSPI CS overridden). In the copy_to_ram build core 1 never
// touches XIP (xip_guard), so disabling core 0 interrupts is sufficient. flash_safe_execute is
// not usable: core 1 is no multicore lockout victim and it returns NOT_PERMITTED.
#include "board.h"

#include "hardware/gpio.h"
#include "hardware/structs/ioqspi.h"
#include "hardware/structs/sio.h"
#include "hardware/sync.h"
#include "pico/cyw43_arch.h"
#include "pico/platform.h"
#include "pico/time.h"

#if !PICO_COPY_TO_RAM
#error "board_button_poll requires a copy_to_ram binary (see comment above)"
#endif

static void __no_inline_not_in_flash_func(read_bootsel)(void *param) {
    const uint CS_PIN_INDEX = 1;
    hw_write_masked(&ioqspi_hw->io[CS_PIN_INDEX].ctrl,
                    GPIO_OVERRIDE_LOW << IO_QSPI_GPIO_QSPI_SS_CTRL_OEOVER_LSB,
                    IO_QSPI_GPIO_QSPI_SS_CTRL_OEOVER_BITS);
    for (volatile int i = 0; i < 1000; ++i);
    *(bool *)param = !(sio_hw->gpio_hi_in & SIO_GPIO_HI_IN_QSPI_CSN_BITS);
    hw_write_masked(&ioqspi_hw->io[CS_PIN_INDEX].ctrl,
                    GPIO_OVERRIDE_NORMAL << IO_QSPI_GPIO_QSPI_SS_CTRL_OEOVER_LSB,
                    IO_QSPI_GPIO_QSPI_SS_CTRL_OEOVER_BITS);
}

button_event_t board_button_poll(void) {
    static uint64_t down_since;
    static bool long_reported;
    bool pressed = false;
    if (get_core_num() != 0) return BUTTON_NONE;
    uint32_t irq = save_and_disable_interrupts();
    read_bootsel(&pressed);
    restore_interrupts(irq);

    uint64_t now = time_us_64();
    if (pressed) {
        if (!down_since) { down_since = now; long_reported = false; }
        if (!long_reported && now - down_since >= 3000000) { long_reported = true; return BUTTON_LONG; }
        return BUTTON_NONE;
    }
    button_event_t ev = BUTTON_NONE;
    if (down_since && !long_reported && now - down_since >= 50000 && now - down_since < 1500000) ev = BUTTON_SHORT;
    down_since = 0;
    return ev;
}

static bool steady;
static bool fast;
static uint8_t blinks_left;
static uint64_t next_toggle_us;
static bool led_state;

void board_led_set_mode(bool on_steady) { steady = on_steady; }

void board_led_set_fast_blink(bool on) {
    if (on && !fast) next_toggle_us = 0;   // react immediately
    fast = on;
}

void board_led_blink(uint8_t count) { blinks_left = (uint8_t)(count * 2); next_toggle_us = 0; }

void board_led_task(void) {
    uint64_t now = time_us_64();
    if (now < next_toggle_us) return;
    bool want;
    if (blinks_left) {
        blinks_left--;
        want = (blinks_left & 1) != 0;
        next_toggle_us = now + 150000;
    } else if (fast) {
        want = !led_state;          // 5 Hz: request waits for a BOOTSEL press
        next_toggle_us = now + 100000;
    } else if (steady) {
        want = true;
        next_toggle_us = now + 100000;
    } else {
        want = !led_state;          // 1 Hz blink: waiting for the iPod configuration
        next_toggle_us = now + 500000;
    }
    if (want != led_state) {
        led_state = want;
        cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, want);
    }
}

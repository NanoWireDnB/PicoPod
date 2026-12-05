// Toolchain smoke test for pico2_w: blinks the CYW43 LED and prints a counter over USB CDC.
#include <stdio.h>
#include "pico/stdlib.h"
#include "pico/cyw43_arch.h"

int main(void) {
    stdio_init_all();
    if (cyw43_arch_init() != 0) {
        // No LED without CYW43; keep printing so the failure is visible on the host.
        while (true) { printf("hello: cyw43_arch_init failed\n"); sleep_ms(1000); }
    }
    for (uint32_t n = 0;; n++) {
        cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, n & 1);
        printf("hello %s tick %lu\n", FW_VERSION, (unsigned long)n);
        sleep_ms(500);
    }
}

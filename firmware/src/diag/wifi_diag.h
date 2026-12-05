// WLAN diagnostic access point with a minimal HTTP interface (core 0, lwIP poll mode).
#pragma once

#include <stdbool.h>

// Initialises the CYW43 chip (also needed for the LED). Starts the AP if enable_ap.
bool wifi_diag_init(bool enable_ap);

// Drives lwIP/cyw43; call from the core 0 main loop.
void wifi_diag_poll(void);

bool wifi_diag_ap_running(void);

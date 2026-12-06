// Actions the diagnostic interfaces (HTTP, button) may trigger. Implemented by the app.
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "config/config.h"

typedef enum {
    APP_CMD_PLAY = 1,
    APP_CMD_PAUSE,
    APP_CMD_NEXT,
    APP_CMD_PREV,
    APP_CMD_USB_RECONNECT,
} app_cmd_t;

// Queues a command for the USB core (player / USB state is owned by core 1).
bool app_post_cmd(app_cmd_t cmd);

// Saves the preset as active config and reboots (after the HTTP response is sent).
// WLAN and log mode of the current config are kept.
bool app_select_preset(uint32_t preset);

// Saves the log mode (true: RAM only, no flash writes) and reboots.
bool app_set_log_ram_only(bool ram_only);

// Reboots after ~500 ms; bootsel=true enters the USB bootloader (UF2/picotool).
void app_request_reboot(bool bootsel);

const config_t *app_config(void);
uint32_t app_core1_loops(void);

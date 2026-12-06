// Phone as music player via AVRCP (picopod). Implements sim/player.h for the iAP code on core 1:
// metadata, play state and position come from the phone, iAP commands go to the phone.
//
// Core 0: BTstack AVRCP controller, phone identification (Device ID record), status polling.
// Core 1: player.h API; reads a consistent local copy of the shared state, posts commands.
#pragma once

#include <stdbool.h>

typedef enum {
    BT_PHONE_UNKNOWN = 0,
    BT_PHONE_OTHER   = 1,   // Device ID vendor not Apple (Android phones)
    BT_PHONE_APPLE   = 2,   // Device ID vendor Apple (0x004C Bluetooth SIG / 0x05AC USB-IF)
} bt_phone_type_t;

// Registers AVRCP controller and SDP record. Core 0, after bt_audio_init() and
// before bt_audio_power_on(). player_init() must have run before core 1 starts.
bool bt_player_init(void);

// Follows the active phone (bt_audio_active_phone), executes queued commands from core 1 and polls the
// play status. Core 0 main loop.
void bt_player_task(void);

// Identified phone of the current connection (core 0).
bt_phone_type_t bt_player_phone_type(void);

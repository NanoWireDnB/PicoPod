// Bluetooth A2DP sink (SBC) feeding the USB audio stream.
//
// Core 0: BTstack (run loop via cyw43_arch_poll), SBC decoding and resampling into a PCM ring.
// Core 1: bt_audio_fill_pcm() as usb_dev PCM source.
// Drift between phone clock and USB (head unit) clock is compensated by resampling, controlled
// by the ring fill level (scheme of BTstack example/a2dp_sink_demo.c).
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "bluetooth.h"

// Sets up pairing storage, L2CAP/SDP, A2DP sink and GAP. Requires cyw43_arch_init() with Bluetooth
// support. Core 0. Returns false on setup errors. Further profiles may be added before power on.
bool bt_audio_init(const char *local_name);

// Powers on the Bluetooth controller (after all profiles are registered). Core 0.
void bt_audio_power_on(void);

// True while a new pairing waits for confirmation (BOOTSEL). Rejected automatically after 25 s. Core 0.
bool bt_audio_pairing_pending(void);

// Accepts the pending pairing. Returns false if none is pending. Core 0.
bool bt_audio_pairing_confirm(void);

// A2DP cid of the active phone (0: none) and its address in addr. Only one phone is active; a second
// A2DP connection is disconnected. Core 0.
uint16_t bt_audio_active_phone(bd_addr_t addr);

// Housekeeping without incoming audio (stops playout once the ring ran empty). Core 0 main loop.
void bt_audio_task(void);

// Writes a PLOG_BT_AUDIO record while an A2DP connection exists. Core 0, every ~10 s.
void bt_audio_log_stats(void);

// usb_dev PCM source (core 1): interleaved stereo int16, silence while not playing.
// dst must be 4-byte aligned.
void bt_audio_fill_pcm(int16_t *dst, uint32_t frames, uint32_t rate);

// USB device side of the iPod emulation: TinyUSB class driver for the iPod configuration
// (UAC1 audio streaming + iAP HID), vendor requests, mass storage stub and event logging.
// All functions except usb_dev_status() must be called from the USB core (core 1).
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "config/config.h"

typedef struct {
    volatile uint32_t bus_resets;
    volatile uint32_t setups;
    volatile uint32_t suspends;
    volatile uint32_t resumes;
    volatile uint32_t stalls;
    volatile uint32_t vendor_reqs;
    volatile uint8_t  config_value;     // last SET_CONFIGURATION value
    volatile bool     suspended;
    volatile bool     hid_active;       // iPod configuration selected, HID endpoint open
    volatile uint8_t  audio_alt;
    volatile uint32_t sample_rate;
    volatile uint32_t iso_packets;
    volatile uint32_t iso_bytes;
    volatile uint32_t iso_missed;       // frames without a queued packet
    volatile uint32_t iso_restarts;     // iso chain restarted after a failed transfer start
    volatile uint32_t hid_out_reports;
    volatile uint32_t hid_in_reports;
    volatile uint32_t msc_cmds;
} usb_dev_status_t;

// PCM source: fills `frames` interleaved stereo int16 frames at `rate` Hz.
typedef void (*usb_dev_pcm_source_t)(int16_t *dst, uint32_t frames, uint32_t rate);

// Callbacks into the iAP link layer.
typedef struct {
    void (*on_report)(const uint8_t *data, uint16_t len);  // SET_REPORT data (report id first)
    void (*on_active)(bool active);                         // HID interface opened / closed
    void (*on_tx_done)(void);                               // IN report transmitted
    void (*on_debug_bootsel)(void);                         // PC debug request (see usb_dev.c)
} usb_dev_hid_cb_t;

void usb_dev_init(const config_t *cfg, const usb_dev_hid_cb_t *hid_cb, usb_dev_pcm_source_t pcm);
void usb_dev_task(void);
const usb_dev_status_t *usb_dev_status(void);

// Queues one IN report (report id first). Returns false if the endpoint is busy/closed.
bool usb_dev_hid_send(const uint8_t *report, uint16_t len);
bool usb_dev_hid_ready(void);

// Soft disconnect/reconnect (forces the host to re-enumerate).
void usb_dev_reconnect(void);

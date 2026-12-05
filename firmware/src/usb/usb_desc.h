// USB descriptors of the emulated iPod, built at boot from the active config.
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "config/config.h"

// Endpoint and interface numbers (iPod configuration, matching a real device dump).
#define ITF_AUDIO_CTRL    0
#define ITF_AUDIO_STREAM  1
#define ITF_HID           2
#define EP_AUDIO_IN       0x81
#define EP_HID_IN         0x83
#define AUDIO_EP_SIZE     192
#define HID_EP_SIZE       64

// Mass storage configuration (layout CFG_LAYOUT_MSC_IPOD only).
#define MSC_ITF                0
#define MSC_EP_OUT             0x05
#define MSC_EP_IN              0x84

#define MAX_REPORTS       32

typedef struct {
    uint8_t  id;
    uint16_t len;      // report length without report id byte (1 link control + payload)
    bool     in;       // device -> host
} hid_report_def_t;

typedef struct {
    const uint8_t *report_desc;
    uint16_t report_desc_len;
    hid_report_def_t reports[MAX_REPORTS];
    uint8_t report_count;
    uint8_t ipod_config_value;   // bConfigurationValue of the iPod configuration
} usb_desc_info_t;

void usb_desc_init(const config_t *cfg);
const usb_desc_info_t *usb_desc_info(void);

// Returns the matching report definition or NULL.
const hid_report_def_t *usb_desc_find_report(uint8_t id);

// Smallest IN report whose payload fits `payload_len`; the largest IN report otherwise.
const hid_report_def_t *usb_desc_pick_in_report(uint32_t payload_len);

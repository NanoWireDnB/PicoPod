// Persistent test configuration ("profile") stored in its own flash sector.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define CONFIG_VERSION 1u

enum cfg_layout {
    CFG_LAYOUT_IPOD_ONLY = 0,   // configuration #1 = iPod USB Interface (ipod-gadget only_ipod=1)
    CFG_LAYOUT_MSC_IPOD  = 1,   // #1 = mass storage (no medium), #2 = iPod (ipod-gadget default)
};

enum cfg_hid_desc {
    CFG_HID_FULLSPEED = 0,      // ipod-gadget full-speed report descriptor (report ids 1..9)
    CFG_HID_APPLE     = 1,      // report descriptor captured from a real Apple device (ids 1..21)
};

typedef struct __attribute__((packed)) {
    uint8_t  version;           // CONFIG_VERSION
    uint8_t  preset;            // index of the preset this config was derived from
    uint8_t  layout;            // enum cfg_layout
    uint8_t  hid_desc;          // enum cfg_hid_desc
    uint16_t usb_pid;           // Apple product id
    uint8_t  idps;              // 1: accept StartIDPS, 0: answer ACK "unknown id" (pre-IDPS iPod)
    uint8_t  ipod_auth;         // 0: reject GetiPodAuthenticationInfo (Rockbox), 1: oandrew/ipod dummy
    uint8_t  audio;             // 1: audio interfaces present
    uint8_t  wifi;              // 1: WLAN access point enabled
    uint8_t  req_identify_s;    // send RequestIdentify after N s without iAP traffic (0 = never)
    uint8_t  log_ram_only;      // 1: diagnostic log stays in RAM, no flash writes (default); 0: flash log
                                // (flash.ps1 -Log)
    uint8_t  reserved[20];
} config_t;

_Static_assert(sizeof(config_t) == 32, "config_t must stay 32 bytes (log snapshot)");

typedef struct {
    const char *name;
    const char *description;
    config_t cfg;
} config_preset_t;

extern const config_preset_t config_presets[];
extern const uint32_t config_preset_count;

// Loads the newest valid config from flash or the default preset.
void config_load(config_t *out);

// Persists a config (append in sector, erase only when the sector is full).
bool config_save(const config_t *cfg);

// Returns preset index i as config (clamped).
config_t config_from_preset(uint32_t index);

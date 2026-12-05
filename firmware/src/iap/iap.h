// iAP1 protocol handling on the iPod side (accessory = head unit).
// Runs on the USB core; status getters may be read from other cores.
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "config/config.h"

enum iap_auth_state {
    IAP_AUTH_NONE = 0,       // not requested
    IAP_AUTH_CERT_REQ,       // GetDevAuthenticationInfo sent
    IAP_AUTH_CERT_RX,        // receiving certificate sections
    IAP_AUTH_CHALLENGE,      // GetDevAuthenticationSignature sent
    IAP_AUTH_DONE,           // AckDevAuthenticationStatus sent
};

typedef struct {
    volatile uint32_t rx_packets;
    volatile uint32_t tx_packets;
    volatile uint32_t unhandled;
    volatile uint32_t lingoes;          // identified lingo mask
    volatile uint32_t options;
    volatile uint32_t device_id;
    volatile bool     identified;
    volatile bool     idps;             // IDPS session started
    volatile bool     trx;              // transaction ids in use
    volatile uint8_t  auth;             // enum iap_auth_state
    volatile bool     extended_mode;
    volatile uint32_t pb_notify_mask;   // lingo 4 play status notifications
    volatile uint32_t remote_notify_mask; // lingo 3 remote event notifications
    volatile uint32_t acc_sample_rate;  // from TrackNewAudioAttributes sent
    volatile uint32_t cert_len;
    volatile uint16_t last_lingo_cmd;   // (lingo << 8 | cmd low byte) of last RX
    volatile uint8_t  last_lingo;
} iap_status_t;

void iap_init(const config_t *cfg);
void iap_on_active(bool active);
void iap_on_packet(const uint8_t *payload, uint16_t len);
void iap_task(void);
const iap_status_t *iap_status(void);

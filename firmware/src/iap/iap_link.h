// iAP over USB HID: report (de)fragmentation and packet (de)framing.
//
// HID frame: sequence of reports [report id][link control][payload, zero padded].
// Link control (oandrew/ipod hid/hid.go): 0x00 done, 0x02 first of several,
// 0x03 continued + more, 0x01 last continuation.
// Packet: 0x55, length (1 byte, or 0x00 + 2 bytes big endian), payload, checksum
// (two's complement of the sum of length bytes and payload). No 0xFF sync byte over USB.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define IAP_MAX_PACKET 1024u

// Callback for each received, checksum-valid packet payload (lingo, cmd, ...).
typedef void (*iap_link_packet_cb_t)(const uint8_t *payload, uint16_t len);

void iap_link_init(iap_link_packet_cb_t cb);
void iap_link_reset(void);

// HID SET_REPORT data (report id first).
void iap_link_on_report(const uint8_t *data, uint16_t len);

// Queues one packet payload for transmission as its own HID frame.
bool iap_link_send(const uint8_t *payload, uint16_t len);

// Pumps queued reports into the IN endpoint; call after TX completion and periodically.
void iap_link_pump(void);

uint32_t iap_link_tx_queued(void);

// Pure helpers (also used by host-side tests through identical Python code).
uint8_t iap_checksum(const uint8_t *data, uint32_t len);
uint16_t iap_build_packet(uint8_t *out, uint16_t out_size, const uint8_t *payload, uint16_t len);

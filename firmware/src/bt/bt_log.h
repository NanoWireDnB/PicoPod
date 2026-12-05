// PLOG_BT_EVENT record helper for the Bluetooth modules.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "log/flashlog.h"

// Writes event + value, optionally followed by a 6 byte Bluetooth address.
static inline void bt_log_event(uint8_t ev, uint32_t value, const uint8_t *addr) {
    struct __attribute__((packed)) { uint8_t ev; uint32_t value; uint8_t addr[6]; } e = { ev, value, {0} };
    if (addr) memcpy(e.addr, addr, 6);
    flashlog_write(PLOG_BT_EVENT, &e, addr ? sizeof e : 5);
}

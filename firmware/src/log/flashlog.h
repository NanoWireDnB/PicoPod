// Persistent append-only event log in the reserved flash region.
//
// Writers (any core, IRQ context allowed) append records to a RAM ring buffer.
// flashlog_task() (core 0 main loop) programs the ring content into flash page-wise.
// The region is never erased implicitly; when full, new records are dropped and counted.
// RAM-only mode (config log_ram_only, picopod_diag): nothing is programmed, records beyond the ring are dropped.
// Without flashlog_init() every function returns immediately (picopod with the log off).
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "log_types.h"

typedef struct __attribute__((packed)) {
    uint8_t  magic;      // PLOG_RECORD_MAGIC
    uint8_t  type;       // enum plog_type
    uint16_t len;        // payload length
    uint32_t t_us;       // time since boot in us (wraps, see heartbeat)
    uint16_t seq;        // per-session sequence number
    uint16_t crc;        // CRC16-CCITT over header bytes 0..9 and payload
} plog_hdr_t;

typedef struct __attribute__((packed)) {
    char     magic[4];       // "PLOG"
    uint16_t format;         // PLOG_FORMAT_VERSION
    uint16_t reason;         // 0 = boot, 1 = requested new session
    uint32_t session_id;
    uint32_t chip_reset;     // POWMAN_CHIP_RESET register at boot
    uint32_t boot_us;        // time_us_32 at session start
    char     fw_version[32];
    char     build[24];
    uint8_t  config[32];     // raw config snapshot (see config.h)
} plog_session_t;

typedef struct __attribute__((packed)) {
    uint64_t uptime_us;
    uint32_t dropped;        // records dropped (ring full or region full)
    uint32_t used_bytes;     // flash bytes used incl. this session
    uint32_t sof_count;
    uint32_t iso_packets;
} plog_heartbeat_t;

typedef struct {
    uint32_t session_id;
    uint32_t used_bytes;     // bytes used in the flash region
    uint32_t capacity;
    uint32_t pending;        // bytes waiting in RAM ring
    uint32_t dropped;
    uint32_t records;        // records written this session
    bool     full;
    bool     clearing;
    bool     ram_only;       // RAM-only mode active
} flashlog_stats_t;

// Scans the region and starts a new session. Must run before any other core logs.
// ram_only: keep records in RAM and never program flash (audio tests without flash writes).
void flashlog_init(uint32_t chip_reset, const uint8_t *config, uint32_t config_len, bool ram_only);

// Appends a record. Safe from any core and IRQ context. Never blocks on flash.
void flashlog_write(uint8_t type, const void *data, uint32_t len);

// Appends a record whose payload consists of two parts (avoids copies at call sites).
void flashlog_write2(uint8_t type, const void *a, uint32_t alen, const void *b, uint32_t blen);

// Convenience: printf-style text record.
void flashlog_printf(uint8_t type, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

// Programs pending data into flash. Call regularly from the core 0 main loop (flash_io: core 0 only).
void flashlog_task(void);

// Programs all pending data immediately (e.g. before a controlled reboot).
void flashlog_flush(void);

// Starts a new session at the next page boundary (keeps older sessions).
void flashlog_new_session(void);

// Requests erasing the whole used region (performed incrementally by flashlog_task).
void flashlog_request_clear(void);

flashlog_stats_t flashlog_get_stats(void);

// Read-only view of the used region (memory mapped via XIP).
const uint8_t *flashlog_region(uint32_t *used_bytes);

uint16_t flashlog_crc16(uint16_t crc, const uint8_t *data, uint32_t len);

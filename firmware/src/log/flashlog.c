// Persistent append-only event log. See flashlog.h; decoder: tools/plog.py.
//
// Flash format: a sequence of records (plog_hdr_t + payload). Every session starts at a
// 256-byte page boundary with a PLOG_SESSION_START record. Erased bytes (0xFF) after a
// record mean "skip to the next page boundary". Pages are only programmed, never erased
// during normal operation, so no long interrupt-off erase happens while USB is active.
// Partially filled pages are programmed repeatedly with 0xFF in already-written and
// not-yet-written positions; NOR flash keeps bits that are already 0, so this is safe.

#include "flashlog.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "common/flash_io.h"
#include "common/flash_layout.h"
#include "hardware/flash.h"
#include "hardware/sync.h"
#include "pico/time.h"

#ifndef FW_VERSION
#define FW_VERSION "unknown"
#endif

#define PAGE_SIZE           FLASH_PAGE_SIZE
#define RING_SIZE           (32u * 1024u)          // power of two
#define FLUSH_DELAY_US      200000u                // max age of data in RAM before programming
#define FLUSH_PAGES_PER_RUN 4u                     // bounds time spent per flashlog_task call
#define NO_ALIGN            0xFFFFFFFFu

static uint8_t ring[RING_SIZE];
static uint32_t ring_head;          // total bytes ever written into ring
static uint32_t ring_tail;          // total bytes ever consumed from ring
static uint32_t align_at = NO_ALIGN; // ring position where flash must jump to next page
static spin_lock_t *lock;

static uint32_t wp;                 // flash write position (offset inside region)
static uint32_t accepted;           // wp + ring pending + reserved padding
static uint32_t session_id;
static uint16_t seq;
static uint32_t dropped;
static uint32_t records;
static bool full;
static bool clear_requested;
static uint32_t clear_sector;
static uint32_t clear_end;
static uint64_t last_flush_us;
static bool force_flush;
static bool ram_only;               // records stay in RAM, flash is never programmed
static uint32_t boot_chip_reset;
static uint8_t cfg_snapshot[32];

static const uint8_t *const region = (const uint8_t *)(XIP_BASE + FLASH_LOG_OFFSET);

// ---------------------------------------------------------------------------------------
// CRC16-CCITT (poly 0x1021), table driven because records are also written from IRQs.

static uint16_t crc_table[256];
static bool crc_ready;

static void crc_init(void) {
    if (crc_ready) return;
    for (uint32_t i = 0; i < 256; i++) {
        uint16_t c = (uint16_t)(i << 8);
        for (int b = 0; b < 8; b++) c = (c & 0x8000) ? (uint16_t)((c << 1) ^ 0x1021) : (uint16_t)(c << 1);
        crc_table[i] = c;
    }
    crc_ready = true;
}

// Also used by config.c before flashlog_init(), hence the lazy table setup.
uint16_t flashlog_crc16(uint16_t crc, const uint8_t *data, uint32_t len) {
    crc_init();
    while (len--) crc = (uint16_t)((crc << 8) ^ crc_table[((crc >> 8) ^ *data++) & 0xFF]);
    return crc;
}

// ---------------------------------------------------------------------------------------
// Flash access (flash_io: core 0 only, core 1 keeps running)

static bool page_erased(uint32_t page_offset) {
    const uint32_t *w = (const uint32_t *)(region + page_offset);
    for (uint32_t i = 0; i < PAGE_SIZE / 4; i++) {
        if (w[i] != 0xFFFFFFFFu) return false;
    }
    return true;
}

// The used part of the region is a prefix: binary search the first erased page.
static uint32_t find_write_pos(void) {
    uint32_t lo = 0, hi = FLASH_LOG_SIZE / PAGE_SIZE;   // answer in [lo, hi]
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (page_erased(mid * PAGE_SIZE)) hi = mid; else lo = mid + 1;
    }
    return lo * PAGE_SIZE;
}

static bool is_session_record(uint32_t offset, plog_session_t *out) {
    plog_hdr_t h;
    memcpy(&h, region + offset, sizeof h);
    if (h.magic != PLOG_RECORD_MAGIC || h.type != PLOG_SESSION_START || h.len != sizeof(plog_session_t)) return false;
    uint16_t crc = flashlog_crc16(0xFFFF, (const uint8_t *)&h, 10);
    crc = flashlog_crc16(crc, region + offset + sizeof h, h.len);
    if (crc != h.crc) return false;
    memcpy(out, region + offset + sizeof h, sizeof *out);
    return memcmp(out->magic, "PLOG", 4) == 0;
}

static uint32_t find_last_session_id(uint32_t end) {
    plog_session_t s;
    for (uint32_t off = end; off >= PAGE_SIZE;) {
        off -= PAGE_SIZE;
        if (is_session_record(off, &s)) return s.session_id;
    }
    return 0;
}

// ---------------------------------------------------------------------------------------
// Ring buffer

static void ring_copy_in(uint32_t pos, const void *src, uint32_t len) {
    const uint8_t *s = src;
    uint32_t idx = pos & (RING_SIZE - 1);
    uint32_t first = RING_SIZE - idx;
    if (first > len) first = len;
    memcpy(&ring[idx], s, first);
    memcpy(&ring[0], s + first, len - first);
}

static void ring_copy_out(uint32_t pos, uint8_t *dst, uint32_t len) {
    uint32_t idx = pos & (RING_SIZE - 1);
    uint32_t first = RING_SIZE - idx;
    if (first > len) first = len;
    memcpy(dst, &ring[idx], first);
    memcpy(dst + first, &ring[0], len - first);
}

// Appends a record; caller holds the lock.
static bool append_locked(uint8_t type, const void *a, uint32_t alen, const void *b, uint32_t blen) {
    if (alen > PLOG_MAX_PAYLOAD) { alen = PLOG_MAX_PAYLOAD; blen = 0; }
    if (alen + blen > PLOG_MAX_PAYLOAD) blen = PLOG_MAX_PAYLOAD - alen;
    uint32_t total = sizeof(plog_hdr_t) + alen + blen;

    if (full || clear_requested || accepted + total > FLASH_LOG_SIZE ||
        (ring_head - ring_tail) + total > RING_SIZE) {
        if (accepted + total > FLASH_LOG_SIZE) full = true;
        dropped++;
        return false;
    }

    plog_hdr_t h = {
        .magic = PLOG_RECORD_MAGIC, .type = type, .len = (uint16_t)(alen + blen),
        .t_us = time_us_32(), .seq = seq++, .crc = 0,
    };
    uint16_t crc = flashlog_crc16(0xFFFF, (const uint8_t *)&h, 10);
    if (alen) crc = flashlog_crc16(crc, a, alen);
    if (blen) crc = flashlog_crc16(crc, b, blen);
    h.crc = crc;

    ring_copy_in(ring_head, &h, sizeof h);
    if (alen) ring_copy_in(ring_head + sizeof h, a, alen);
    if (blen) ring_copy_in(ring_head + sizeof h + alen, b, blen);
    ring_head += total;
    accepted += total;
    records++;
    return true;
}

static void append_session_locked(uint16_t reason) {
    plog_session_t s;
    memset(&s, 0, sizeof s);
    memcpy(s.magic, "PLOG", 4);
    s.format = PLOG_FORMAT_VERSION;
    s.reason = reason;
    s.session_id = ++session_id;
    s.chip_reset = boot_chip_reset;
    s.boot_us = time_us_32();
    strncpy(s.fw_version, FW_VERSION, sizeof s.fw_version - 1);
    strncpy(s.build, __DATE__ " " __TIME__, sizeof s.build - 1);
    memcpy(s.config, cfg_snapshot, sizeof s.config);
    seq = 0;
    records = 0;
    append_locked(PLOG_SESSION_START, &s, sizeof s, NULL, 0);
}

// ---------------------------------------------------------------------------------------
// Public API

void flashlog_init(uint32_t chip_reset, const uint8_t *config, uint32_t config_len, bool ram_only_mode) {
    crc_init();
    ram_only = ram_only_mode;
    lock = spin_lock_init(spin_lock_claim_unused(true));
    boot_chip_reset = chip_reset;
    if (config_len > sizeof cfg_snapshot) config_len = sizeof cfg_snapshot;
    memcpy(cfg_snapshot, config, config_len);

    wp = find_write_pos();
    accepted = wp;
    session_id = find_last_session_id(wp);
    full = (wp + PAGE_SIZE > FLASH_LOG_SIZE);
    last_flush_us = time_us_64();

    uint32_t irq = spin_lock_blocking(lock);
    append_session_locked(0);
    spin_unlock(lock, irq);
}

void flashlog_write2(uint8_t type, const void *a, uint32_t alen, const void *b, uint32_t blen) {
    if (!lock) return;
    uint32_t irq = spin_lock_blocking(lock);
    append_locked(type, a, alen, b, blen);
    spin_unlock(lock, irq);
}

void flashlog_write(uint8_t type, const void *data, uint32_t len) {
    flashlog_write2(type, data, len, NULL, 0);
}

void flashlog_printf(uint8_t type, const char *fmt, ...) {
    if (!lock) return;                  // not initialized (log off): skip the formatting too
    char buf[160];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((uint32_t)n >= sizeof buf) n = sizeof buf - 1;
    flashlog_write(type, buf, (uint32_t)n);
}

void flashlog_new_session(void) {
    if (!lock) return;
    uint32_t irq = spin_lock_blocking(lock);
    if (align_at == NO_ALIGN && !full && !clear_requested) {
        align_at = ring_head;
        accepted += PAGE_SIZE - 1;   // worst-case padding to the page boundary
        append_session_locked(1);
    }
    spin_unlock(lock, irq);
}

void flashlog_request_clear(void) {
    if (!lock) return;
    uint32_t irq = spin_lock_blocking(lock);
    if (!clear_requested) {
        clear_requested = true;
        clear_sector = 0;
        clear_end = (wp + FLASH_SECTOR_SIZE - 1) / FLASH_SECTOR_SIZE * FLASH_SECTOR_SIZE;
    }
    spin_unlock(lock, irq);
}

static void clear_step(void) {
    if (clear_sector < clear_end) {
        if (!flash_io_erase(FLASH_LOG_OFFSET + clear_sector, FLASH_SECTOR_SIZE)) return;
        clear_sector += FLASH_SECTOR_SIZE;
        return;
    }
    // Done: data queued meanwhile belongs to the erased session and is discarded.
    uint32_t irq = spin_lock_blocking(lock);
    ring_tail = ring_head;
    align_at = NO_ALIGN;
    wp = 0;
    accepted = 0;
    full = false;
    dropped = 0;
    clear_requested = false;
    append_session_locked(2);
    spin_unlock(lock, irq);
}

void flashlog_task(void) {
    static uint8_t page[PAGE_SIZE];

    if (!lock) return;
    if (clear_requested) { clear_step(); return; }   // explicit user request, also in RAM-only mode
    if (ram_only) return;

    for (uint32_t n = 0; n < FLUSH_PAGES_PER_RUN; n++) {
        uint32_t irq = spin_lock_blocking(lock);
        uint32_t head = ring_head, tail = ring_tail, align = align_at;
        spin_unlock(lock, irq);

        if (align == tail && (wp % PAGE_SIZE) != 0) {
            uint32_t pad = PAGE_SIZE - (wp % PAGE_SIZE);
            wp += pad;
            irq = spin_lock_blocking(lock);
            accepted -= (PAGE_SIZE - 1) - pad;
            align_at = NO_ALIGN;
            spin_unlock(lock, irq);
        } else if (align == tail) {
            irq = spin_lock_blocking(lock);
            accepted -= PAGE_SIZE - 1;
            align_at = NO_ALIGN;
            spin_unlock(lock, irq);
        }

        uint32_t pending = head - tail;
        if (align != NO_ALIGN && align > tail && align - tail < pending) pending = align - tail;
        if (pending == 0) return;

        uint32_t page_off = wp % PAGE_SIZE;
        uint32_t room = PAGE_SIZE - page_off;
        uint32_t len = pending < room ? pending : room;
        bool page_complete = (len == room) || (align != NO_ALIGN && tail + len == align);
        if (!page_complete && !force_flush && time_us_64() - last_flush_us < FLUSH_DELAY_US) return;

        memset(page, 0xFF, sizeof page);
        ring_copy_out(tail, page + page_off, len);
        if (!flash_io_program(FLASH_LOG_OFFSET + wp - page_off, page, PAGE_SIZE)) return;

        wp += len;
        last_flush_us = time_us_64();
        irq = spin_lock_blocking(lock);
        ring_tail += len;
        spin_unlock(lock, irq);
    }
}

void flashlog_flush(void) {
    if (!lock) return;
    force_flush = true;
    for (int i = 0; i < 64 && !clear_requested; i++) {
        flashlog_task();
        uint32_t irq = spin_lock_blocking(lock);
        bool empty = ring_head == ring_tail;
        spin_unlock(lock, irq);
        if (empty) break;
    }
    force_flush = false;
}

flashlog_stats_t flashlog_get_stats(void) {
    flashlog_stats_t s = {0};
    if (!lock) return s;
    uint32_t irq = spin_lock_blocking(lock);
    s.session_id = session_id;
    s.used_bytes = wp;
    s.capacity = FLASH_LOG_SIZE;
    s.pending = ring_head - ring_tail;
    s.dropped = dropped;
    s.records = records;
    s.full = full;
    s.clearing = clear_requested;
    s.ram_only = ram_only;
    spin_unlock(lock, irq);
    return s;
}

const uint8_t *flashlog_region(uint32_t *used_bytes) {
    if (used_bytes) *used_bytes = wp;
    return region;
}

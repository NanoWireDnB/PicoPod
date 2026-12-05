// Page handling adapted from pico-sdk src/rp2_common/pico_btstack/btstack_flash_bank.c
// (Copyright (c) 2023 Raspberry Pi (Trading) Ltd., BSD-3-Clause); flash access via flash_io.
#include "bt_flash_bank.h"

#include <string.h>

#include "common/flash_io.h"
#include "common/flash_layout.h"
#include "hardware/flash.h"
#include "hardware/regs/addressmap.h"
#include "log/flashlog.h"
#include "pico/btstack_flash_bank.h"

_Static_assert(PICO_FLASH_BANK_STORAGE_OFFSET == FLASH_BT_OFFSET, "BTstack storage offset differs from flash_layout.h");
_Static_assert(PICO_FLASH_BANK_TOTAL_SIZE == FLASH_BT_SIZE, "BTstack storage size differs from flash_layout.h");

#define BANK_SIZE (FLASH_BT_SIZE / 2)
// Uncached reads: the XIP cache could still hold data from before a program/erase.
#define READ_BASE XIP_NOCACHE_NOALLOC_NOTRANSLATE_BASE

static bool args_ok(int bank, uint32_t offset, uint32_t size) {
    return bank >= 0 && bank <= 1 && offset < BANK_SIZE && size <= BANK_SIZE - offset;
}

static uint32_t bank_start(int bank) { return FLASH_BT_OFFSET + BANK_SIZE * (uint32_t)bank; }

static uint32_t get_size(void *context) { (void)context; return BANK_SIZE; }
static uint32_t get_alignment(void *context) { (void)context; return 1; }

static void bank_erase(void *context, int bank) {
    (void)context;
    if (!args_ok(bank, 0, 0) || !flash_io_erase(bank_start(bank), BANK_SIZE))
        flashlog_printf(PLOG_TEXT, "bt flash bank: erase %d failed", bank);
}

static void bank_read(void *context, int bank, uint32_t offset, uint8_t *buffer, uint32_t size) {
    (void)context;
    if (!args_ok(bank, offset, size)) return;
    memcpy(buffer, (const void *)(READ_BASE + bank_start(bank) + offset), size);
}

// Writes arbitrary byte ranges page-wise; bytes outside the range are re-programmed with their
// current content (programming only clears bits, so unchanged bytes stay valid).
static void bank_write(void *context, int bank, uint32_t offset, const uint8_t *data, uint32_t size) {
    (void)context;
    if (size == 0) return;
    if (!args_ok(bank, offset, size)) {
        flashlog_printf(PLOG_TEXT, "bt flash bank: write %d/%lu/%lu rejected", bank, (unsigned long)offset, (unsigned long)size);
        return;
    }
    uint32_t start = bank_start(bank);
    uint32_t first_page = offset / FLASH_PAGE_SIZE;
    uint32_t last_page = (offset + size + FLASH_PAGE_SIZE - 1) / FLASH_PAGE_SIZE;
    uint32_t in_page = offset % FLASH_PAGE_SIZE;
    uint32_t done = 0;
    for (uint32_t page = first_page; page < last_page; page++) {
        uint8_t page_data[FLASH_PAGE_SIZE];
        uint32_t page_addr = start + page * FLASH_PAGE_SIZE;
        memcpy(page_data, (const void *)(READ_BASE + page_addr), FLASH_PAGE_SIZE);
        uint32_t n = size - done;
        if (n > FLASH_PAGE_SIZE - in_page) n = FLASH_PAGE_SIZE - in_page;
        memcpy(page_data + in_page, data + done, n);
        done += n;
        in_page = 0;
        if (!flash_io_program(page_addr, page_data, FLASH_PAGE_SIZE)) {
            flashlog_printf(PLOG_TEXT, "bt flash bank: program 0x%06lx failed", (unsigned long)page_addr);
            return;
        }
    }
}

static const hal_flash_bank_t instance = { get_size, get_alignment, bank_erase, bank_read, bank_write };

const hal_flash_bank_t *bt_flash_bank_instance(void) { return &instance; }

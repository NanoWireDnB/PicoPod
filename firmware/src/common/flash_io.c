#include "flash_io.h"

#include "common/flash_layout.h"
#include "hardware/flash.h"
#include "hardware/sync.h"
#include "pico/platform.h"

// Without copy_to_ram, code on either core would execute from flash while XIP is disabled.
#if !PICO_COPY_TO_RAM
#error "flash_io requires a copy_to_ram binary (pico_set_binary_type(... copy_to_ram))"
#endif

#define FLASH_TOTAL_SIZE (FLASH_BT_OFFSET + FLASH_BT_SIZE)

static bool range_ok(uint32_t offset, uint32_t len, uint32_t align) {
    return len != 0 && offset % align == 0 && len % align == 0 &&
           offset >= FLASH_FW_MAX_SIZE &&                                    // never touch the image
           offset <= FLASH_TOTAL_SIZE && len <= FLASH_TOTAL_SIZE - offset;   // no overflow of offset + len
}

bool flash_io_program(uint32_t offset, const uint8_t *data, uint32_t len) {
    if (data == NULL || get_core_num() != 0 || !range_ok(offset, len, FLASH_PAGE_SIZE)) return false;
    // Core 0 IRQ handlers are in RAM too; disabling them keeps this conservative and short (~1 ms/page).
    uint32_t irq = save_and_disable_interrupts();
    flash_range_program(offset, data, len);
    restore_interrupts(irq);
    return true;
}

bool flash_io_erase(uint32_t offset, uint32_t len) {
    if (get_core_num() != 0 || !range_ok(offset, len, FLASH_SECTOR_SIZE)) return false;
    uint32_t irq = save_and_disable_interrupts();
    flash_range_erase(offset, len);
    restore_interrupts(irq);
    return true;
}

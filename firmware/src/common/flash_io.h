// Flash program/erase without stopping core 1.
//
// The firmware runs from RAM (copy_to_ram binary) and core 1 never touches XIP (enforced by
// xip_guard). Flash operations therefore only need core 0's interrupts disabled; core 1 keeps
// serving USB/ISO audio. Offsets are relative to XIP_BASE (see flash_layout.h).
#pragma once

#include <stdbool.h>
#include <stdint.h>

// Programs len bytes (multiple of FLASH_PAGE_SIZE, page aligned) at offset.
// Must be called on core 0. Returns false on invalid arguments or wrong core.
bool flash_io_program(uint32_t offset, const uint8_t *data, uint32_t len);

// Erases len bytes (multiple of FLASH_SECTOR_SIZE, sector aligned) at offset.
// Must be called on core 0. Returns false on invalid arguments or wrong core.
bool flash_io_erase(uint32_t offset, uint32_t len);

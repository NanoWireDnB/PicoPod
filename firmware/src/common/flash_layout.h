// Flash partitioning of the 4 MB QSPI flash (offsets relative to XIP_BASE).
//
//   0x000000 .. 0x1FFFFF  firmware image (max 2 MB, checked at build time)
//   0x200000 .. 0x3EFFFF  diagnostic event log (append-only)
//   0x3F0000 .. 0x3F0FFF  persistent configuration (test profile)
//   0x3FD000 .. 0x3FEFFF  BTstack pairing storage, two banks (SDK default with PICO_RP2350_A2_SUPPORTED)
//   0x3FF000 .. 0x3FFFFF  unused (SDK keeps the last sector free on RP2350 A2)
//
// picotool/UF2 only rewrite sectors covered by the image, so the regions above the
// firmware survive regular firmware updates.
#pragma once

#define FLASH_FW_MAX_SIZE     0x200000u
#define FLASH_LOG_OFFSET      0x200000u
#define FLASH_LOG_SIZE        (0x3F0000u - FLASH_LOG_OFFSET)
#define FLASH_CFG_OFFSET      0x3F0000u
#define FLASH_CFG_SIZE        0x1000u
#define FLASH_BT_OFFSET       0x3FD000u   // = PICO_FLASH_BANK_STORAGE_OFFSET (checked in bt_flash_bank.c)
#define FLASH_BT_SIZE         0x2000u     // = PICO_FLASH_BANK_TOTAL_SIZE, two banks

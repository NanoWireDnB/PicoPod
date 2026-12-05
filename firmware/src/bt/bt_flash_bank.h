// BTstack flash bank (pairing / link key storage) on top of flash_io.
//
// Replaces pico_flash_bank_instance(): the SDK version writes via flash_safe_execute, which needs
// core 1 as multicore lockout victim and stalls it. Here core 1 (USB audio) keeps running.
// All functions must be called on core 0 (BTstack run loop).
#pragma once

#include "hal_flash_bank.h"

const hal_flash_bank_t *bt_flash_bank_instance(void);

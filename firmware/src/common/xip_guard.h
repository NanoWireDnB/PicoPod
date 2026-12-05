// MPU guard: forbids XIP (flash) access on the calling core.
//
// flash_io programs flash while core 1 keeps running. That is only safe if core 1 never reads
// or executes from XIP. This guard turns any such access into a MemManage fault instead of a
// rare, timing dependent malfunction: the fault is logged (PLOG_TEXT) and the core halts, so the
// watchdog on core 0 reboots the device.
#pragma once

#include <stdbool.h>

// Configures this core's MPU as whitelist (boot ROM, SRAM, peripherals, SIO) and enables
// MemManage faults. Call once on core 1 before any other work. Returns false if the MPU has
// fewer regions than needed.
bool xip_guard_enable(void);

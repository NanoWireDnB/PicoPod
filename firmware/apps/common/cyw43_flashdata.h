// Force-included (CMakeLists.txt). Keeps the CYW43 firmware blob (~225 KB) in flash in the
// copy_to_ram build: sections named .flashdata* are not copied to RAM by the SDK linker script.
// The blob is only read by core 0 during cyw43 initialisation, before any flash write.
#pragma once

#define CYW43_RESOURCE_ATTRIBUTE __attribute__((aligned(4), section(".flashdata.cyw43_firmware")))

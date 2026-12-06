#include "xip_guard.h"

#include "hardware/exception.h"
#include "hardware/structs/m33.h"
#include "hardware/sync.h"
#include "log/flashlog.h"
#include "log/log_types.h"

#define REGION_COUNT 4u

// MAIR0 attribute indices: 0 = normal memory (write-back), 1 = Device-nGnRE.
#define ATTR_NORMAL 0u
#define ATTR_DEVICE 1u
#define MAIR0_VALUE ((0xFFu << 0) | (0x04u << 8))

#define AP_RW 0x1u   // read/write, any privilege
#define AP_RO 0x3u   // read-only, any privilege

typedef struct {
    uint32_t base;
    uint32_t limit;   // inclusive
    uint32_t ap;
    bool xn;
    uint32_t attr;
} region_t;

// Everything core 1 may touch. XIP (0x10000000-0x1FFFFFFF) is deliberately missing.
// The PPB (0xE0000000+) is always accessible and not covered by the MPU.
static const region_t regions[REGION_COUNT] = {
    // Boot ROM writable on purpose: TinyUSB (rp2040_usb.c hw_endpoint_start_next_buffer) writes EP0's
    // endpoint control through a NULL pointer. The bus ignores ROM writes; read-only would fault.
    { 0x00000000u, 0x00007FFFu, AP_RW, false, ATTR_NORMAL },   // boot ROM
    { 0x20000000u, 0x20081FFFu, AP_RW, false, ATTR_NORMAL },   // SRAM incl. scratch X/Y (code runs here)
    { 0x40000000u, 0x5FFFFFFFu, AP_RW, true,  ATTR_DEVICE },   // APB/AHB peripherals, USB DPRAM, DMA, PIO
    { 0xD0000000u, 0xDFFFFFFFu, AP_RW, true,  ATTR_DEVICE },   // SIO
};

// C part of the fault handler; frame points to the stacked r0-r3, r12, lr, pc, xpsr.
void __attribute__((used)) xip_guard_fault_c(const uint32_t *frame) {
    flashlog_printf(PLOG_TEXT, "MPU FAULT core1 cfsr=%08lX mmfar=%08lX pc=%08lX lr=%08lX",
                    (unsigned long)m33_hw->cfsr, (unsigned long)m33_hw->mmfar,
                    (unsigned long)frame[6], (unsigned long)frame[5]);
    while (true) __wfi();   // core 0 stops feeding the watchdog when core 1 stalls
}

// No RTOS: exceptions always stack on MSP.
static void __attribute__((naked)) memmanage_handler(void) {
    __asm volatile("mrs r0, msp\n"
                   "b xip_guard_fault_c\n");
}

bool xip_guard_enable(void) {
    uint32_t available = (m33_hw->mpu_type & M33_MPU_TYPE_DREGION_BITS) >> M33_MPU_TYPE_DREGION_LSB;
    if (available < REGION_COUNT) return false;

    exception_set_exclusive_handler(MEMMANAGE_EXCEPTION, memmanage_handler);

    m33_hw->mpu_ctrl = 0;
    __dsb();
    __isb();
    m33_hw->mpu_mair[0] = MAIR0_VALUE;
    for (uint32_t i = 0; i < REGION_COUNT; i++) {
        const region_t *r = &regions[i];
        m33_hw->mpu_rnr = i;
        m33_hw->mpu_rbar = (r->base & ~0x1Fu) | (r->ap << M33_MPU_RBAR_AP_LSB) | (r->xn ? M33_MPU_RBAR_XN_BITS : 0);
        m33_hw->mpu_rlar = (r->limit & ~0x1Fu) | (r->attr << M33_MPU_RLAR_ATTRINDX_LSB) | M33_MPU_RLAR_EN_BITS;
    }
    // PRIVDEFENA = 0: no default map, so unlisted addresses (XIP) fault. HFNMIENA = 0 only lifts the MPU
    // in HardFault/NMI: the MemManage handler runs with it (SRAM only) and must have a higher priority
    // than the guarded code, so the USB interrupt runs below 0 (USB_IRQ_PRIORITY in main.c).
    m33_hw->mpu_ctrl = M33_MPU_CTRL_ENABLE_BITS;
    m33_hw->shcsr |= M33_SHCSR_MEMFAULTENA_BITS;
    __dsb();
    __isb();
    return true;
}

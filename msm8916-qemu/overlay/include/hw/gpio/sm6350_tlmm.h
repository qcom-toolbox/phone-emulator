/*
 * Pin controller of the Qualcomm SM6350 and SM7225
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_GPIO_SM6350_TLMM_H
#define HW_GPIO_SM6350_TLMM_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_SM6350_TLMM "sm6350-tlmm"
OBJECT_DECLARE_SIMPLE_TYPE(Sm6350TlmmState, SM6350_TLMM)

#define SM6350_TLMM_SIZE        0x300000
#define SM6350_TLMM_NUM_GPIOS   156

struct Sm6350TlmmState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    qemu_irq irq;
    /* Follow the pins */
    qemu_irq out[SM6350_TLMM_NUM_GPIOS];
    uint32_t regs[SM6350_TLMM_SIZE / 4];
    bool driven[SM6350_TLMM_NUM_GPIOS]; /* By the board, to ... */
    bool level[SM6350_TLMM_NUM_GPIOS];  /* ... this */
    bool is_high[SM6350_TLMM_NUM_GPIOS];
};

#endif

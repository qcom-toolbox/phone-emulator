/*
 * Global clock controller of the Qualcomm SM6350 and SM7225
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_SM6350_GCC_H
#define HW_MISC_SM6350_GCC_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_SM6350_GCC "sm6350-gcc"
OBJECT_DECLARE_SIMPLE_TYPE(Sm6350GccState, SM6350_GCC)

#define SM6350_GCC_SIZE 0x1f0000

struct Sm6350GccState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    uint32_t regs[SM6350_GCC_SIZE / 4];
};

#endif

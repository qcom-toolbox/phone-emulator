/*
 * Qualcomm MSM8916 always-on block: sleep clock counter and PS_HOLD
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_MSM8916_MPM_H
#define HW_MISC_MSM8916_MPM_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_MSM8916_MPM "msm8916-mpm"
OBJECT_DECLARE_SIMPLE_TYPE(Msm8916MpmState, MSM8916_MPM)

/* Unnamed GPIO output: the PS_HOLD line to the PMIC */
struct Msm8916MpmState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    qemu_irq ps_hold_out;
    uint32_t ps_hold;
    uint32_t wdog[3];           /* Control, bark time, bite time */
    int64_t start_ns;
};

#endif

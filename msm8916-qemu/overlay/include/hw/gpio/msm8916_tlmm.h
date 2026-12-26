/*
 * Qualcomm MSM8916 pin controller (TLMM)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_GPIO_MSM8916_TLMM_H
#define HW_GPIO_MSM8916_TLMM_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_MSM8916_TLMM "msm8916-tlmm"
OBJECT_DECLARE_SIMPLE_TYPE(Msm8916TlmmState, MSM8916_TLMM)

#define MSM8916_TLMM_NUM_GPIOS  122

/*
 * Unnamed GPIO inputs and outputs: the pads. An input level of -1 means
 * nothing outside the chip drives the pad, which is also the initial state.
 */
struct Msm8916TlmmState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    qemu_irq irq;
    qemu_irq out[MSM8916_TLMM_NUM_GPIOS];

    int32_t ext[MSM8916_TLMM_NUM_GPIOS];
    uint32_t ctl[MSM8916_TLMM_NUM_GPIOS];
    uint32_t outval[MSM8916_TLMM_NUM_GPIOS];
    uint32_t intr_cfg[MSM8916_TLMM_NUM_GPIOS];
    uint32_t intr_status[MSM8916_TLMM_NUM_GPIOS];
    uint32_t level[MSM8916_TLMM_NUM_GPIOS];
    uint32_t sdc_ctl[2];
};

#endif

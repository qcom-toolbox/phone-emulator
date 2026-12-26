/*
 * Qualcomm MSM8916 Global Clock Controller (GCC)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_MSM8916_GCC_H
#define HW_MISC_MSM8916_GCC_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_MSM8916_GCC "msm8916-gcc"
OBJECT_DECLARE_SIMPLE_TYPE(Msm8916GccState, MSM8916_GCC)

/* Named GPIO output: the graphics processor loses its power */
#define MSM8916_GCC_GPU_OFF     "gpu-off"

#define MSM8916_GCC_MMIO_SIZE   0x80000

struct Msm8916GccState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    uint32_t regs[MSM8916_GCC_MMIO_SIZE / 4];
    qemu_irq sbl_done;
    qemu_irq gpu_off;
};

#endif

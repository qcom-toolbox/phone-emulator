/*
 * Qualcomm MSM8916 RPM control registers
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_MSM8916_RPM_H
#define HW_MISC_MSM8916_RPM_H

#include "hw/core/sysbus.h"
#include "qemu/units.h"
#include "qom/object.h"

#define TYPE_MSM8916_RPM "msm8916-rpm"
OBJECT_DECLARE_SIMPLE_TYPE(Msm8916RpmState, MSM8916_RPM)

#define MSM8916_RPM_MMIO_SIZE   0x7000
#define MSM8916_RPM_WINDOW_SIZE (256 * MiB)
#define MSM8916_RPM_NUM_IPCS    32
#define MSM8916_RPM_NUM_TIMERS  2

/*
 * sysbus MMIO region 0 is the control registers, 1 the window through which
 * the RPM reaches the rest of the SoC.
 * sysbus IRQs 0 and 1 are the timers, to the RPM's own interrupt controller.
 * The named outputs "ipc" pulse when the firmware signals another processor.
 */
#define MSM8916_RPM_IPC         "ipc"

typedef struct Msm8916RpmTimer {
    QEMUTimer *timer;
    qemu_irq irq;
    uint64_t cval;
    uint32_t ctl;
} Msm8916RpmTimer;

struct Msm8916RpmState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    MemoryRegion window;
    Msm8916RpmTimer timer[MSM8916_RPM_NUM_TIMERS];
    qemu_irq ipc[MSM8916_RPM_NUM_IPCS];
    uint32_t regs[MSM8916_RPM_MMIO_SIZE / 4];
};

#endif

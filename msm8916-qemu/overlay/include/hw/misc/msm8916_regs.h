/*
 * MSM8916 configuration blocks without a behavioural model
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_MSM8916_REGS_H
#define HW_MISC_MSM8916_REGS_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_MSM8916_REGS "msm8916-regs"
OBJECT_DECLARE_SIMPLE_TYPE(Msm8916RegsState, MSM8916_REGS)

#define MSM8916_REGS_BLOCKS 32

typedef struct Msm8916RegsBlock {
    Msm8916RegsState *parent;
    MemoryRegion iomem;
    uint32_t *regs;
    uint32_t words;
    int index;
} Msm8916RegsBlock;

#define MSM8916_REGS_NUM_IPCS   32

/* Named GPIO inputs: the GIC has an interrupt for a core, even without power */
#define MSM8916_REGS_WAKE       "wake"
#define MSM8916_REGS_NUM_CORES  4
/* Named GPIO output: a temperature sensor has reached a limit */
#define MSM8916_REGS_TSENS      "tsens"

struct Msm8916RegsState {
    SysBusDevice parent_obj;

    Msm8916RegsBlock block[MSM8916_REGS_BLOCKS];
    /* Signals from the application cores to the other processors */
    qemu_irq ipc[MSM8916_REGS_NUM_IPCS];
    uint32_t wake;
    uint32_t slept;     /* Cores whose last sleep nobody has seen yet */
    QEMUTimer *wake_timer;
    qemu_irq tsens_irq;
    int32_t temperature;    /* Of all of its sensors, in degrees Celsius */
};

#endif

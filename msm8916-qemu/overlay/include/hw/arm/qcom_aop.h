/*
 * Always-on processor (AOP) of Qualcomm chips with RPMh
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_ARM_QCOM_AOP_H
#define HW_ARM_QCOM_AOP_H

#include "hw/arm/armv7m.h"
#include "hw/core/clock.h"
#include "hw/core/sysbus.h"
#include "hw/cpu/cluster.h"
#include "qom/object.h"

#define TYPE_QCOM_AOP "qcom-aop"
OBJECT_DECLARE_SIMPLE_TYPE(QcomAopState, QCOM_AOP)

#define QCOM_AOP_NUM_IRQS   128     /* A guess */

/*
 * Link "memory" is the memory of the chip. Input "start" lets the processor
 * run when it rises. The unnamed inputs are its interrupts.
 */
struct QcomAopState {
    SysBusDevice parent_obj;

    CPUClusterState cluster;
    ARMv7MState armv7m;
    Clock *clock;
    MemoryRegion *memory;
    MemoryRegion view, own, chip, ram;
    bool started;
};

#endif

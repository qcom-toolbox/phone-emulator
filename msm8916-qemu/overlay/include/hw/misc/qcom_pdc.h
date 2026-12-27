/*
 * Qualcomm Power Domain Controller (PDC): interrupts that wake the chip up
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_QCOM_PDC_H
#define HW_MISC_QCOM_PDC_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_QCOM_PDC "qcom-pdc"
OBJECT_DECLARE_SIMPLE_TYPE(QcomPdcState, QCOM_PDC)

#define QCOM_PDC_SIZE       0x1000
#define QCOM_PDC_NUM_PINS   160

/*
 * GPIO inputs are the pins. GPIO output n goes to the interrupt controller,
 * which only knows high levels and rising edges.
 */
struct QcomPdcState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    qemu_irq out[QCOM_PDC_NUM_PINS];
    bool level[QCOM_PDC_NUM_PINS];
    uint32_t regs[QCOM_PDC_SIZE / 4];
};

#endif

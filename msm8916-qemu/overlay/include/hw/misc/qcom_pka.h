/*
 * Accelerator for public keys in Qualcomm chips
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_QCOM_PKA_H
#define HW_MISC_QCOM_PKA_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_QCOM_PKA "qcom-pka"
OBJECT_DECLARE_SIMPLE_TYPE(QcomPkaState, QCOM_PKA)

#define QCOM_PKA_MMIO_SIZE 0x9000

struct QcomPkaState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    uint32_t regs[QCOM_PKA_MMIO_SIZE / 4];
};

#endif

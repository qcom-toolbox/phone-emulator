/*
 * Qualcomm PMIC arbiter, version 5, with power chips behind it
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_QCOM_PMIC_ARB_H
#define HW_MISC_QCOM_PMIC_ARB_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_QCOM_PMIC_ARB "qcom-pmic-arb"
OBJECT_DECLARE_SIMPLE_TYPE(QcomPmicArbState, QCOM_PMIC_ARB)

/* MMIO region 0: core, 1: channels to write, 2: channels to read */
#define QCOM_PMIC_ARB_CORE_SIZE     0x1100
#define QCOM_PMIC_ARB_WRITE_SIZE    0x2000000
#define QCOM_PMIC_ARB_READ_SIZE     0x100000

#define QCOM_PMIC_ARB_NUM_PERIPHERALS   128
#define QCOM_PMIC_ARB_NUM_SLAVES        7

typedef struct QcomPmicChannel {
    uint32_t config;
    uint32_t status;
    uint32_t write_data[2];
    uint32_t read_data[2];
} QcomPmicChannel;

struct QcomPmicArbState {
    SysBusDevice parent_obj;

    MemoryRegion core;
    MemoryRegion write;
    MemoryRegion read;
    QcomPmicChannel write_channel[QCOM_PMIC_ARB_NUM_PERIPHERALS];
    QcomPmicChannel read_channel[QCOM_PMIC_ARB_NUM_PERIPHERALS];
    uint32_t irq_enable[QCOM_PMIC_ARB_NUM_PERIPHERALS];
    uint8_t regs[QCOM_PMIC_ARB_NUM_SLAVES * 0x10000];
};

#endif

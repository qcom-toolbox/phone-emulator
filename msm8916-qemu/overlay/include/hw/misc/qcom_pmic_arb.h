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

/*
 * MMIO region 0: core, 1: channels to write, 2: channels to read, 3: interrupts,
 * 4: the line that keeps the power on (of the phone's chip, not of this unit)
 */
#define QCOM_PMIC_ARB_CORE_SIZE     0x1100
#define QCOM_PMIC_ARB_WRITE_SIZE    0x2000000
#define QCOM_PMIC_ARB_READ_SIZE     0x100000
#define QCOM_PMIC_ARB_IRQS_SIZE     0xa0000

#define QCOM_PMIC_ARB_NUM_CHANNELS      512
#define QCOM_PMIC_ARB_NUM_SLAVES        16
/* Memory for the programs of a chip's sequencer */
#define QCOM_PMIC_ARB_SEQUENCE_WORDS    0x4000
/* Processors with their own channels to read */
#define QCOM_PMIC_ARB_NUM_READERS       8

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
    MemoryRegion irqs;
    MemoryRegion ps_hold;
    qemu_irq irq;
    /* Slave and peripheral of every channel */
    uint32_t map[QCOM_PMIC_ARB_NUM_CHANNELS];
    QcomPmicChannel write_channel[QCOM_PMIC_ARB_NUM_CHANNELS];
    QcomPmicChannel read_channel[QCOM_PMIC_ARB_NUM_READERS *
                                 QCOM_PMIC_ARB_NUM_CHANNELS];
    uint32_t irq_enable[QCOM_PMIC_ARB_NUM_CHANNELS];
    uint32_t irq_channels[QCOM_PMIC_ARB_NUM_CHANNELS / 32];
    uint8_t regs[QCOM_PMIC_ARB_NUM_SLAVES * 0x10000];
    uint32_t sequences[QCOM_PMIC_ARB_NUM_SLAVES * QCOM_PMIC_ARB_SEQUENCE_WORDS];
    bool usb_cable;         /* Something with power is on the USB port */
    int32_t volume_up;      /* Keys that are held */
    int32_t volume_down;
    int32_t power;
    uint32_t rtc_offset;    /* Of the clock, to the time since the start */
    bool ps_hold_reset;     /* Next reset comes from PS_HOLD, keep PON spares */
};

#endif

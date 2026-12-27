/*
 * Qualcomm GENI serial engine, programmed as an I2C controller
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_I2C_QCOM_GENI_I2C_H
#define HW_I2C_QCOM_GENI_I2C_H

#include "hw/core/sysbus.h"
#include "hw/i2c/i2c.h"
#include "qom/object.h"

#define TYPE_QCOM_GENI_I2C "qcom-geni-i2c"
OBJECT_DECLARE_SIMPLE_TYPE(QcomGeniI2cState, QCOM_GENI_I2C)

#define QCOM_GENI_I2C_MMIO_SIZE 0x4000

/* The link "dma" is the memory that the engine sees */
struct QcomGeniI2cState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    MemoryRegion *dma;
    AddressSpace dma_as;
    I2CBus *bus;
    qemu_irq irq;

    /* Registers that only keep what software writes, and those below */
    uint32_t regs[QCOM_GENI_I2C_MMIO_SIZE / 4];
    uint32_t m_status;          /* latched events */
    uint32_t dma_status[2];     /* of sending and of receiving */
    uint32_t left;              /* bytes left of the running command */
    bool active;
    bool receives;
    bool held;                  /* no stop after the last command */
};

#endif

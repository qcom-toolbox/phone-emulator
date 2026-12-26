/*
 * Qualcomm Universal Peripheral (QUP) v2, I2C mode
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_I2C_MSM_QUP_I2C_H
#define HW_I2C_MSM_QUP_I2C_H

#include "hw/core/sysbus.h"
#include "hw/dma/qcom_bam.h"
#include "hw/i2c/i2c.h"
#include "qemu/fifo8.h"
#include "qom/object.h"

#define TYPE_MSM_QUP_I2C "msm-qup-i2c"
OBJECT_DECLARE_SIMPLE_TYPE(MsmQupI2cState, MSM_QUP_I2C)

#define MSM_QUP_NUM_REGS        (0x600 / 4)

struct MsmQupI2cState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    qemu_irq irq;
    I2CBus *bus;
    QcomBamState *bam;
    uint32_t first_pipe;

    uint32_t regs[MSM_QUP_NUM_REGS];
    uint32_t state;
    uint32_t operational;
    uint32_t i2c_status;
    Fifo8 out;              /* Tags and data written while not running */
    Fifo8 in;               /* Tags and data for the guest */
    uint32_t in_block;      /* Bytes read of the current input block */

    /* Interpreter of the tags */
    uint8_t tag;
    uint32_t left;          /* Data bytes that belong to the tag */
    bool nacked;
    bool eot;               /* The end-of-input tag is in the input */
};

#endif

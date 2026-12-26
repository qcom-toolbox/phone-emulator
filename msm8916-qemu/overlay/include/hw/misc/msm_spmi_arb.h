/*
 * Qualcomm SPMI PMIC arbiter, version 2
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_MSM_SPMI_ARB_H
#define HW_MISC_MSM_SPMI_ARB_H

#include "hw/core/sysbus.h"
#include "qom/object.h"
#include "hw/misc/pm8916.h"

#define TYPE_MSM_SPMI_ARB "msm-spmi-arb"
OBJECT_DECLARE_SIMPLE_TYPE(MsmSpmiArbState, MSM_SPMI_ARB)

#define MSM_SPMI_NUM_CHANNELS   128
#define MSM_SPMI_NUM_CONFIG     0x400

/* MMIO regions, in sysbus order */
enum {
    MSM_SPMI_CORE,
    MSM_SPMI_CHNLS,
    MSM_SPMI_OBSRVR,
    MSM_SPMI_INTR,
    MSM_SPMI_CNFG,
};

typedef struct MsmSpmiChannels {
    MsmSpmiArbState *arb;
    MemoryRegion iomem;
    uint32_t config[MSM_SPMI_NUM_CHANNELS];
    uint32_t status[MSM_SPMI_NUM_CHANNELS];
    uint32_t wdata[MSM_SPMI_NUM_CHANNELS][2];
    uint32_t rdata[MSM_SPMI_NUM_CHANNELS][2];
    bool observer;
} MsmSpmiChannels;

struct MsmSpmiArbState {
    SysBusDevice parent_obj;

    MemoryRegion core;
    MsmSpmiChannels view[2];
    /* Peripheral behind each channel, as programmed by the first loader */
    uint32_t channel_map[MSM_SPMI_NUM_CHANNELS];
    Pm8916State *pmic;

    /* Interrupts, for the peripheral behind each channel */
    MemoryRegion intr;
    MemoryRegion cnfg;
    qemu_irq irq;
    uint8_t irq_status[MSM_SPMI_NUM_CHANNELS];
    uint32_t irq_enable[MSM_SPMI_NUM_CHANNELS];
    /* Owners of the channels, and a map from peripherals to channels */
    uint32_t config[MSM_SPMI_NUM_CONFIG];
};

#endif

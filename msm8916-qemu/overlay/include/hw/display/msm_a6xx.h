/*
 * Qualcomm Adreno 619 graphics processor
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_DISPLAY_MSM_A6XX_H
#define HW_DISPLAY_MSM_A6XX_H

#include "hw/core/sysbus.h"
#include "qemu/thread.h"
#include "qom/object.h"

#define TYPE_MSM_A6XX "msm-a6xx"
OBJECT_DECLARE_SIMPLE_TYPE(MsmA6xxState, MSM_A6XX)

/* The processor itself, and its power controller (GMU) */
#define MSM_A6XX_MMIO_SIZE      0x40000
#define MSM_A6XX_GMU_MMIO_SIZE  0x26000
#define MSM_A6XX_NUM_REGS       (MSM_A6XX_MMIO_SIZE / 4)
#define MSM_A6XX_NUM_GMU_REGS   (MSM_A6XX_GMU_MMIO_SIZE / 4)

struct MsmA6xxGfx;

struct MsmA6xxState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    MemoryRegion gmu_iomem;
    MemoryRegion *dma_mr;
    MemoryRegion *gmu_dma_mr;
    AddressSpace dma_as;
    AddressSpace gmu_as;
    qemu_irq irq;
    qemu_irq hfi_irq;
    qemu_irq gmu_irq;

    /* Commands run in a thread, which needs the big lock except to draw */
    QemuThread thread;
    QemuCond cond;
    QemuCond idle;
    VMChangeStateEntry *vmstate_change;
    bool stopping;
    bool busy;
    /* Counts resets, to notice one that came while drawing */
    uint32_t resets;
    bool patient;               /* a6xx_raise_job_limit() has run */
    struct MsmA6xxGfx *gfx;

    /* Where the SMMU is that translates its addresses, and which bank */
    uint32_t smmu_base;

    uint32_t regs[MSM_A6XX_NUM_REGS];
    uint32_t gmu[MSM_A6XX_NUM_GMU_REGS];
    uint32_t gmu_oob;           /* Requests that keep it awake */
};

#endif

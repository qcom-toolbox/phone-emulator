/*
 * Qualcomm Adreno 306 graphics processor
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_DISPLAY_MSM_A3XX_H
#define HW_DISPLAY_MSM_A3XX_H

#include "hw/core/sysbus.h"
#include "qemu/thread.h"
#include "qom/object.h"

#define TYPE_MSM_A3XX "msm-a3xx"
OBJECT_DECLARE_SIMPLE_TYPE(MsmA3xxState, MSM_A3XX)

#define MSM_A3XX_MMIO_SIZE  0x20000
/* Named GPIO input: a pulse when the power goes away */
#define MSM_A3XX_POWER_OFF  "power-off"
#define MSM_A3XX_IB_LEVELS  4

/* A stream of commands: the ring at level 0, indirect buffers above it */
typedef struct MsmA3xxStream {
    uint32_t addr;
    uint32_t pos;       /* In words */
    uint32_t size;
} MsmA3xxStream;

struct MsmA3xxGfx;

struct MsmA3xxState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    MemoryRegion *dma_mr;
    AddressSpace dma_as;
    qemu_irq irq;
    QEMUTimer *timer;

    /* Commands run in a thread, which needs the big lock except to draw */
    QemuThread thread;
    QemuCond cond;
    QemuCond idle;
    VMChangeStateEntry *vmstate_change;
    bool stopping;
    bool kicked;
    bool busy;
    /* Counts resets, to notice one that came while drawing */
    uint32_t resets;
    struct MsmA3xxGfx *gfx;

    /* Where the registers are, for commands that reach beyond them */
    uint32_t base;

    uint32_t *regs;
    uint32_t num_regs;
    MsmA3xxStream ib[MSM_A3XX_IB_LEVELS];
    uint32_t level;
};

#endif

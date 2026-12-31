/*
 * Qualcomm display subsystem (MDP5 or its successor SDE, and one DSI host)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_DISPLAY_MSM_MDSS_H
#define HW_DISPLAY_MSM_MDSS_H

#include "hw/core/sysbus.h"
#include "hw/display/msm_dsi_panel.h"
#include "qemu/thread.h"
#include "qemu/units.h"
#include "qom/object.h"
#include "ui/console.h"

#define TYPE_MSM_MDSS "msm-mdss"
OBJECT_DECLARE_SIMPLE_TYPE(MsmMdssState, MSM_MDSS)

#define MSM_MDSS_MMIO_SIZE      0xcb000
#define MSM_MDSS_RSCC_SIZE      0x1000
#define MSM_MDSS_MAX_LAYERS 8

/* For property "chip" */
enum {
    MSM_MDSS_MSM8916,       /* MDP5 v1.6 */
    MSM_MDSS_SM6350,        /* SDE v6.4 */
    MSM_MDSS_NUM_CHIPS
};

typedef struct MsmMdssChip MsmMdssChip;

/* One picture of a hardware pipe as it was when the guest last hit "flush" */
typedef struct MsmMdssLayer {
    uint32_t pipe;
    uint32_t stage;
    uint32_t addr;
    uint32_t stride;
    uint32_t src_size;
    uint32_t src_xy;
    uint32_t out_size;
    uint32_t out_xy;
    uint32_t format;
    uint32_t unpack;
    uint32_t op_mode;
    uint32_t blend_op;
    uint32_t fg_alpha;
    uint32_t bg_alpha;
} MsmMdssLayer;

/*
 * Start of the file named by the property "frames", which another program
 * maps to see the display; the picture follows as bytes in the order R, G, B.
 * The number is odd while the picture changes.
 */
typedef struct MsmMdssFrames {
    uint32_t number;
    uint32_t width;
    uint32_t height;
    uint32_t watched;       /* Set by the other program if it wants pictures */
} MsmMdssFrames;

#define MSM_MDSS_FRAMES_SIZE    (8 * MiB)

/* MMIO region 0 is the display, 1 the wrapper of its power manager */
struct MsmMdssState {
    SysBusDevice parent_obj;

    uint8_t chip_id;
    const MsmMdssChip *chip;
    MemoryRegion iomem;
    MemoryRegion rscc_iomem;
    qemu_irq irq;
    QemuConsole *con;
    QEMUTimer *vsync;
    MsmDsiPanelState *panel;
    MemoryRegion *dma_mr;
    AddressSpace dma_as;

    uint32_t regs[MSM_MDSS_MMIO_SIZE / 4];
    uint32_t rscc[MSM_MDSS_RSCC_SIZE / 4];
    MsmMdssLayer layer[MSM_MDSS_MAX_LAYERS];
    uint32_t num_layers;
    uint32_t width;
    uint32_t height;
    uint32_t border[2];
    uint32_t frames;
    int64_t frame_start;

    /* The thread that draws; all of this is protected by the big lock */
    QemuThread painter;
    QemuCond paint;
    QEMUBH *painted_bh;
    bool stopping;
    bool asked;             /* The console waits for a picture */
    bool painted;           /* It is complete, painted_bh will tell */
    bool flushed;           /* Layers have changed since the last vsync */
    bool changed;           /* ... and are visible now */
    char *frames_path;
    MsmMdssFrames *shared;
};

#endif

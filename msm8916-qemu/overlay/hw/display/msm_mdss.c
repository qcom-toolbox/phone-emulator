/*
 * Qualcomm display subsystem (MDP5 or its successor SDE, and one DSI host)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Models one video-mode display: source pipes, layer mixer 0 with alpha
 * blending, the timing engine of interface 1 with its vsync interrupt, and
 * DSI command transfers to and from the panel. Compressed pictures (UBWC) are
 * read as tiles only, as the model of the graphics processor stores them. Not
 * modelled: YUV formats, colour processing, writeback, the cursor,
 * command-mode panels and DisplayPort.
 *
 * Registers from Little Kernel (platform/msm_shared/mdp5.c, mipi_dsi.c) and
 * the Linux drivers (drivers/gpu/drm/msm).
 */

#include "qemu/osdep.h"
#include "hw/display/msm_mdss.h"
#include "hw/display/msm_tiles.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "qemu/bitops.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "system/address-spaces.h"
#include "system/dma.h"
#include "ui/pixel_ops.h"

/* Wrapper */
#define MDSS_HW_VERSION         0x00000
#define MDSS_HW_INTR_STATUS     0x00010
#define HW_INTR_MDP             BIT(0)
#define HW_INTR_DSI0            BIT(4)

/* MDP */
#define MDP_HW_VERSION          0x01000
#define MDP_INTR_EN             0x01010
#define MDP_INTR_STATUS         0x01014
#define MDP_INTR_CLEAR          0x01018
#define MDP_HIST_INTR_CLEAR     0x01024
#define MDP_INTR_PP0_DONE       BIT(8)
#define MDP_INTR_INTF1_VSYNC    BIT(27)

#define MDP_CTL(n)              (0x02000 + (n) * 0x200)
#define CTL_LAYER0              0x00
#define CTL_FLUSH               0x18
#define CTL_START               0x1c
#define CTL_SW_RESET            0x30
#define CTL_LAYER0_EXT          0x40
#define CTL_LAYER0_EXT2         0x70
#define CTL_LAYER0_EXT3         0xa0
#define NUM_CTLS                5

#define MDP_LM0                 0x45000
#define LM_OUT_SIZE             0x04
#define LM_BORDER_COLOR_0       0x08
#define LM_BLEND0               0x20
#define LM_BLEND_FG_ALPHA       0x04
#define LM_BLEND_BG_ALPHA       0x08
#define LM_BLEND_BOTH_ALPHAS    0x04    /* SDE */

#define SSPP_SRC_SIZE           0x00
#define SSPP_SRC_XY             0x08
#define SSPP_OUT_SIZE           0x0c
#define SSPP_OUT_XY             0x10
#define SSPP_SRC0_ADDR          0x14
#define SSPP_SRC_YSTRIDE0       0x24
#define SSPP_SRC_FORMAT         0x30
#define SSPP_SRC_UNPACK         0x34
#define SSPP_SRC_OP_MODE        0x38
#define SSPP_SRC_CONSTANT_COLOR 0x3c
#define SSPP_CURRENT_SRC0_ADDR  0xa4
/* The second picture of a pipe; its stride is in the upper half of YSTRIDE0 */
#define SSPP_SRC1_ADDR          0x18
#define SSPP_OUT_SIZE_REC1      0x160
#define SSPP_OUT_XY_REC1        0x164
#define SSPP_SRC_XY_REC1        0x168
#define SSPP_SRC_SIZE_REC1      0x16c
#define SSPP_MULTIRECT_OPMODE   0x170
#define   MULTIRECT_SECOND          BIT(1)
#define SSPP_SRC_FORMAT_REC1    0x174
#define SSPP_SRC_UNPACK_REC1    0x178
#define SSPP_SRC_OP_MODE_REC1   0x17c
#define SSPP_CONSTANT_COLOR_REC1 0x180
#define OP_MODE_FLIP_LR         BIT(13)
#define OP_MODE_FLIP_UD         BIT(14)

#define FORMAT_ALPHA_ENABLE     BIT(8)
#define FORMAT_SOLID_FILL       BIT(22)
#define FORMAT_YUV              BIT(15)
#define FORMAT_FRAME(v)         extract32(v, 30, 2) /* 0: lines, not tiles */

/*
 * Copies tables, such as those for colors, to registers. The model has no use
 * for them, but Android waits for the end of each copy, up to 20 ms.
 */
#define LUT_DMA_STATUS          0xac160
#define LUT_DMA_STATUS_DONE     0x1fff0000

#define MDP_INTF1               0x6b800
#define INTF_TIMING_ENGINE_EN   0x000
#define INTF_HSYNC_CTL          0x008
#define INTF_VSYNC_PERIOD_F0    0x00c
#define INTF_FRAME_COUNT        0x0ac
#define INTF_LINE_COUNT         0x0b0
#define INTF_STATUS             0x26c

/* Bus interface: a port reports idle in the high half once told to halt */
#define VBIF_XIN_HALT_CTRL0     0x200
#define VBIF_XIN_HALT_CTRL1     0x204

/* DSI host */
#define DSI_HW_VERSION          0x000
#define DSI_CTRL                0x004
#define DSI_STATUS              0x008
#define DSI_FIFO_STATUS         0x00c
#define DSI_DMA_CMD_OFFSET      0x048
#define DSI_DMA_CMD_LENGTH      0x04c
#define DSI_ACK_ERR_STATUS      0x068
#define DSI_RDBK_DATA0          0x06c
#define DSI_SW_TRIGGER          0x090
#define DSI_SW_TRIGGER_BTA      0x094
#define DSI_LANE_STATUS         0x0a8
#define DSI_INT_CTRL            0x110
#define DSI_CLK_STATUS          0x120
#define DSI_RDBK_DATA_CTRL      0x1d0
#define DSI_SIZE                0x400

/* Interrupt sources, each followed by its mask bit */
#define DSI_INT_CMD_DMA_DONE    BIT(0)
#define DSI_INT_CMD_MDP_DONE    BIT(8)
#define DSI_INT_VIDEO_DONE      BIT(16)
#define DSI_INT_BTA_DONE        BIT(20)
#define DSI_INT_ERROR           BIT(24)
#define DSI_INT_SOURCES         (DSI_INT_CMD_DMA_DONE | DSI_INT_CMD_MDP_DONE | \
                                 DSI_INT_VIDEO_DONE | DSI_INT_BTA_DONE | \
                                 DSI_INT_ERROR)

/* Header of each packet in a command buffer */
#define PKT_LAST                BIT(7)
#define PKT_LONG                BIT(6)
#define DT_MASK                 0x3f

#define MDSS_PIXEL_CLOCK_DEFAULT_HZ 60

/* Wrapper of the display's own power manager (RSCC), which only the SM6350 has */
#define RSCC_CTRL               0x00
#define RSCC_CTRL_POWER_DOWN    BIT(3)
#define RSCC_POWER              0x24
#define RSCC_POWER_IS_DOWN      BIT(12)

typedef struct MdssPipe {
    uint32_t base;
    /* Fields with the stage: three bits, and the fourth in another register */
    uint32_t reg;
    uint8_t shift;
    uint32_t high_reg;      /* None if 0 */
    uint8_t high_shift;
    /* All four bits for the second picture */
    uint32_t second_reg;    /* None if 0 */
    uint8_t second_shift;
} MdssPipe;

/* Where the registers are that each of the two pictures of a pipe has */
static const struct {
    uint32_t addr, src_size, src_xy, out_size, out_xy;
    uint32_t format, unpack, op_mode, color;
} mdss_rects[] = {
    { SSPP_SRC0_ADDR, SSPP_SRC_SIZE, SSPP_SRC_XY, SSPP_OUT_SIZE, SSPP_OUT_XY,
      SSPP_SRC_FORMAT, SSPP_SRC_UNPACK, SSPP_SRC_OP_MODE,
      SSPP_SRC_CONSTANT_COLOR },
    { SSPP_SRC1_ADDR, SSPP_SRC_SIZE_REC1, SSPP_SRC_XY_REC1,
      SSPP_OUT_SIZE_REC1, SSPP_OUT_XY_REC1, SSPP_SRC_FORMAT_REC1,
      SSPP_SRC_UNPACK_REC1, SSPP_SRC_OP_MODE_REC1, SSPP_CONSTANT_COLOR_REC1 },
};

static const MdssPipe msm8916_pipes[] = {
    { 0x05000, CTL_LAYER0, 0 },     /* VIG0 */
    { 0x15000, CTL_LAYER0, 9 },     /* RGB0 */
    { 0x17000, CTL_LAYER0, 12 },    /* RGB1 */
    { 0x25000, CTL_LAYER0, 18 },    /* DMA0 */
};

static const MdssPipe sm6350_pipes[] = {
    /* VIG0, DMA0, DMA1 and DMA2 */
    { 0x05000, CTL_LAYER0, 0, CTL_LAYER0_EXT, 0, CTL_LAYER0_EXT3, 0 },
    { 0x25000, CTL_LAYER0, 18, CTL_LAYER0_EXT, 16, CTL_LAYER0_EXT2, 8 },
    { 0x27000, CTL_LAYER0, 21, CTL_LAYER0_EXT, 18, CTL_LAYER0_EXT2, 12 },
    { 0x29000, CTL_LAYER0_EXT2, 0, CTL_LAYER0_EXT2, 3, CTL_LAYER0_EXT2, 16 },
};

struct MsmMdssChip {
    uint32_t mmio_size;
    uint32_t mdss_version;
    uint32_t mdp_version;
    uint32_t dsi_version;
    uint32_t dsi_base;
    uint32_t vbif_base;
    uint32_t pll_locked;        /* Register whose bit 0 says so */
    uint32_t blend_size;        /* Registers of each stage of the mixer */
    bool both_alphas;           /* In one register */
    uint32_t width, height;     /* Until software sets a size */
    const MdssPipe *pipes;
    unsigned num_pipes;
};

static const MsmMdssChip mdss_chips[MSM_MDSS_NUM_CHIPS] = {
    [MSM_MDSS_MSM8916] = {
        .mmio_size = MSM_MDSS_MMIO_SIZE,
        .mdss_version = 0x10060000,
        .mdp_version = 0x10060000,
        .dsi_version = 0x10030001,
        .dsi_base = 0x98000,
        .vbif_base = 0xc8000,
        .pll_locked = 0x983c0,
        .blend_size = 0x30,
        .width = 720, .height = 1280,
        .pipes = msm8916_pipes, .num_pipes = ARRAY_SIZE(msm8916_pipes),
    },
    [MSM_MDSS_SM6350] = {
        .mmio_size = 0xc0000,
        .mdss_version = 0x60040000,
        .mdp_version = 0x60040000,
        .dsi_version = 0x20040000,
        .dsi_base = 0x94000,
        .vbif_base = 0xb0000,
        .pll_locked = 0x94ba0,
        .blend_size = 0x18,
        .both_alphas = true,
        .width = 1080, .height = 2340,
        .pipes = sm6350_pipes, .num_pipes = ARRAY_SIZE(sm6350_pipes),
    },
};

static uint32_t *mdss_reg(MsmMdssState *s, hwaddr addr)
{
    return &s->regs[addr / 4];
}

static uint32_t *dsi_reg(MsmMdssState *s, hwaddr addr)
{
    return mdss_reg(s, s->chip->dsi_base + addr);
}

static void mdss_update_irq(MsmMdssState *s)
{
    uint32_t dsi = *dsi_reg(s, DSI_INT_CTRL);
    uint32_t status = 0;

    if (*mdss_reg(s, MDP_INTR_STATUS) & *mdss_reg(s, MDP_INTR_EN)) {
        status |= HW_INTR_MDP;
    }
    if (dsi & (dsi >> 1) & DSI_INT_SOURCES) {
        status |= HW_INTR_DSI0;
    }
    *mdss_reg(s, MDSS_HW_INTR_STATUS) = status;
    qemu_set_irq(s->irq, !!status);
}

static bool mdss_scanning(MsmMdssState *s)
{
    return *mdss_reg(s, MDP_INTF1 + INTF_TIMING_ENGINE_EN) & 1;
}

static bool mdss_visible(MsmMdssState *s)
{
    return mdss_scanning(s) && msm_dsi_panel_visible(s->panel) &&
           s->width && s->height && s->width <= 4096 && s->height <= 4096;
}

static void mdss_vsync(void *opaque)
{
    MsmMdssState *s = opaque;

    if (!mdss_scanning(s)) {
        return;
    }
    s->frames++;
    if (s->flushed) {
        s->flushed = false;
        s->changed = true;
        qemu_cond_signal(&s->paint);
    }
    s->frame_start = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    *mdss_reg(s, MDP_INTR_STATUS) |= MDP_INTR_INTF1_VSYNC;
    *dsi_reg(s, DSI_INT_CTRL) |= DSI_INT_VIDEO_DONE;
    mdss_update_irq(s);
    timer_mod(s->vsync, s->frame_start + NANOSECONDS_PER_SECOND /
                        MDSS_PIXEL_CLOCK_DEFAULT_HZ);
}

/* 0 if a picture of a pipe is not used, 1 for the lowest layer */
static unsigned mdss_pipe_stage(MsmMdssState *s, int ctl, const MdssPipe *p,
                                unsigned rect)
{
    unsigned stage;

    if (rect) {
        return p->second_reg && (*mdss_reg(s, p->base + SSPP_MULTIRECT_OPMODE) &
                                 MULTIRECT_SECOND) ?
               extract32(*mdss_reg(s, MDP_CTL(ctl) + p->second_reg),
                         p->second_shift, 4) : 0;
    }
    stage = extract32(*mdss_reg(s, MDP_CTL(ctl) + p->reg), p->shift, 3);
    if (p->high_reg) {
        stage |= extract32(*mdss_reg(s, MDP_CTL(ctl) + p->high_reg),
                           p->high_shift, 1) << 3;
    }
    return stage;
}

/* Double-buffered registers take effect here */
static void mdss_flush(MsmMdssState *s, int ctl)
{
    uint32_t mix = *mdss_reg(s, MDP_CTL(ctl) + CTL_LAYER0) |
                   *mdss_reg(s, MDP_CTL(ctl) + CTL_LAYER0_EXT2) |
                   *mdss_reg(s, MDP_CTL(ctl) + CTL_LAYER0_EXT3);
    uint32_t out = *mdss_reg(s, MDP_LM0 + LM_OUT_SIZE);
    unsigned n = 0;

    /* Only the control path of the panel drives a mixer here */
    if (!mix && ctl) {
        return;
    }
    s->width = extract32(out, 0, 16);
    s->height = extract32(out, 16, 16);
    s->border[0] = *mdss_reg(s, MDP_LM0 + LM_BORDER_COLOR_0);
    s->border[1] = *mdss_reg(s, MDP_LM0 + LM_BORDER_COLOR_0 + 4);

    for (unsigned stage = 1; stage < 16; stage++) {
        for (unsigned i = 0; i < s->chip->num_pipes * 2; i++) {
            unsigned p = i / 2, rect = i % 2;
            uint32_t base = s->chip->pipes[p].base;
            MsmMdssLayer *l = &s->layer[n];

            if (n == MSM_MDSS_MAX_LAYERS ||
                mdss_pipe_stage(s, ctl, &s->chip->pipes[p], rect) != stage) {
                continue;
            }
            l->pipe = p;
            l->stage = stage;
            l->addr = *mdss_reg(s, base + mdss_rects[rect].addr);
            l->stride = extract32(*mdss_reg(s, base + SSPP_SRC_YSTRIDE0),
                                  rect * 16, 16);
            l->src_size = *mdss_reg(s, base + mdss_rects[rect].src_size);
            l->src_xy = *mdss_reg(s, base + mdss_rects[rect].src_xy);
            l->out_size = *mdss_reg(s, base + mdss_rects[rect].out_size);
            l->out_xy = *mdss_reg(s, base + mdss_rects[rect].out_xy);
            l->format = *mdss_reg(s, base + mdss_rects[rect].format);
            l->unpack = *mdss_reg(s, base + mdss_rects[rect].unpack);
            l->op_mode = *mdss_reg(s, base + mdss_rects[rect].op_mode);
            if (l->format & FORMAT_SOLID_FILL) {
                l->addr = *mdss_reg(s, base + mdss_rects[rect].color);
            }
            /* Stage 1 is the base layer; blending starts above it */
            if (stage > 1) {
                uint32_t blend = MDP_LM0 + LM_BLEND0 +
                                 (stage - 2) * s->chip->blend_size;

                l->blend_op = *mdss_reg(s, blend);
                l->fg_alpha = *mdss_reg(s, blend + LM_BLEND_FG_ALPHA);
                l->bg_alpha = *mdss_reg(s, blend + LM_BLEND_BG_ALPHA);
                if (s->chip->both_alphas) {
                    uint32_t both = *mdss_reg(s, blend + LM_BLEND_BOTH_ALPHAS);

                    l->fg_alpha = extract32(both, 16, 8);
                    l->bg_alpha = extract32(both, 0, 8);
                }
            } else {
                l->blend_op = 0;
                l->fg_alpha = 0xff;
                l->bg_alpha = 0;
            }
            if (!rect) {
                *mdss_reg(s, base + SSPP_CURRENT_SRC0_ADDR) = l->addr;
            }
            n++;
        }
    }
    s->num_layers = n;
    s->flushed = true;
}

static uint8_t mdss_expand(uint32_t v, unsigned bits)
{
    switch (bits) {
    case 4:
        return v * 0x11;
    case 5:
        return v << 3 | v >> 2;
    case 6:
        return v << 2 | v >> 4;
    case 8:
        return v;
    }
    return v ? 0xff : 0;
}

typedef struct MdssPixel {
    uint8_t c[4];       /* G, B, R, A: the hardware's component order */
} MdssPixel;

static MdssPixel mdss_unpack(const MsmMdssLayer *l, const uint8_t *src,
                             unsigned bpp)
{
    static const uint8_t color_bits[] = { 4, 5, 6, 8 };
    static const uint8_t alpha_bits[] = { 1, 4, 4, 8 };
    unsigned count = extract32(l->format, 12, 2) + 1;
    MdssPixel px = { .c = { 0, 0, 0, 0xff } };
    uint32_t raw = 0;
    unsigned pos = 0;

    for (unsigned i = 0; i < bpp; i++) {
        raw |= (uint32_t)src[i] << (i * 8);
    }
    for (unsigned i = 0; i < count; i++) {
        unsigned comp = extract32(l->unpack, i * 8, 2);
        unsigned bpc = extract32(l->format, comp * 2, 2);
        unsigned bits = comp == 3 ? alpha_bits[bpc] : color_bits[bpc];

        if (pos + bits > 32) {
            break;
        }
        if (comp != 3 || (l->format & FORMAT_ALPHA_ENABLE)) {
            px.c[comp] = mdss_expand(extract32(raw, pos, bits), bits);
        }
        pos += bits;
    }
    return px;
}

static unsigned mdss_alpha(uint32_t op, uint8_t fg_const, uint8_t bg_const,
                           uint8_t fg_px, uint8_t bg_px)
{
    unsigned a;

    switch (op & 3) {
    case 0:
        a = fg_const;
        break;
    case 1:
        a = bg_const;
        break;
    case 2:
        a = fg_px;
        break;
    default:
        a = bg_px;
        break;
    }
    if (op & BIT(3)) {          /* Modulate with the constant */
        a = a * fg_const / 255;
    }
    if (op & BIT(2)) {
        a = 255 - a;
    }
    return a;
}

/* All components have eight bits, as nearly always: only sort the bytes */
static bool mdss_unpack_bytes(const MsmMdssLayer *l, const uint8_t *src,
                              MdssPixel *dst, unsigned n)
{
    uint8_t order[4], keep = l->format & FORMAT_ALPHA_ENABLE ? 0 : 0xff;
    unsigned shift[4], seen = 0;

    if (extract32(l->format, 9, 2) != 3 || extract32(l->format, 12, 2) != 3 ||
        (l->format & 0xff) != 0xff || HOST_BIG_ENDIAN) {
        return false;
    }
    for (unsigned i = 0; i < 4; i++) {
        order[i] = extract32(l->unpack, i * 8, 2);
        shift[order[i]] = i * 8;
        seen |= 1 << order[i];
    }
    if (seen != 0xf) {
        return false;
    }
    for (unsigned x = 0; x < n; x++) {
        uint32_t v, px;

        memcpy(&v, src + x * 4, 4);
        px = (v >> shift[0] & 0xff) | (v >> shift[1] & 0xff) << 8 |
             (v >> shift[2] & 0xff) << 16 |
             ((v >> shift[3] & 0xff) | keep) << 24;
        memcpy(&dst[x], &px, 4);
    }
    return true;
}

static unsigned mdss_source_line(const MsmMdssLayer *l, unsigned y)
{
    unsigned sh = extract32(l->src_size, 16, 16);
    unsigned sy = (uint64_t)y * sh / extract32(l->out_size, 16, 16);

    return l->op_mode & OP_MODE_FLIP_UD ? sh - 1 - sy : sy;
}

/* Lines that a row of tiles has, 4 blocks high */
static unsigned mdss_tile_rows(const MsmTiles *t)
{
    return 4u << t->shift_y;
}

/*
 * Copy what a layer shows, or return NULL if that is nothing. Tiled pictures
 * stay tiled: sorting takes time. This needs the
 * big lock: the guest may free the memory as soon as it has seen the vertical
 * sync after showing something else, and a read would then be a fault that
 * hardware does not have.
 */
static uint8_t *mdss_fetch_layer(MsmMdssState *s, const MsmMdssLayer *l)
{
    unsigned bpp = extract32(l->format, 9, 2) + 1;
    unsigned sw = extract32(l->src_size, 0, 16);
    unsigned sh = extract32(l->src_size, 16, 16);
    unsigned dw = extract32(l->out_size, 0, 16);
    unsigned dh = extract32(l->out_size, 16, 16);
    unsigned dy = extract32(l->out_xy, 16, 16);
    uint32_t start = l->addr + extract32(l->src_xy, 16, 16) * l->stride +
                     extract32(l->src_xy, 0, 16) * bpp;
    unsigned loaded = UINT_MAX;
    uint8_t *src;

    if (!sw || !sh || !dw || !dh || sw > 4096 || sh > 4096 ||
        extract32(l->out_xy, 0, 16) >= s->width) {
        return NULL;
    }
    if (l->format & FORMAT_YUV) {
        qemu_log_mask(LOG_UNIMP, "%s: YUV source format 0x%08x\n",
                      TYPE_MSM_MDSS, l->format);
        return NULL;
    }
    if (FORMAT_FRAME(l->format) && !(l->format & FORMAT_SOLID_FILL)) {
        MsmTiles t = msm_tiles(l->stride, bpp);
        unsigned rows = mdss_tile_rows(&t), y = extract32(l->src_xy, 16, 16);
        unsigned first = y / rows;
        size_t row = (size_t)rows * l->stride;
        size_t size = (DIV_ROUND_UP(y + sh, rows) - first) * row;

        if ((extract32(l->src_xy, 0, 16) + sw) * bpp > l->stride) {
            return NULL;
        }
        src = g_malloc0(size);
        dma_memory_read(&s->dma_as, l->addr + first * row, src, size,
                        MEMTXATTRS_UNSPECIFIED);
        return src;
    }
    src = g_malloc0((size_t)sw * sh * bpp);
    if (l->format & FORMAT_SOLID_FILL) {
        return src;
    }
    for (unsigned y = 0; y < dh && dy + y < s->height; y++) {
        unsigned sy = mdss_source_line(l, y);

        if (sy != loaded) {
            dma_memory_read(&s->dma_as, start + sy * l->stride,
                            src + (size_t)sy * sw * bpp, sw * bpp,
                            MEMTXATTRS_UNSPECIFIED);
            loaded = sy;
        }
    }
    return src;
}

/* One line of what mdss_fetch_layer() copied */
static const uint8_t *mdss_line(const MsmMdssLayer *l, const uint8_t *mem,
                                unsigned line, uint8_t *buf)
{
    unsigned bpp = extract32(l->format, 9, 2) + 1;
    unsigned sw = extract32(l->src_size, 0, 16);
    unsigned sx = extract32(l->src_xy, 0, 16);
    unsigned sy = extract32(l->src_xy, 16, 16);
    MsmTiles t;
    size_t skipped;

    if (!FORMAT_FRAME(l->format)) {
        return mem + (size_t)line * sw * bpp;
    }
    t = msm_tiles(l->stride, bpp);
    skipped = (size_t)ROUND_DOWN(sy, mdss_tile_rows(&t)) * l->stride;
    for (unsigned x = 0; x < sw; x++) {
        memcpy(buf + x * bpp,
               mem + msm_tiles_offset(&t, sx + x, sy + line) - skipped, bpp);
    }
    return buf;
}

/* Runs without the big lock, on copies of the registers and the memory */
static void mdss_draw_layer(const MsmMdssLayer *l, const uint8_t *mem,
                            MdssPixel *fb, unsigned width, unsigned height)
{
    unsigned bpp = extract32(l->format, 9, 2) + 1;
    unsigned sw = extract32(l->src_size, 0, 16);
    unsigned dw = extract32(l->out_size, 0, 16);
    unsigned dh = extract32(l->out_size, 16, 16);
    unsigned dx = extract32(l->out_xy, 0, 16);
    unsigned dy = extract32(l->out_xy, 16, 16);
    bool solid = l->format & FORMAT_SOLID_FILL;
    /* Each pixel over what is there, weighted with its own alpha */
    uint32_t op = l->blend_op & 0xf0f;
    bool over = (op == 0x600 || op == 0x602) && l->fg_alpha == 0xff;
    g_autofree MdssPixel *src = NULL, *row = NULL;
    g_autofree uint8_t *sorted = g_malloc((size_t)sw * bpp);
    unsigned loaded = UINT_MAX, n = MIN(dw, width - dx);

    src = g_new(MdssPixel, sw);
    row = g_new(MdssPixel, n);
    if (solid) {
        /* The constant colour is stored as A, B, G, R */
        MdssPixel px = { .c = { l->addr >> 8, l->addr >> 16, l->addr,
                                l->addr >> 24 } };

        for (unsigned x = 0; x < n; x++) {
            row[x] = px;
        }
    }
    for (unsigned y = 0; y < dh && dy + y < height; y++) {
        unsigned sy = mdss_source_line(l, y);
        MdssPixel *out = fb + (dy + y) * width + dx;

        if (!solid && sy != loaded) {
            const uint8_t *line = mdss_line(l, mem, sy, sorted);

            loaded = sy;
            if (!mdss_unpack_bytes(l, line, src, sw)) {
                for (unsigned x = 0; x < sw; x++) {
                    src[x] = mdss_unpack(l, line + x * bpp, bpp);
                }
            }
            if (dw == sw && !(l->op_mode & OP_MODE_FLIP_LR)) {
                memcpy(row, src, n * sizeof(*row));
            } else {
                for (unsigned x = 0; x < n; x++) {
                    unsigned sx = (uint64_t)x * sw / dw;

                    row[x] = src[l->op_mode & OP_MODE_FLIP_LR ? sw - 1 - sx
                                                              : sx];
                }
            }
        }
        if (l->stage == 1) {
            memcpy(out, row, n * sizeof(*row));
            continue;
        }
        for (unsigned x = 0; x < n; x++) {
            MdssPixel px = row[x];
            unsigned fa, ba;

            if (over && px.c[3] == 0xff) {
                out[x] = px;
                continue;
            }
            fa = mdss_alpha(l->blend_op, l->fg_alpha, l->bg_alpha, px.c[3],
                            out[x].c[3]);
            ba = mdss_alpha(l->blend_op >> 8, l->fg_alpha, l->bg_alpha,
                            px.c[3], out[x].c[3]);
            for (int c = 0; c < 4; c++) {
                out[x].c[c] = MIN(255, (px.c[c] * fa + out[x].c[c] * ba +
                                        127) / 255);
            }
        }
    }
}

/*
 * What the display shows now, or NULL if it is dark. Called with the big lock
 * and gives it away while it draws, which takes milliseconds.
 */
static MdssPixel *mdss_compose(MsmMdssState *s, unsigned *w, unsigned *h)
{
    MsmMdssLayer layer[MSM_MDSS_MAX_LAYERS];
    uint8_t *mem[MSM_MDSS_MAX_LAYERS];
    unsigned num_layers = s->num_layers;
    unsigned width = s->width, height = s->height;
    MdssPixel border = { .c = {
        extract32(s->border[0], 0, 12) >> 4,
        extract32(s->border[0], 16, 12) >> 4,
        extract32(s->border[1], 0, 12) >> 4, 0xff
    } };
    MdssPixel *fb;

    if (!mdss_visible(s)) {
        return NULL;
    }
    memcpy(layer, s->layer, sizeof(layer));
    for (unsigned i = 0; i < num_layers; i++) {
        mem[i] = mdss_fetch_layer(s, &layer[i]);
    }
    bql_unlock();
    fb = g_new(MdssPixel, width * height);
    for (unsigned i = 0; i < width * height; i++) {
        fb[i] = border;
    }
    for (unsigned i = 0; i < num_layers; i++) {
        if (mem[i]) {
            mdss_draw_layer(&layer[i], mem[i], fb, width, height);
            g_free(mem[i]);
        }
    }
    bql_lock();
    *w = width;
    *h = height;
    return fb;
}

static void mdss_paint_surface(DisplaySurface *surface, const MdssPixel *fb,
                               unsigned width, unsigned height)
{
    for (unsigned y = 0; y < surface_height(surface); y++) {
        uint32_t *row = (uint32_t *)((uint8_t *)surface_data(surface) +
                                     y * surface_stride(surface));

        for (unsigned x = 0; x < surface_width(surface); x++) {
            row[x] = 0;
            if (fb && x < width && y < height) {
                MdssPixel px = fb[y * width + x];

                row[x] = rgb_to_pixel32(px.c[2], px.c[0], px.c[1]);
            }
        }
    }
}

static void mdss_share(MsmMdssFrames *shared, const MdssPixel *fb,
                       unsigned width, unsigned height)
{
    uint8_t *to = (uint8_t *)(shared + 1);
    size_t size = (size_t)width * height * 3;
    g_autofree uint8_t *rgb = NULL;

    if (size > MSM_MDSS_FRAMES_SIZE - sizeof(*shared)) {
        return;
    }
    rgb = g_malloc0(size);
    for (size_t i = 0; fb && i < (size_t)width * height; i++) {
        rgb[i * 3] = fb[i].c[2];
        rgb[i * 3 + 1] = fb[i].c[0];
        rgb[i * 3 + 2] = fb[i].c[1];
    }
    if (shared->number && shared->width == width &&
        shared->height == height && !memcmp(to, rgb, size)) {
        return;
    }
    qatomic_set(&shared->number, shared->number + 1);
    /* A reader that sees part of the new picture also sees the odd number */
    smp_wmb();
    shared->width = width;
    shared->height = height;
    memcpy(to, rgb, size);
    qatomic_store_release(&shared->number, shared->number + 1);
}

/* What draws without telling the display is seen at least this often */
#define MDSS_IDLE_MS            250

/*
 * Pictures are drawn in a thread of their own. The main loop also delivers
 * the interrupts of the guest's timers. Late ones make a race more likely in
 * which Linux 3.10 crashes while it switches a core off.
 */
static void *mdss_painter(void *opaque)
{
    MsmMdssState *s = opaque;
    bool idle = false;

    rcu_register_thread();
    bql_lock();
    while (!s->stopping) {
        bool asked = s->asked && !s->painted;
        bool share = s->shared && qatomic_read(&s->shared->watched) &&
                     (s->changed || idle);
        g_autofree MdssPixel *fb = NULL;
        unsigned width = 0, height = 0;
        DisplaySurface *surface;

        if (!asked && !share) {
            if (s->shared) {
                qemu_cond_timedwait_bql(&s->paint, MDSS_IDLE_MS);
                idle = true;
            } else {
                qemu_cond_wait_bql(&s->paint);
            }
            continue;
        }
        idle = false;
        if (share) {
            s->changed = false;
        }
        fb = mdss_compose(s, &width, &height);
        /* Nobody replaces the surface as long as an answer is due */
        surface = qemu_console_surface(s->con);
        if (!fb) {
            width = surface_width(surface);
            height = surface_height(surface);
        }
        bql_unlock();
        if (asked) {
            mdss_paint_surface(surface, fb, width, height);
        }
        if (share) {
            mdss_share(s->shared, fb, width, height);
        }
        bql_lock();
        if (asked) {
            s->painted = true;
            qemu_bh_schedule(s->painted_bh);
        }
    }
    bql_unlock();
    rcu_unregister_thread();
    return NULL;
}

static void mdss_painted(void *opaque)
{
    MsmMdssState *s = opaque;
    DisplaySurface *surface = qemu_console_surface(s->con);

    s->asked = false;
    s->painted = false;
    qemu_console_update(s->con, 0, 0, surface_width(surface),
                        surface_height(surface));
    qemu_console_hw_update_done(s->con);
}

static bool mdss_gfx_update(void *opaque)
{
    MsmMdssState *s = opaque;
    DisplaySurface *surface = qemu_console_surface(s->con);

    if (!s->asked) {
        if (mdss_visible(s) && (surface_width(surface) != s->width ||
                                surface_height(surface) != s->height)) {
            qemu_console_resize(s->con, s->width, s->height);
        }
        s->asked = true;
        qemu_cond_signal(&s->paint);
    }
    return false;               /* mdss_painted() tells when it is done */
}

static const GraphicHwOps mdss_gfx_ops = {
    .gfx_update = mdss_gfx_update,
};

/* The panel's answer arrives through a shift register of four words */
static void dsi_receive(MsmMdssState *s, const uint8_t *data, unsigned len)
{
    uint8_t buf[16] = { };
    unsigned pad, words;

    if (len <= 2) {
        buf[0] = len == 2 ? 0x22 : 0x21;    /* DCS short read response */
        memcpy(buf + 1, data, len);
        len = 4;
    } else {
        len = MIN(len, 10);
        buf[0] = 0x1c;                      /* DCS long read response */
        buf[1] = len;
        memcpy(buf + 4, data, len);
        len += 6;                           /* Header and checksum */
    }
    pad = ROUND_UP(len, 4) - len;
    words = (len + pad) / 4;
    for (unsigned i = 0; i < 4; i++) {
        *dsi_reg(s, DSI_RDBK_DATA0 + i * 4) = 0;
    }
    /* Bytes enter at the bottom, so padding ends up in front */
    for (unsigned i = 0; i < len; i++) {
        unsigned pos = words * 4 - 1 - (pad + i);
        uint32_t *reg = dsi_reg(s, DSI_RDBK_DATA0 + pos / 4 * 4);

        *reg |= (uint32_t)buf[i] << (pos % 4 * 8);
    }
    *dsi_reg(s, DSI_RDBK_DATA_CTRL) =
        deposit32(*dsi_reg(s, DSI_RDBK_DATA_CTRL), 16, 8, len);
}

static void dsi_send_commands(MsmMdssState *s)
{
    uint32_t len = MIN(*dsi_reg(s, DSI_DMA_CMD_LENGTH) & 0xffffff, 4096);
    g_autofree uint8_t *buf = g_malloc0(len + 4);
    uint32_t pos = 0;

    dma_memory_read(&s->dma_as, *dsi_reg(s, DSI_DMA_CMD_OFFSET), buf, len,
                    MEMTXATTRS_UNSPECIFIED);
    while (s->panel && pos + 4 <= len) {
        const uint8_t *hdr = buf + pos;
        unsigned size = hdr[3] & PKT_LONG ? lduw_le_p(hdr) : 0;
        uint8_t reply[16] = { };

        if (pos + 4 + size > len) {
            break;
        }
        switch (hdr[2] & DT_MASK) {
        case 0x05: case 0x03:           /* No parameter */
        case 0x13:
            msm_dsi_panel_write(s->panel, hdr, 1);
            break;
        case 0x15: case 0x23:           /* One parameter */
            msm_dsi_panel_write(s->panel, hdr, 2);
            break;
        case 0x39: case 0x29:           /* Long write */
            msm_dsi_panel_write(s->panel, hdr + 4, size);
            break;
        case 0x06: case 0x14: case 0x24: {
            unsigned got = MSM_DSI_PANEL_GET_CLASS(s->panel)->read(s->panel,
                                                hdr[0], reply, sizeof(reply));

            dsi_receive(s, reply, got);
            *dsi_reg(s, DSI_INT_CTRL) |= DSI_INT_BTA_DONE;
            break;
        }
        }
        if (hdr[3] & PKT_LAST) {
            break;
        }
        pos += 4 + ROUND_UP(size, 4);
    }
    *dsi_reg(s, DSI_INT_CTRL) |= DSI_INT_CMD_DMA_DONE;
}

static uint64_t mdss_read(void *opaque, hwaddr addr, unsigned size)
{
    MsmMdssState *s = opaque;

    switch (addr) {
    case MDP_INTF1 + INTF_FRAME_COUNT:
        return s->frames;
    case MDP_INTF1 + INTF_LINE_COUNT: {
        uint32_t line = *mdss_reg(s, MDP_INTF1 + INTF_HSYNC_CTL) >> 16;
        uint32_t total = *mdss_reg(s, MDP_INTF1 + INTF_VSYNC_PERIOD_F0);
        int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - s->frame_start;

        if (!line || !mdss_scanning(s)) {
            return 0;
        }
        return muldiv64(now, MDSS_PIXEL_CLOCK_DEFAULT_HZ * (total / line),
                        NANOSECONDS_PER_SECOND) % (total / line);
    }
    case MDP_INTF1 + INTF_STATUS:
        return mdss_scanning(s);
    case LUT_DMA_STATUS:
        return LUT_DMA_STATUS_DONE;
    }
    if (addr == s->chip->vbif_base + VBIF_XIN_HALT_CTRL1) {
        /* Lines are fetched all at once, so every port is always idle */
        return 0xffff0000 |
               (*mdss_reg(s, addr - VBIF_XIN_HALT_CTRL1 +
                             VBIF_XIN_HALT_CTRL0) & 0xffff);
    }
    if (addr == s->chip->dsi_base + DSI_FIFO_STATUS) {
        return 0x11111000;      /* Every FIFO is empty */
    }
    if (addr == s->chip->dsi_base + DSI_LANE_STATUS) {
        return 0x1f1f;          /* Lanes in stop state */
    }
    if (addr == s->chip->pll_locked) {
        return 1;
    }
    return *mdss_reg(s, addr);
}

/* Returns false for registers that only store */
static bool dsi_write(MsmMdssState *s, hwaddr addr, uint32_t val)
{
    uint32_t *reg = dsi_reg(s, addr);

    switch (addr) {
    case DSI_HW_VERSION:
    case DSI_STATUS:
    case DSI_CLK_STATUS:
        break;
    case DSI_INT_CTRL:
        *reg = (val & (DSI_INT_SOURCES << 1)) |
               (*reg & DSI_INT_SOURCES & ~val);
        break;
    case DSI_SW_TRIGGER:
        if (val & 1) {
            dsi_send_commands(s);
        }
        break;
    case DSI_SW_TRIGGER_BTA:
        *dsi_reg(s, DSI_INT_CTRL) |= DSI_INT_BTA_DONE;
        break;
    case DSI_ACK_ERR_STATUS:
        *reg &= ~val;
        break;
    case DSI_RDBK_DATA_CTRL:
        *reg = val & 1 ? 0 : (val & 0xffff) | (*reg & 0xff0000);
        break;
    default:
        return false;
    }
    return true;
}

static void mdss_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    MsmMdssState *s = opaque;
    uint32_t *reg = mdss_reg(s, addr);
    uint32_t val = value;

    switch (addr) {
    case MDSS_HW_VERSION:
    case MDSS_HW_INTR_STATUS:
    case MDP_HW_VERSION:
    case MDP_INTR_STATUS:
        return;
    case MDP_INTR_CLEAR:
        *mdss_reg(s, MDP_INTR_STATUS) &= ~val;
        break;
    case MDP_INTF1 + INTF_TIMING_ENGINE_EN: {
        bool was = mdss_scanning(s);

        *reg = val;
        if (!was && mdss_scanning(s)) {
            mdss_vsync(s);
        } else if (!mdss_scanning(s)) {
            timer_del(s->vsync);
        }
        break;
    }
    default:
        for (int i = 0; i < NUM_CTLS; i++) {
            if (addr == MDP_CTL(i) + CTL_FLUSH) {
                mdss_flush(s, i);
                return;         /* The bits clear themselves */
            }
            if (addr == MDP_CTL(i) + CTL_START ||
                addr == MDP_CTL(i) + CTL_SW_RESET) {
                return;
            }
        }
        if (addr < s->chip->dsi_base ||
            addr >= s->chip->dsi_base + DSI_SIZE ||
            !dsi_write(s, addr - s->chip->dsi_base, val)) {
            *reg = val;
        }
        break;
    }
    mdss_update_irq(s);
}

static uint64_t rscc_read(void *opaque, hwaddr addr, unsigned size)
{
    MsmMdssState *s = opaque;

    if (addr == RSCC_POWER) {
        return s->rscc[RSCC_CTRL / 4] & RSCC_CTRL_POWER_DOWN ?
               RSCC_POWER_IS_DOWN : 0;
    }
    return s->rscc[addr / 4];
}

static void rscc_write(void *opaque, hwaddr addr, uint64_t value,
                       unsigned size)
{
    MsmMdssState *s = opaque;

    s->rscc[addr / 4] = value;
}

static const MemoryRegionOps rscc_ops = {
    .read = rscc_read,
    .write = rscc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static const MemoryRegionOps mdss_ops = {
    .read = mdss_read,
    .write = mdss_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    /* The Fairphone 4's bootloader reads single bytes */
    .valid = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
    .impl = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static void mdss_reset_hold(Object *obj, ResetType type)
{
    MsmMdssState *s = MSM_MDSS(obj);

    timer_del(s->vsync);
    memset(s->regs, 0, sizeof(s->regs));
    memset(s->rscc, 0, sizeof(s->rscc));
    *mdss_reg(s, MDSS_HW_VERSION) = s->chip->mdss_version;
    *mdss_reg(s, MDP_HW_VERSION) = s->chip->mdp_version;
    *dsi_reg(s, DSI_HW_VERSION) = s->chip->dsi_version;
    s->num_layers = 0;
    s->width = 0;
    s->height = 0;
    s->frames = 0;
    mdss_update_irq(s);
}

static void mdss_realize(DeviceState *dev, Error **errp)
{
    MsmMdssState *s = MSM_MDSS(dev);

    if (s->chip_id >= MSM_MDSS_NUM_CHIPS) {
        error_setg(errp, "%s: unknown chip", TYPE_MSM_MDSS);
        return;
    }
    s->chip = &mdss_chips[s->chip_id];
    memory_region_set_size(&s->iomem, s->chip->mmio_size);
    address_space_init(&s->dma_as,
                       s->dma_mr ? s->dma_mr : get_system_memory(), "mdss");
    s->con = qemu_graphic_console_create(dev, 0, &mdss_gfx_ops, s);
    qemu_console_resize(s->con, s->chip->width, s->chip->height);
    if (s->frames_path) {
        int fd = qemu_open(s->frames_path, O_RDWR, errp);
        void *mem = MAP_FAILED;

        if (fd < 0) {
            return;
        }
        if (!ftruncate(fd, MSM_MDSS_FRAMES_SIZE)) {
            mem = mmap(NULL, MSM_MDSS_FRAMES_SIZE, PROT_READ | PROT_WRITE,
                       MAP_SHARED, fd, 0);
        }
        if (mem == MAP_FAILED) {
            error_setg_errno(errp, errno, "cannot map '%s'", s->frames_path);
            close(fd);
            return;
        }
        close(fd);
        s->shared = mem;
    }
    s->painted_bh = qemu_bh_new(mdss_painted, s);
    s->stopping = false;
    qemu_thread_create(&s->painter, "display", mdss_painter, s,
                       QEMU_THREAD_JOINABLE);
}

static void mdss_unrealize(DeviceState *dev)
{
    MsmMdssState *s = MSM_MDSS(dev);

    s->stopping = true;
    qemu_cond_signal(&s->paint);
    bql_unlock();
    qemu_thread_join(&s->painter);
    bql_lock();
    qemu_bh_delete(s->painted_bh);
    if (s->shared) {
        munmap(s->shared, MSM_MDSS_FRAMES_SIZE);
        s->shared = NULL;
    }
    qemu_graphic_console_close(s->con);
    address_space_destroy(&s->dma_as);
}

static void mdss_init(Object *obj)
{
    MsmMdssState *s = MSM_MDSS(obj);

    memory_region_init_io(&s->iomem, obj, &mdss_ops, s, TYPE_MSM_MDSS,
                          MSM_MDSS_MMIO_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    memory_region_init_io(&s->rscc_iomem, obj, &rscc_ops, s, "rscc",
                          MSM_MDSS_RSCC_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->rscc_iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    s->vsync = timer_new_ns(QEMU_CLOCK_VIRTUAL, mdss_vsync, s);
    qemu_cond_init(&s->paint);
}

static void mdss_finalize(Object *obj)
{
    MsmMdssState *s = MSM_MDSS(obj);

    timer_free(s->vsync);
    qemu_cond_destroy(&s->paint);
}

static const Property mdss_properties[] = {
    DEFINE_PROP_LINK("panel", MsmMdssState, panel, TYPE_MSM_DSI_PANEL,
                     MsmDsiPanelState *),
    DEFINE_PROP_LINK("dma-mr", MsmMdssState, dma_mr, TYPE_MEMORY_REGION,
                     MemoryRegion *),
    DEFINE_PROP_UINT8("chip", MsmMdssState, chip_id, MSM_MDSS_MSM8916),
    DEFINE_PROP_STRING("frames", MsmMdssState, frames_path),
};

static const VMStateDescription vmstate_mdss_layer = {
    .name = "msm-mdss/layer",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(pipe, MsmMdssLayer),
        VMSTATE_UINT32(stage, MsmMdssLayer),
        VMSTATE_UINT32(addr, MsmMdssLayer),
        VMSTATE_UINT32(stride, MsmMdssLayer),
        VMSTATE_UINT32(src_size, MsmMdssLayer),
        VMSTATE_UINT32(src_xy, MsmMdssLayer),
        VMSTATE_UINT32(out_size, MsmMdssLayer),
        VMSTATE_UINT32(out_xy, MsmMdssLayer),
        VMSTATE_UINT32(format, MsmMdssLayer),
        VMSTATE_UINT32(unpack, MsmMdssLayer),
        VMSTATE_UINT32(op_mode, MsmMdssLayer),
        VMSTATE_UINT32(blend_op, MsmMdssLayer),
        VMSTATE_UINT32(fg_alpha, MsmMdssLayer),
        VMSTATE_UINT32(bg_alpha, MsmMdssLayer),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_mdss = {
    .name = TYPE_MSM_MDSS,
    .version_id = 2,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, MsmMdssState, MSM_MDSS_MMIO_SIZE / 4),
        VMSTATE_UINT32_ARRAY(rscc, MsmMdssState, MSM_MDSS_RSCC_SIZE / 4),
        VMSTATE_STRUCT_SUB_ARRAY(layer, MsmMdssState, 0, 4, 1,
                                 vmstate_mdss_layer, MsmMdssLayer),
        VMSTATE_UINT32(num_layers, MsmMdssState),
        VMSTATE_UINT32(width, MsmMdssState),
        VMSTATE_UINT32(height, MsmMdssState),
        VMSTATE_UINT32_ARRAY(border, MsmMdssState, 2),
        VMSTATE_UINT32(frames, MsmMdssState),
        VMSTATE_INT64(frame_start, MsmMdssState),
        VMSTATE_TIMER_PTR(vsync, MsmMdssState),
        VMSTATE_STRUCT_SUB_ARRAY(layer, MsmMdssState, 4,
                                 MSM_MDSS_MAX_LAYERS - 4, 2,
                                 vmstate_mdss_layer, MsmMdssLayer),
        VMSTATE_END_OF_LIST()
    }
};

static void mdss_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->desc = "Qualcomm display subsystem";
    dc->realize = mdss_realize;
    dc->unrealize = mdss_unrealize;
    dc->vmsd = &vmstate_mdss;
    device_class_set_props(dc, mdss_properties);
    rc->phases.hold = mdss_reset_hold;
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
}

static const TypeInfo mdss_types[] = {
    {
        .name = TYPE_MSM_MDSS,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(MsmMdssState),
        .instance_init = mdss_init,
        .instance_finalize = mdss_finalize,
        .class_init = mdss_class_init,
    },
};

DEFINE_TYPES(mdss_types)

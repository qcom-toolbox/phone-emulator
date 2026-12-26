/*
 * Qualcomm Adreno 306 graphics processor: from vertices to pixels
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Fetches vertices, runs the vertex shader, finds the pixels that triangles
 * cover, runs the fragment shader, tests and blends, and copies finished
 * tiles from the graphics memory (GMEM) to the memory of the machine.
 *
 * The first pass, which finds out what is visible in each tile, is skipped:
 * every tile draws everything and drops what lies outside. GMEM has no
 * interleaved layout here, which only the graphics processor itself could
 * see. Not modelled: several samples for each pixel, dithering, logic
 * operations, polygon modes and occlusion queries.
 *
 * Registers from the Freedreno project's documentation (a3xx.xml in Mesa).
 */

#include "qemu/osdep.h"
#include <math.h>
#include "msm_a3xx_internal.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "system/dma.h"

#define GRAS_CL_CLIP_CNTL       0x2040
#define   CLIP_IJ(n)                BIT(12 + (n))
#define   CLIP_DISABLE              BIT(16)
#define   CLIP_ZFAR_DISABLE         BIT(17)
#define   VP_XFORM_DISABLE          BIT(20)
#define   PERSP_DIVISION_DISABLE    BIT(21)
#define   CLIP_ZCOORD               BIT(23)
#define   CLIP_WCOORD               BIT(24)
#define   CLIP_Z_DISABLE            BIT(25)
#define GRAS_CL_VPORT           0x2048
#define GRAS_SU_POINT_SIZE      0x2069
#define GRAS_SU_POLY_OFFSET_SCALE 0x206c
#define GRAS_SU_POLY_OFFSET     0x206d
#define GRAS_SU_MODE_CONTROL    0x2070
#define   SU_CULL_FRONT             BIT(0)
#define   SU_CULL_BACK              BIT(1)
#define   SU_FRONT_CW               BIT(2)
#define   SU_POLY_OFFSET            BIT(11)
#define GRAS_SC_SCREEN_SCISSOR  0x2074
#define GRAS_SC_WINDOW_SCISSOR  0x2079
#define RB_MODE_CONTROL         0x20c0
#define   MODE_GMEM_BYPASS          BIT(7)
#define   MODE_RENDER(v)            extract32(v, 8, 3)
#define   MODE_MRT(v)               extract32(v, 12, 2)
#define RB_RENDER_CONTROL       0x20c1
#define   RENDER_FACENESS           BIT(3)
#define   RENDER_BIN_WIDTH(v)       (extract32(v, 4, 8) << 5)
#define   RENDER_DISABLE_COLOR      BIT(12)
#define   RENDER_ENABLE_GMEM        BIT(13)
#define   RENDER_COORD_MASK(v)      extract32(v, 14, 4)
#define   RENDER_ALPHA_TEST         BIT(22)
#define   RENDER_ALPHA_FUNC(v)      extract32(v, 24, 3)
#define RB_MSAA_CONTROL         0x20c2
#define   MSAA_DISABLE              BIT(10)
#define RB_ALPHA_REF            0x20c3
#define RB_MRT(n)               (0x20c4 + (n) * 4)
#define   MRT_CONTROL               0
#define     MRT_BLEND                   (BIT(4) | BIT(5))
#define     MRT_ROP(v)                  extract32(v, 8, 4)
#define     MRT_COMPONENTS(v)           extract32(v, 24, 4)
#define   MRT_BUF_INFO              1
#define   MRT_BUF_BASE              2
#define   MRT_BLEND_CONTROL         3
#define RB_BLEND_RED            0x20e4
#define RB_CLEAR_COLOR          0x20e8
#define RB_COPY_CONTROL         0x20ec
#define   COPY_DEPTHCLEAR           BIT(3)
#define   COPY_MODE(v)              extract32(v, 4, 3)
#define     COPY_RESOLVE                BIT(0)
#define     COPY_CLEAR                  BIT(1)
#define     COPY_DEPTH                  BIT(2)
#define   COPY_FASTCLEAR(v)         extract32(v, 8, 4)
#define   COPY_GMEM_BASE(v)         ((v) & 0xffffc000)
#define RB_COPY_DEST_BASE       0x20ed
#define RB_COPY_DEST_PITCH      0x20ee
#define RB_COPY_DEST_INFO       0x20ef
#define RB_DEPTH_CONTROL        0x2100
#define   DEPTH_FRAG_WRITES         BIT(0)
#define   DEPTH_TEST                BIT(1)
#define   DEPTH_WRITE               BIT(2)
#define   DEPTH_FUNC(v)             extract32(v, 4, 3)
#define RB_DEPTH_INFO           0x2102
#define RB_DEPTH_PITCH          0x2103
#define RB_STENCIL_CONTROL      0x2104
#define   STENCIL_ENABLE            BIT(0)
#define   STENCIL_ENABLE_BF         BIT(1)
#define RB_STENCIL_CLEAR        0x2105
#define RB_STENCIL_INFO         0x2106
#define RB_STENCIL_PITCH        0x2107
#define RB_STENCILREFMASK       0x2108
#define RB_WINDOW_OFFSET        0x210e
#define PC_PRIM_VTX_CNTL        0x21ec
#define   PC_PRIMITIVE_RESTART      BIT(20)
#define   PC_PROVOKING_LAST         BIT(25)
#define PC_RESTART_INDEX        0x21ed
#define HLSQ_CONTROL_1          0x2201
#define HLSQ_CONTROL_2          0x2202
#define HLSQ_CONTROL_3          0x2203
#define VFD_CONTROL_0           0x2240
#define VFD_CONTROL_1           0x2241
#define VFD_INDEX_MIN           0x2242
#define VFD_INDEX_MAX           0x2243
#define VFD_INSTANCEID_OFFSET   0x2244
#define VFD_INDEX_OFFSET        0x2245
#define VFD_FETCH(n)            (0x2246 + (n) * 2)
#define VFD_DECODE(n)           (0x2266 + (n))
#define VPC_ATTR                0x2280
#define VPC_INTERP(n)           (0x2282 + (n))
#define VPC_PS_REPL(n)          (0x2286 + (n))
#define SP_VS_PARAM             0x22c6
#define SP_VS_OUT(n)            (0x22c7 + (n))
#define SP_VS_VPC_DST(n)        (0x22d0 + (n))
#define SP_VS_OBJ_START         0x22d5
#define SP_VS_LENGTH            0x22df
#define SP_FS_OBJ_START         0x22e3
#define SP_FS_OUTPUT            0x22ec
#define   FS_OUTPUT_DEPTH           BIT(7)
#define SP_FS_MRT(n)            (0x22f0 + (n))
#define SP_FS_LENGTH            0x22ff

/* CP_LOAD_STATE */
#define LOAD_OFFSET(v)          extract32(v, 0, 16)
#define LOAD_SOURCE(v)          extract32(v, 16, 3)
#define LOAD_BLOCK(v)           extract32(v, 19, 3)
#define LOAD_UNITS(v)           extract32(v, 22, 10)
#define   BLOCK_VERT_TEX            0
#define   BLOCK_FRAG_TEX            2
#define   BLOCK_VERT_SHADER         4
#define   BLOCK_FRAG_SHADER         6

enum {
    PASS_RENDER, PASS_TILING, PASS_RESOLVE,
};

enum {
    PRIM_POINTS_SIZED = 1, PRIM_LINES, PRIM_LINE_STRIP, PRIM_TRIANGLES,
    PRIM_FAN, PRIM_STRIP, PRIM_LINE_LOOP, PRIM_RECTS, PRIM_POINTS,
};

#define SRC_MEMORY              0
#define SRC_INLINE              1

#define SUBPIXEL_BITS           8
#define SUBPIXELS               (1 << SUBPIXEL_BITS)
/* Triangles that reach further than this are cut before drawing */
#define GUARD_BAND              16384.0f

typedef struct Vertex {
    float pos[4];               /* Clip space */
    float x, y, z, iw;          /* On the screen */
    float psize;
    float var[A3XX_NUM_VARYINGS];
} Vertex;

/* Where colours or depths go: GMEM or memory */
typedef struct Surface {
    uint8_t *gmem;              /* NULL for memory */
    uint32_t base;
    uint32_t pitch;
    uint8_t cpp;
    uint8_t fmt;
    uint8_t swap;
    uint8_t tile;
} Surface;

typedef struct Target {
    Surface s;
    uint32_t control;
    uint32_t blend;
    uint8_t regid;
    bool half;
} Target;

typedef struct Raster {
    MsmA3xxGfx *g;
    A3xxExec *x;
    const A3xxShader *fs;
    unsigned num_var;
    /* Pixels to draw, the last ones excluded */
    int x0, y0, x1, y1;
    int offset_x, offset_y;
    unsigned num_targets;
    Target target[4];
    Surface depth;
    Surface stencil;
    uint32_t depth_control;
    uint32_t stencil_control;
    uint32_t refmask;
    uint32_t render_control;
    uint32_t mode;
    bool early_depth;
    float blend_color[4];

    /* The triangle being drawn: values at a vertex and their slopes */
    float origin_x, origin_y;
    float b1_dx, b1_dy, b2_dx, b2_dy;
    float iw0, iw1, iw2;
    float z, z1, z2;
    float z_offset;
    bool back;

    unsigned n;
    int px[A3XX_LANES];
    int py[A3XX_LANES];
    bool cover[A3XX_LANES];
    float zs[A3XX_LANES];
} Raster;

static float ctx_float(const MsmA3xxGfx *g, uint32_t reg)
{
    union {
        uint32_t u;
        float f;
    } v = { .u = a3xx_ctx(g, reg) };

    return v.f;
}

/* Memory */

uint8_t *a3xx_map(MsmA3xxGfx *g, uint32_t addr, bool write)
{
    A3xxPage *page = &g->page[addr / A3XX_PAGE_SIZE % A3XX_NUM_PAGES];
    dma_addr_t len = A3XX_PAGE_SIZE;

    /* A page without translation raises an interrupt */
    BQL_LOCK_GUARD();
    if (page->tag && page->host != g->zero && page->host != g->scratch) {
        dma_memory_unmap(g->as, page->host, A3XX_PAGE_SIZE,
                         page->writable ? DMA_DIRECTION_FROM_DEVICE
                                        : DMA_DIRECTION_TO_DEVICE,
                         page->writable ? A3XX_PAGE_SIZE : 0);
    }
    page->tag = (addr & -A3XX_PAGE_SIZE) | 1;
    page->writable = write;
    page->host = dma_memory_map(g->as, addr & -A3XX_PAGE_SIZE, &len,
                                write ? DMA_DIRECTION_FROM_DEVICE
                                      : DMA_DIRECTION_TO_DEVICE,
                                MEMTXATTRS_UNSPECIFIED);
    if (page->host && len < A3XX_PAGE_SIZE) {
        dma_memory_unmap(g->as, page->host, len, DMA_DIRECTION_TO_DEVICE, 0);
        page->host = NULL;
    }
    if (!page->host) {
        page->host = write ? g->scratch : g->zero;
    }
    return page->host + addr % A3XX_PAGE_SIZE;
}

void a3xx_unmap_all(MsmA3xxGfx *g)
{
    for (unsigned i = 0; i < A3XX_NUM_PAGES; i++) {
        A3xxPage *page = &g->page[i];

        if (page->tag && page->host != g->zero && page->host != g->scratch) {
            dma_memory_unmap(g->as, page->host, A3XX_PAGE_SIZE,
                             page->writable ? DMA_DIRECTION_FROM_DEVICE
                                            : DMA_DIRECTION_TO_DEVICE,
                             page->writable ? A3XX_PAGE_SIZE : 0);
        }
        page->tag = 0;
    }
}

static void read_bytes(MsmA3xxGfx *g, uint32_t addr, void *buf, uint32_t len)
{
    uint8_t *out = buf;

    while (len) {
        uint32_t part = MIN(len, A3XX_PAGE_SIZE - addr % A3XX_PAGE_SIZE);

        memcpy(out, a3xx_host(g, addr, false), part);
        out += part;
        addr += part;
        len -= part;
    }
}

/* State */

void a3xx_load_state(MsmA3xxGfx *g, const uint32_t *p, uint32_t n)
{
    unsigned block = LOAD_BLOCK(p[0]);
    bool constants = extract32(p[1], 0, 2) == 1;
    uint32_t offset = LOAD_OFFSET(p[0]);
    uint32_t units = LOAD_UNITS(p[0]);
    uint32_t *to, unit, size;

    switch (block) {
    case BLOCK_VERT_SHADER:
    case BLOCK_FRAG_SHADER:
        if (!constants) {
            return;             /* Instructions are read where they are */
        }
        to = g->consts[block == BLOCK_FRAG_SHADER];
        unit = 2;
        size = A3XX_NUM_CONSTS;
        break;
    case BLOCK_VERT_TEX:
    case BLOCK_FRAG_TEX:
        to = constants ? g->tex[0] : g->samp[0];
        unit = constants ? 4 : 2;
        size = A3XX_NUM_TEXTURES * unit;
        break;
    default:
        to = g->mipaddr;
        unit = 1;
        size = A3XX_NUM_MIPADDRS;
        break;
    }
    offset *= unit;
    units *= unit;
    for (uint32_t i = 0; i < units && offset + i < size; i++) {
        if (!LOAD_SOURCE(p[0])) {
            if (i + 2 >= n) {
                break;
            }
            to[offset + i] = p[i + 2];
        } else {
            to[offset + i] = ldl_le_p(a3xx_host(g, (p[1] & ~3) + i * 4,
                                                false));
        }
    }
}

/* Pixels */

static unsigned color_size(unsigned fmt)
{
    switch (fmt) {
    case 0x14: case 0x15:
        return 1;
    case 0x04:
        return 3;
    case 0x00 ... 0x03: case 0x0c ... 0x0f: case 0x18: case 0x20: case 0x24:
    case 0x28: case 0x2c:
        return 2;
    case 0x1b: case 0x23: case 0x27: case 0x2b: case 0x2f: case 0x31:
    case 0x35: case 0x39:
        return 8;
    case 0x33: case 0x37: case 0x3b:
        return 16;
    }
    return 4;
}

static uint32_t memory_address(const Surface *s, int x, int y)
{
    if (s->tile) {
        return s->base + (y >> 2) * s->pitch +
               ((x >> 2) * 16 + (y & 3) * 4 + (x & 3)) * s->cpp;
    }
    return s->base + y * s->pitch + x * s->cpp;
}

/*
 * The bytes of a pixel, or NULL if they do not exist. Those of three bytes
 * can cross the end of a page; "split" then tells to copy them one by one.
 */
static uint8_t *pixel(Raster *r, const Surface *s, int x, int y, bool *split)
{
    uint32_t addr;

    *split = false;
    if (s->gmem) {
        addr = s->base + (y - r->offset_y) * s->pitch +
               (x - r->offset_x) * s->cpp;
        return addr <= A3XX_GMEM_SIZE - s->cpp ? s->gmem + addr : NULL;
    }
    addr = memory_address(s, x, y);
    *split = addr % A3XX_PAGE_SIZE + s->cpp > A3XX_PAGE_SIZE;
    return a3xx_host(r->g, addr, true);
}

static void write_split(Raster *r, const Surface *s, int x, int y,
                        const uint8_t *buf)
{
    uint32_t addr = memory_address(s, x, y);

    for (int i = 0; i < s->cpp; i++) {
        *a3xx_host(r->g, addr + i, true) = buf[i];
    }
}

static uint16_t float_to_half(float f)
{
    union {
        float f;
        uint32_t u;
    } v = { .f = f };
    uint32_t sign = v.u >> 16 & 0x8000;
    int exp = extract32(v.u, 23, 8) - 112;

    if (exp <= 0) {
        return sign | (uint32_t)(fabsf(f) * (1 << 24) + 0.5f);
    }
    v.u = a3xx_round_half((A3xxU32) { v.u })[0];
    exp = extract32(v.u, 23, 8) - 112;
    return exp >= 31 ? sign | 0x7c00
                     : sign | exp << 10 | extract32(v.u, 13, 10);
}

static uint32_t to_unorm(float v, uint32_t max)
{
    return v > 0 ? MIN(v, 1.0f) * max + 0.5f : 0;
}

static const struct {
    uint8_t bits[4];
} packed_formats[] = {
    [0x00] = { { 5, 6, 5, 0 } },
    [0x01] = { { 5, 5, 5, 1 } },
    [0x03] = { { 4, 4, 4, 4 } },
    [0x04] = { { 8, 8, 8, 0 } },
    [0x08] = { { 8, 8, 8, 8 } },
    [0x0c] = { { 8, 8, 0, 0 } },
    [0x10] = { { 10, 10, 10, 2 } },
    [0x11] = { { 10, 10, 10, 2 } },
    [0x14] = { { 8, 0, 0, 0 } },
    [0x15] = { { 8, 0, 0, 0 } },
};

static bool format_packed(unsigned fmt)
{
    return fmt < ARRAY_SIZE(packed_formats) && packed_formats[fmt].bits[0];
}

/* Which colour is at each position, for the four orders of a format */
static const uint8_t swap_order[4][4] = {
    { 0, 1, 2, 3 }, { 2, 1, 0, 3 }, { 3, 0, 1, 2 }, { 3, 2, 1, 0 },
};

static uint32_t load_packed(const uint8_t *p, unsigned cpp)
{
    return cpp == 3 ? lduw_le_p(p) | p[2] << 16 : ldn_le_p(p, cpp);
}

static void store_packed(uint8_t *p, unsigned cpp, uint32_t v)
{
    if (cpp == 3) {
        stw_le_p(p, v);
        p[2] = v >> 16;
    } else {
        stn_le_p(p, cpp, v);
    }
}

static void color_unpack(const Surface *s, const uint8_t *p, float *c)
{
    c[0] = c[1] = c[2] = 0;
    c[3] = 1;
    if (format_packed(s->fmt)) {
        const uint8_t *bits = packed_formats[s->fmt].bits;
        uint32_t v = load_packed(p, s->cpp);

        for (int i = 0; i < 4 && bits[i]; i++) {
            c[swap_order[s->swap][i]] = extract32(v, 0, bits[i]) /
                                        (float)((1 << bits[i]) - 1);
            v >>= bits[i];
        }
    } else if (s->fmt >= 0x18 && s->fmt <= 0x1b) {
        for (int i = 0; i < s->cpp / 2; i++) {
            c[i] = a3xx_half_to_float(lduw_le_p(p + i * 2));
        }
    } else if (s->fmt >= 0x30 && s->fmt <= 0x33) {
        memcpy(c, p, s->cpp);
    }
}

static void color_pack(const Surface *s, uint8_t *p, const float *c)
{
    if (format_packed(s->fmt)) {
        const uint8_t *bits = packed_formats[s->fmt].bits;
        uint32_t v = 0;
        unsigned at = 0;

        for (int i = 0; i < 4 && bits[i]; i++) {
            v |= to_unorm(c[swap_order[s->swap][i]], (1 << bits[i]) - 1) << at;
            at += bits[i];
        }
        store_packed(p, s->cpp, v);
    } else if (s->fmt >= 0x18 && s->fmt <= 0x1b) {
        for (int i = 0; i < s->cpp / 2; i++) {
            stw_le_p(p + i * 2, float_to_half(c[i]));
        }
    } else if (s->fmt >= 0x30 && s->fmt <= 0x33) {
        memcpy(p, c, s->cpp);
    } else {
        qemu_log_mask(LOG_UNIMP, "%s: colour format 0x%02x\n", TYPE_MSM_A3XX,
                      s->fmt);
    }
}

static float blend_factor(const Raster *r, unsigned factor, const float *src,
                          const float *dst, int c)
{
    float v;

    switch (factor & ~1) {
    case 0:
        return factor & 1;
    case 4:
        v = src[c];
        break;
    case 6:
        v = src[3];
        break;
    case 8:
        v = dst[c];
        break;
    case 10:
        v = dst[3];
        break;
    case 12:
        v = r->blend_color[c];
        break;
    case 14:
        v = r->blend_color[3];
        break;
    case 16:
        return c == 3 ? 1 : MIN(src[3], 1 - dst[3]);
    default:
        qemu_log_mask(LOG_UNIMP, "%s: blend factor %d\n", TYPE_MSM_A3XX,
                      factor);
        return 1;
    }
    return factor & 1 ? 1 - v : v;
}

static float blend_op(unsigned op, float s, float fs, float d, float fd)
{
    switch (op) {
    case 0:
        return s * fs + d * fd;
    case 1:
        return s * fs - d * fd;
    case 2:
        return d * fd - s * fs;
    case 3:
        return MIN(s, d);
    default:
        return MAX(s, d);
    }
}

static void blend(const Raster *r, const Target *t, float *src,
                  const float *dst)
{
    uint32_t v = t->blend;
    float out[4];

    /* What nearly everything uses: colours already multiplied by alpha */
    if (v == 0x07010701 || v == 0x27010701) {
        float rest = 1 - src[3];

        for (int c = 0; c < 4; c++) {
            src[c] += dst[c] * rest;
        }
        return;
    }
    for (int c = 0; c < 4; c++) {
        unsigned at = c == 3 ? 16 : 0;

        out[c] = blend_op(extract32(v, at + 5, 3), src[c],
                          blend_factor(r, extract32(v, at, 5), src, dst, c),
                          dst[c],
                          blend_factor(r, extract32(v, at + 8, 5), src, dst,
                                       c));
    }
    memcpy(src, out, sizeof(out));
}

static void write_colors(Raster *r, const Target *t)
{
    A3xxExec *x = r->x;
    unsigned mask = MRT_COMPONENTS(t->control);
    unsigned all = t->s.fmt == 0x14 || t->s.fmt == 0x15 ? 1 :
                   t->s.fmt == 0x04 || t->s.fmt == 0x00 ? 7 : 15;
    bool blends = t->control & MRT_BLEND;
    bool clamp = format_packed(t->s.fmt);
    const A3xxVec *in[4];

    if (!mask) {
        return;
    }
    for (int c = 0; c < 4; c++) {
        unsigned num = (t->regid + c) & 0xff;

        in[c] = t->half ? &x->half[num] : &x->full[num];
    }
    for (unsigned i = 0; i < r->n; i++) {
        float src[4], dst[4];
        uint8_t *p, buf[16];
        bool split;

        if (!r->cover[i]) {
            continue;
        }
        p = pixel(r, &t->s, r->px[i], r->py[i], &split);
        if (!p) {
            continue;
        }
        if (split) {
            read_bytes(r->g, memory_address(&t->s, r->px[i], r->py[i]), buf,
                       t->s.cpp);
            p = buf;
        }
        for (int c = 0; c < 4; c++) {
            src[c] = in[c]->f[i];
            if (clamp) {
                src[c] = src[c] > 0 ? MIN(src[c], 1.0f) : 0;
            }
        }
        if (blends || (mask & all) != all) {
            color_unpack(&t->s, p, dst);
            if (blends) {
                blend(r, t, src, dst);
            }
            for (int c = 0; c < 4; c++) {
                if (!(mask & BIT(c))) {
                    src[c] = dst[c];
                }
            }
        }
        color_pack(&t->s, p, src);
        if (split) {
            write_split(r, &t->s, r->px[i], r->py[i], buf);
        }
    }
}

/* Depth and stencil */

static bool compare(unsigned func, float a, float b)
{
    return (func & 1 && a < b) || (func & 2 && a == b) || (func & 4 && a > b);
}

static uint8_t stencil_op(unsigned op, uint8_t v, uint8_t ref)
{
    switch (op) {
    case 1:
        return 0;
    case 2:
        return ref;
    case 3:
        return v == 0xff ? v : v + 1;
    case 4:
        return v ? v - 1 : v;
    case 5:
        return ~v;
    case 6:
        return v + 1;
    case 7:
        return v - 1;
    }
    return v;
}

/* 24 bits of depth are above the 8 of the stencil in the same word */
static bool test_pixel(Raster *r, unsigned i)
{
    uint32_t control = r->depth_control;
    uint32_t ops = r->stencil_control;
    bool stencil = ops & STENCIL_ENABLE;
    bool passes = true, depth_ok = true;
    uint8_t *sp = NULL, *zp = NULL, old = 0, new, ref = 0, mask = 0;
    bool split;

    if (stencil) {
        uint32_t refmask = r->refmask;

        if (r->back && ops & STENCIL_ENABLE_BF) {
            refmask = a3xx_ctx(r->g, RB_STENCILREFMASK + 1);
            ops >>= 12;
        }
        sp = pixel(r, &r->stencil, r->px[i], r->py[i], &split);
        if (!sp) {
            return false;
        }
        old = *sp;
        ref = extract32(refmask, 0, 8);
        mask = extract32(refmask, 8, 8);
        passes = compare(extract32(ops, 8, 3), ref & mask, old & mask);
        mask = extract32(refmask, 16, 8);
    }
    if (passes && control & DEPTH_TEST) {
        float z = r->zs[i], was;
        uint32_t fixed = 0, v = 0;

        zp = pixel(r, &r->depth, r->px[i], r->py[i], &split);
        if (!zp) {
            return false;
        }
        switch (r->depth.fmt) {
        case 0:
            fixed = to_unorm(z, 0xffff);
            depth_ok = compare(DEPTH_FUNC(control), fixed, lduw_le_p(zp));
            break;
        case 1:
            /* A float cannot hold 24 bits and a half */
            fixed = z > 0 ? MIN((double)z, 1.0) * 0xffffff + 0.5 : 0;
            v = ldl_le_p(zp);
            depth_ok = compare(DEPTH_FUNC(control), fixed, v >> 8);
            break;
        default:
            memcpy(&was, zp, 4);
            depth_ok = compare(DEPTH_FUNC(control), z, was);
            break;
        }
        if (depth_ok && control & DEPTH_WRITE) {
            switch (r->depth.fmt) {
            case 0:
                stw_le_p(zp, fixed);
                break;
            case 1:
                stl_le_p(zp, fixed << 8 | (v & 0xff));
                break;
            default:
                memcpy(zp, &z, 4);
                break;
            }
        }
    }
    if (stencil) {
        new = stencil_op(extract32(ops, !passes ? 11 : depth_ok ? 14 : 17, 3),
                         old, ref);
        *sp = (old & ~mask) | (new & mask);
    }
    return passes && depth_ok;
}

/* Returns whether anything is left */
static bool test_depth(Raster *r)
{
    bool left = false;

    if (!(r->depth_control & DEPTH_TEST) &&
        !(r->stencil_control & STENCIL_ENABLE)) {
        return true;
    }
    for (unsigned i = 0; i < r->n; i++) {
        if (r->cover[i]) {
            r->cover[i] = test_pixel(r, i);
            left |= r->cover[i];
        }
    }
    return left;
}

/* Fragments */

static void set_input(A3xxExec *x, unsigned regid, const A3xxVec *v)
{
    if (regid < A3XX_REG_NONE) {
        memcpy(x->full[regid].u, v->u, x->n * 4);
    }
}

static void fragment_inputs(Raster *r, const A3xxVec *b1, const A3xxVec *b2,
                            const A3xxVec *w)
{
    MsmA3xxGfx *g = r->g;
    A3xxExec *x = r->x;
    uint32_t clip = a3xx_ctx(g, GRAS_CL_CLIP_CNTL);
    uint32_t regids = a3xx_ctx(g, HLSQ_CONTROL_3);
    uint32_t coord = a3xx_ctx(g, HLSQ_CONTROL_1);
    unsigned coord_mask = RENDER_COORD_MASK(r->render_control);
    A3xxVec v[2];

    for (int n = 0; n < 4; n++) {
        unsigned regid = extract32(regids, n * 8, 8);

        if (!(clip & CLIP_IJ(n))) {
            continue;
        }
        if (n & 1) {
            set_input(x, regid, b1);
            set_input(x, regid + 1, b2);
        } else {
            for (unsigned i = 0; i < x->n; i++) {
                v[0].f[i] = b1->f[i] * r->iw1 * w->f[i];
                v[1].f[i] = b2->f[i] * r->iw2 * w->f[i];
            }
            set_input(x, regid, &v[0]);
            set_input(x, regid + 1, &v[1]);
        }
    }
    if (coord_mask & 3) {
        /* In sixteenths of a pixel */
        for (unsigned i = 0; i < x->n; i++) {
            v[0].i[i] = r->px[i] * 16 + 8;
            v[1].i[i] = r->py[i] * 16 + 8;
        }
        set_input(x, extract32(coord, 16, 8), &v[0]);
        set_input(x, extract32(coord, 16, 8) + 1, &v[1]);
    }
    if (coord_mask & 12) {
        for (unsigned i = 0; i < x->n; i++) {
            v[0].f[i] = r->zs[i];
            v[1].f[i] = 1 / w->f[i];
        }
        set_input(x, extract32(coord, 24, 8), &v[0]);
        set_input(x, extract32(coord, 24, 8) + 1, &v[1]);
    }
    if (r->render_control & RENDER_FACENESS) {
        unsigned regid = extract32(a3xx_ctx(g, HLSQ_CONTROL_2), 2, 8);

        for (unsigned i = 0; i < x->n; i++) {
            v[0].i[i] = r->back ? -1 : 0;
        }
        set_input(x, regid, &v[0]);
        memcpy(x->half[regid].u, v[0].u, x->n * 4);
    }
}

static void flush(Raster *r)
{
    MsmA3xxGfx *g = r->g;
    A3xxExec *x = r->x;
    uint32_t output = a3xx_ctx(g, SP_FS_OUTPUT);
    A3xxVec b1 QEMU_UNINITIALIZED, b2 QEMU_UNINITIALIZED;
    A3xxVec w QEMU_UNINITIALIZED;

    if (!r->n) {
        return;
    }
    x->n = r->n;
    for (unsigned i = 0; i < r->n; i++) {
        float dx = r->px[i] - r->origin_x, dy = r->py[i] - r->origin_y;

        b1.f[i] = dx * r->b1_dx + dy * r->b1_dy;
        b2.f[i] = dx * r->b2_dx + dy * r->b2_dy;
        w.f[i] = 1 / (r->iw0 + b1.f[i] * (r->iw1 - r->iw0) +
                      b2.f[i] * (r->iw2 - r->iw0));
        r->zs[i] = r->z + b1.f[i] * r->z1 + b2.f[i] * r->z2 + r->z_offset;
    }
    if (r->early_depth && !test_depth(r)) {
        r->n = 0;
        return;
    }
    fragment_inputs(r, &b1, &b2, &w);
    if (r->fs->kills) {
        memset(x->killed.u, 0, x->n * 4);
    }
    a3xx_shader_run(x, r->fs);
    if (r->fs->kills) {
        for (unsigned i = 0; i < r->n; i++) {
            r->cover[i] &= !x->killed.u[i];
        }
    }
    if (r->render_control & RENDER_ALPHA_TEST) {
        const Target *t = &r->target[0];
        unsigned num = (t->regid + 3) & 0xff;
        const A3xxVec *a = t->half ? &x->half[num] : &x->full[num];
        float ref = extract32(a3xx_ctx(g, RB_ALPHA_REF), 8, 8);

        for (unsigned i = 0; i < r->n; i++) {
            r->cover[i] &= compare(RENDER_ALPHA_FUNC(r->render_control),
                                   to_unorm(a->f[i], 255), ref);
        }
    }
    if (!r->early_depth) {
        if (output & FS_OUTPUT_DEPTH) {
            memcpy(r->zs, x->full[extract32(output, 8, 8)].f, r->n * 4);
        }
        test_depth(r);
    }
    if (!(r->render_control & RENDER_DISABLE_COLOR)) {
        for (unsigned t = 0; t < r->num_targets; t++) {
            write_colors(r, &r->target[t]);
        }
    }
    r->n = 0;
}

/* Triangles */

static int64_t floor_div(int64_t a, int64_t b)
{
    int64_t q = a / b;

    return q - (a % b && (a < 0) != (b < 0));
}

typedef struct Edge {
    int64_t a, b, c;
} Edge;

static Edge edge(int64_t x0, int64_t y0, int64_t x1, int64_t y1)
{
    Edge e = { .a = y0 - y1, .b = x1 - x0 };

    e.c = -(e.a * x0 + e.b * y0);
    /* A pixel on an edge belongs to the triangle on one side of it only */
    if (!(e.a > 0 || (e.a == 0 && e.b > 0))) {
        e.c -= 1;
    }
    e.a *= SUBPIXELS;
    e.b *= SUBPIXELS;
    return e;
}

static void draw_triangle(Raster *r, const Vertex *v0, const Vertex *v1,
                          const Vertex *v2, const Vertex *flat, bool cull)
{
    MsmA3xxGfx *g = r->g;
    A3xxExec *x = r->x;
    uint32_t mode = r->mode;
    int64_t fx[3], fy[3], area;
    int minx, maxx, miny, maxy;
    double inv;
    Edge e[3];

    if (!isfinite(v0->x + v1->x + v2->x + v0->y + v1->y + v2->y)) {
        return;
    }
    for (int again = 0; ; again++) {
        const Vertex *v[] = { v0, v1, v2 };

        for (int i = 0; i < 3; i++) {
            fx[i] = llrintf(v[i]->x * SUBPIXELS);
            fy[i] = llrintf(v[i]->y * SUBPIXELS);
        }
        area = (fx[1] - fx[0]) * (fy[2] - fy[0]) -
               (fx[2] - fx[0]) * (fy[1] - fy[0]);
        if (area > 0 || again) {
            r->back = !again == !(mode & SU_FRONT_CW);
            break;
        }
        if (!area) {
            return;
        }
        v1 = v[2];
        v2 = v[1];
    }
    if (cull && mode & (r->back ? SU_CULL_BACK : SU_CULL_FRONT)) {
        return;
    }
    minx = MAX(MIN(MIN(fx[0], fx[1]), fx[2]) >> SUBPIXEL_BITS, r->x0);
    miny = MAX(MIN(MIN(fy[0], fy[1]), fy[2]) >> SUBPIXEL_BITS, r->y0);
    maxx = MIN((MAX(MAX(fx[0], fx[1]), fx[2]) >> SUBPIXEL_BITS) + 1, r->x1);
    maxy = MIN((MAX(MAX(fy[0], fy[1]), fy[2]) >> SUBPIXEL_BITS) + 1, r->y1);
    if (minx >= maxx || miny >= maxy) {
        return;
    }

    /* Weights of the second and third vertex, over the screen */
    inv = (double)SUBPIXELS / area;
    r->origin_x = v0->x;
    r->origin_y = v0->y;
    r->b1_dx = (fy[2] - fy[0]) * inv;
    r->b1_dy = (fx[0] - fx[2]) * inv;
    r->b2_dx = (fy[0] - fy[1]) * inv;
    r->b2_dy = (fx[1] - fx[0]) * inv;
    r->iw0 = v0->iw;
    r->iw1 = v1->iw;
    r->iw2 = v2->iw;
    r->z = v0->z;
    r->z1 = v1->z - v0->z;
    r->z2 = v2->z - v0->z;
    r->z_offset = 0;
    if (mode & SU_POLY_OFFSET) {
        float slope = MAX(fabsf(r->z1 * r->b1_dx + r->z2 * r->b2_dx),
                          fabsf(r->z1 * r->b1_dy + r->z2 * r->b2_dy));

        r->z_offset = slope * sextract32(a3xx_ctx(g,
                                         GRAS_SU_POLY_OFFSET_SCALE), 0, 24) /
                      (float)(1 << 20) +
                      (int32_t)a3xx_ctx(g, GRAS_SU_POLY_OFFSET) / 64.0f /
                      (1 << 24);
    }
    for (unsigned i = 0; i < r->num_var; i++) {
        switch (extract32(a3xx_ctx(g, VPC_INTERP(i / 16)), i % 16 * 2, 2)) {
        case 0:
            x->var[0][i] = v0->var[i];
            x->var[1][i] = v1->var[i] - v0->var[i];
            x->var[2][i] = v2->var[i] - v0->var[i];
            continue;
        case 1:
            x->var[0][i] = flat->var[i];
            break;
        case 2:
            x->var[0][i] = 0;
            break;
        default:
            x->var[0][i] = 1;
            break;
        }
        x->var[1][i] = x->var[2][i] = 0;
    }

    e[0] = edge(fx[0], fy[0], fx[1], fy[1]);
    e[1] = edge(fx[1], fy[1], fx[2], fy[2]);
    e[2] = edge(fx[2], fy[2], fx[0], fy[0]);
    /* The fragment shader needs whole squares of two by two pixels */
    for (int y = miny & ~1; y < maxy; y += 2) {
        int64_t from = minx, to = maxx - 1;
        int64_t row[3];

        for (int i = 0; i < 3; i++) {
            int64_t most;

            row[i] = e[i].c + e[i].b * y;
            most = MAX(row[i], row[i] + e[i].b);
            if (e[i].a > 0) {
                from = MAX(from, -floor_div(most, e[i].a));
            } else if (e[i].a < 0) {
                to = MIN(to, floor_div(most, -e[i].a));
            } else if (most < 0) {
                to = from - 1;
            }
        }
        if (from > to) {
            continue;
        }
        for (int px = from & ~1; px <= to; px += 2) {
            unsigned covered = 0;

            for (int i = 0; i < 4; i++) {
                int qx = px + (i & 1), qy = y + (i >> 1);

                if (qx >= minx && qx < maxx && qy >= miny && qy < maxy &&
                    row[0] + e[0].a * qx + (i >> 1) * e[0].b >= 0 &&
                    row[1] + e[1].a * qx + (i >> 1) * e[1].b >= 0 &&
                    row[2] + e[2].a * qx + (i >> 1) * e[2].b >= 0) {
                    covered |= BIT(i);
                }
            }
            if (!covered) {
                continue;
            }
            for (int i = 0; i < 4; i++) {
                r->px[r->n + i] = px + (i & 1);
                r->py[r->n + i] = y + (i >> 1);
                r->cover[r->n + i] = covered & BIT(i);
            }
            r->n += 4;
            if (r->n == A3XX_LANES) {
                flush(r);
            }
        }
    }
    flush(r);
}

static void to_screen(const MsmA3xxGfx *g, Vertex *v)
{
    uint32_t clip = a3xx_ctx(g, GRAS_CL_CLIP_CNTL);
    float iw = clip & PERSP_DIVISION_DISABLE ? 1 : 1 / v->pos[3];

    v->iw = iw;
    v->x = v->pos[0] * iw;
    v->y = v->pos[1] * iw;
    v->z = v->pos[2] * iw;
    if (!(clip & VP_XFORM_DISABLE)) {
        v->x = v->x * ctx_float(g, GRAS_CL_VPORT + 1) +
               ctx_float(g, GRAS_CL_VPORT);
        v->y = v->y * ctx_float(g, GRAS_CL_VPORT + 3) +
               ctx_float(g, GRAS_CL_VPORT + 2);
        v->z = v->z * ctx_float(g, GRAS_CL_VPORT + 5) +
               ctx_float(g, GRAS_CL_VPORT + 4);
    }
}

/* Below this a vertex is as good as behind the viewer */
#define W_MIN                   0.000001f

/* Distance to one of the planes that bound what can be drawn */
static float plane_distance(const MsmA3xxGfx *g, const Vertex *v, int plane)
{
    float pos_w = v->pos[3];

    switch (plane) {
    case 0:
        return pos_w - W_MIN;
    case 1:
        return v->pos[2] + pos_w;
    case 2:
        return pos_w - v->pos[2];
    default: {
        int axis = (plane - 3) / 2;
        float limit = GUARD_BAND * pos_w /
                      MAX(fabsf(ctx_float(g, GRAS_CL_VPORT + 1 + axis * 2)),
                          1);

        return plane & 1 ? limit + v->pos[axis] : limit - v->pos[axis];
    }
    }
}

static void clip_triangle(Raster *r, const Vertex *v0, const Vertex *v1,
                          const Vertex *v2, const Vertex *flat)
{
    MsmA3xxGfx *g = r->g;
    uint32_t clip = a3xx_ctx(g, GRAS_CL_CLIP_CNTL);
    const Vertex *v[] = { v0, v1, v2 };
    g_autofree Vertex *poly = NULL;
    Vertex *in, *out, *spare;
    unsigned planes = 0x79, n = 3;

    if (clip & (CLIP_DISABLE | PERSP_DIVISION_DISABLE | VP_XFORM_DISABLE)) {
        draw_triangle(r, v0, v1, v2, flat, true);
        return;
    }
    if (!(clip & CLIP_Z_DISABLE)) {
        planes |= clip & CLIP_ZFAR_DISABLE ? BIT(1) : BIT(1) | BIT(2);
    }
    for (int p = 0; p < 7; p++) {
        unsigned outside = 0;

        for (int i = 0; i < 3 && planes & BIT(p); i++) {
            outside += plane_distance(g, v[i], p) < 0;
        }
        if (outside == 3) {
            return;
        }
        if (!outside) {
            planes &= ~BIT(p);
        }
    }
    if (!planes) {
        draw_triangle(r, v0, v1, v2, flat, true);
        return;
    }
    poly = g_new(Vertex, 32);
    in = poly;
    out = poly + 16;
    for (int i = 0; i < 3; i++) {
        in[i] = *v[i];
    }
    for (int p = 0; p < 7 && n; p++) {
        unsigned m = 0;

        if (!(planes & BIT(p))) {
            continue;
        }
        for (unsigned i = 0; i < n; i++) {
            const Vertex *a = &in[i], *b = &in[(i + 1) % n];
            float da = plane_distance(g, a, p), db = plane_distance(g, b, p);

            if (da >= 0) {
                out[m++] = *a;
            }
            if ((da >= 0) != (db >= 0)) {
                float f = da / (da - db);
                Vertex *o = &out[m++];

                for (int c = 0; c < 4; c++) {
                    o->pos[c] = a->pos[c] + (b->pos[c] - a->pos[c]) * f;
                }
                for (unsigned c = 0; c < r->num_var; c++) {
                    o->var[c] = a->var[c] + (b->var[c] - a->var[c]) * f;
                }
            }
        }
        n = m;
        spare = in;
        in = out;
        out = spare;
    }
    for (unsigned i = 0; i < n; i++) {
        to_screen(g, &in[i]);
    }
    for (unsigned i = 2; i < n; i++) {
        draw_triangle(r, &in[0], &in[i - 1], &in[i], flat, true);
    }
}

static void draw_line(Raster *r, const Vertex *a, const Vertex *b)
{
    float half = MAX(extract32(r->mode, 3, 8) / 4.0f, 0.5f);
    bool flat = fabsf(b->x - a->x) >= fabsf(b->y - a->y);
    float dx = flat ? 0 : half, dy = flat ? half : 0;
    Vertex v[4] = { *a, *b, *b, *a };

    /* As wide as asked along the axis that it follows least */
    for (int i = 0; i < 4; i++) {
        v[i].x += i < 2 ? -dx : dx;
        v[i].y += i < 2 ? -dy : dy;
    }
    draw_triangle(r, &v[0], &v[1], &v[2], b, false);
    draw_triangle(r, &v[0], &v[2], &v[3], b, false);
}

/*
 * Two opposite corners describe a rectangle. Points can have varyings replaced
 * by the place within the point; drivers leave that on for real rectangles,
 * where it has no effect.
 */
static void draw_rect(Raster *r, const Vertex *a, const Vertex *b, bool point)
{
    Vertex c[4] = { *a, *a, *a, *b };

    c[1].x = b->x;
    c[2].y = b->y;
    for (unsigned i = 0; i < r->num_var; i++) {
        unsigned repl = extract32(a3xx_ctx(r->g, VPC_PS_REPL(i / 16)),
                                  i % 16 * 2, 2);

        if (point && repl) {
            for (int n = 0; n < 4; n++) {
                float s = n & 1, t = n >> 1;

                c[n].var[i] = repl == 1 ? s : repl == 2 ? t : 1 - t;
            }
        } else {
            /* Pairs of coordinates: the first follows x, the second y */
            c[i & 1 ? 2 : 1].var[i] = b->var[i];
        }
    }
    draw_triangle(r, &c[0], &c[1], &c[3], b, false);
    draw_triangle(r, &c[0], &c[3], &c[2], b, false);
}

static void draw_point(Raster *r, const Vertex *v, bool sized)
{
    float half = (sized ? v->psize :
                  (int32_t)a3xx_ctx(r->g, GRAS_SU_POINT_SIZE) / 16.0f) / 2;
    Vertex a = *v, b = *v;

    a.x -= half;
    a.y -= half;
    b.x += half;
    b.y += half;
    draw_rect(r, &a, &b, true);
}

/* Vertices */

static void decode_attribute(const uint8_t *p, uint32_t decode, float *f)
{
    enum { UNORM, SNORM, UINT, SINT, FLOAT, FIXED } kind;
    static const uint8_t kinds[] = {
        FLOAT, FLOAT, FIXED, FLOAT, SINT, UINT, SNORM, UNORM,
        UINT, SINT, UINT, UNORM, SINT, SNORM,
    };
    unsigned fmt = extract32(decode, 6, 6);
    bool integer = extract32(decode, 20, 1);
    unsigned swap = extract32(decode, 22, 2);
    unsigned count = (fmt & 3) + 1, bits;
    uint32_t packed = 0, bits10[] = { 10, 10, 10, 2 };
    union {
        uint32_t u;
        int32_t i;
        float f;
    } out[4] = { };

    if (integer) {
        out[3].u = 1;
    } else {
        out[3].f = 1;
    }
    if (fmt >= 0x38) {
        static const uint8_t packed_kinds[] = { UINT, UNORM, SINT, SNORM };

        kind = packed_kinds[fmt & 3];
        count = 4;
        bits = 0;
        packed = ldl_le_p(p);
    } else {
        kind = kinds[fmt >> 2];
        bits = fmt >= 0x28 ? 8 : fmt >= 0x20 || fmt < 4 ||
               (fmt >= 8 && fmt < 12) ? 32 : 16;
    }
    for (unsigned c = 0; c < count; c++) {
        unsigned size = bits ? bits : bits10[c];
        uint32_t v = bits ? ldn_le_p(p + c * bits / 8, bits / 8)
                          : extract32(packed, 0, size);
        int32_t s = sextract32(v, 0, size);
        unsigned to = count == 4 ? swap_order[swap][c] : c;

        packed >>= size & 31;
        switch (kind) {
        case UNORM:
            out[to].f = v / (float)MAKE_64BIT_MASK(0, size);
            break;
        case SNORM:
            out[to].f = MAX(s / (float)MAKE_64BIT_MASK(0, size - 1), -1.0f);
            break;
        case UINT:
            if (integer) {
                out[to].u = v;
            } else {
                out[to].f = v;
            }
            break;
        case SINT:
            if (integer) {
                out[to].i = s;
            } else {
                out[to].f = s;
            }
            break;
        case FLOAT:
            if (size == 16) {
                out[to].f = a3xx_half_to_float(v);
            } else {
                out[to].u = v;
            }
            break;
        case FIXED:
            out[to].f = s / 65536.0f;
            break;
        }
    }
    memcpy(f, out, sizeof(out));
}

static void fetch_vertices(MsmA3xxGfx *g, const uint32_t *index, unsigned n,
                           uint32_t instance)
{
    A3xxExec *x = &g->exec;
    uint32_t control = a3xx_ctx(g, VFD_CONTROL_0);
    uint32_t regids = a3xx_ctx(g, VFD_CONTROL_1);
    unsigned decodes = MIN(extract32(control, 22, 5), 16);
    unsigned fetches = MIN(extract32(control, 27, 5), 16);
    unsigned fetch = 0, offset = 0;

    for (unsigned d = 0; d < decodes && fetch < fetches; d++) {
        uint32_t decode = a3xx_ctx(g, VFD_DECODE(d));
        uint32_t info = a3xx_ctx(g, VFD_FETCH(fetch));
        uint32_t addr = a3xx_ctx(g, VFD_FETCH(fetch) + 1) + offset;
        uint32_t stride = extract32(info, 7, 9);
        unsigned regid = extract32(decode, 12, 8);
        unsigned size = MIN(extract32(decode, 24, 5), 16);

        for (unsigned i = 0; i < n; i++) {
            uint32_t at = info & BIT(16) ?
                          instance / MAX(extract32(info, 24, 8), 1) : index[i];
            uint8_t buf[16] = { };
            float v[4];

            read_bytes(g, addr + at * stride, buf, size);
            decode_attribute(buf, decode, v);
            for (unsigned c = 0; c < 4; c++) {
                if (decode & BIT(c)) {
                    x->full[(regid + c) & 0xff].f[i] = v[c];
                }
            }
        }
        if (decode & BIT(30)) {
            fetch++;
            offset = 0;
        } else {
            offset += size;
        }
    }
    for (unsigned i = 0; i < n; i++) {
        if (extract32(regids, 16, 8) < A3XX_REG_NONE) {
            x->full[extract32(regids, 16, 8)].u[i] = index[i];
        }
        if (extract32(regids, 24, 8) < A3XX_REG_NONE) {
            x->full[extract32(regids, 24, 8)].u[i] = instance;
        }
    }
}

static void run_vertices(MsmA3xxGfx *g, const A3xxShader *vs, Vertex *out,
                         const uint32_t *index, unsigned n, uint32_t instance)
{
    A3xxExec *x = &g->exec;
    uint32_t param = a3xx_ctx(g, SP_VS_PARAM);
    unsigned pos = extract32(param, 0, 8), psize = extract32(param, 8, 8);
    unsigned outputs = MIN(extract32(param, 20, 5), 16);

    fetch_vertices(g, index, n, instance);
    x->n = ROUND_UP(n, 4);
    x->consts = g->consts[0];
    x->fragment = false;
    a3xx_shader_run(x, vs);

    for (unsigned i = 0; i < n; i++) {
        for (unsigned c = 0; c < 4; c++) {
            out[i].pos[c] = x->full[(pos + c) & 0xff].f[i];
        }
        out[i].psize = psize < A3XX_REG_NONE ? x->full[psize].f[i] : 1;
        to_screen(g, &out[i]);
    }
    for (unsigned o = 0; o < outputs; o++) {
        uint32_t v = a3xx_ctx(g, SP_VS_OUT(o / 2)) >> (o & 1 ? 16 : 0);
        unsigned loc = extract32(a3xx_ctx(g, SP_VS_VPC_DST(o / 4)),
                                 o % 4 * 8, 7);

        for (unsigned c = 0; c < 4; c++) {
            unsigned num = (extract32(v, 0, 8) + c) & 0xff;
            const A3xxVec *from = v & BIT(8) ? &x->half[num] : &x->full[num];

            if (!(v & BIT(9 + c))) {
                continue;
            }
            /* The first eight places are for the position and point size */
            if (loc >= 8 && loc - 8 < A3XX_NUM_VARYINGS) {
                for (unsigned i = 0; i < n; i++) {
                    out[i].var[loc - 8] = from->f[i];
                }
            }
            loc++;
        }
    }
}

/* Copies a tile to memory, clears it, or both */
static void resolve(Raster *r)
{
    MsmA3xxGfx *g = r->g;
    uint32_t control = a3xx_ctx(g, RB_COPY_CONTROL);
    uint32_t info = a3xx_ctx(g, RB_COPY_DEST_INFO);
    unsigned mode = COPY_MODE(control);
    Surface to = {
        .base = (a3xx_ctx(g, RB_COPY_DEST_BASE) >> 4) << 5,
        .pitch = a3xx_ctx(g, RB_COPY_DEST_PITCH) << 5,
        .fmt = extract32(info, 2, 6),
        .swap = extract32(info, 8, 2),
        .tile = extract32(info, 0, 2),
    };
    Surface from;

    to.cpp = color_size(to.fmt);
    /*
     * Only the width of tiles and the destination describe what is in GMEM.
     * Drivers leave the registers of render targets as they were.
     */
    from = (Surface) {
        .gmem = g->gmem,
        .base = COPY_GMEM_BASE(control),
        .pitch = RENDER_BIN_WIDTH(r->render_control) * to.cpp,
        .cpp = to.cpp,
        .fmt = to.fmt,
        .swap = mode & COPY_DEPTH ? to.swap : 0,
    };
    if (to.tile > 1) {
        qemu_log_mask(LOG_UNIMP, "%s: copy to layout %d\n", TYPE_MSM_A3XX,
                      to.tile);
    }
    for (int y = r->y0; y < r->y1; y++) {
        for (int x = r->x0; x < r->x1; x++) {
            bool split, same = from.swap == to.swap;
            uint8_t *in = pixel(r, &from, x, y, &split), *out, buf[16];

            if (!in) {
                break;
            }
            if (mode & COPY_RESOLVE) {
                out = pixel(r, &to, x, y, &split);
                if (split) {
                    out = buf;
                }
                if (same) {
                    memcpy(out, in, to.cpp);
                } else {
                    float c[4];

                    color_unpack(&from, in, c);
                    color_pack(&to, out, c);
                }
                if (split) {
                    write_split(r, &to, x, y, buf);
                }
            }
            for (int b = 0; mode & COPY_CLEAR && b < from.cpp; b++) {
                in[b] = a3xx_ctx(g, RB_CLEAR_COLOR + b / 4) >> (b % 4 * 8);
            }
        }
    }
}

static Surface surface_gmem(MsmA3xxGfx *g, bool gmem)
{
    return (Surface) { .gmem = gmem ? g->gmem : NULL };
}

static void setup(Raster *r)
{
    MsmA3xxGfx *g = r->g;
    uint32_t screen[2], window[2];
    uint32_t mode = a3xx_ctx(g, RB_MODE_CONTROL);
    bool gmem = !(mode & MODE_GMEM_BYPASS);
    uint32_t offset = a3xx_ctx(g, RB_WINDOW_OFFSET);
    uint32_t info;

    for (int i = 0; i < 2; i++) {
        screen[i] = a3xx_ctx(g, GRAS_SC_SCREEN_SCISSOR + i);
        window[i] = a3xx_ctx(g, GRAS_SC_WINDOW_SCISSOR + i);
    }
    r->x0 = MAX(extract32(screen[0], 0, 15), extract32(window[0], 0, 15));
    r->y0 = MAX(extract32(screen[0], 16, 15), extract32(window[0], 16, 15));
    r->x1 = MIN(extract32(screen[1], 0, 15), extract32(window[1], 0, 15)) + 1;
    r->y1 = MIN(extract32(screen[1], 16, 15), extract32(window[1], 16, 15)) +
            1;
    r->render_control = a3xx_ctx(g, RB_RENDER_CONTROL);
    if (gmem) {
        uint32_t width = RENDER_BIN_WIDTH(r->render_control);

        /*
         * Without this bit, positions are those in the tile. Inferred:
         * Qualcomm's driver clears a tile this way while the window is still
         * at the previous one, and Freedreno loads tiles without the bit.
         */
        if (r->render_control & RENDER_ENABLE_GMEM) {
            r->offset_x = extract32(offset, 0, 16);
            r->offset_y = extract32(offset, 16, 16);
        }
        r->x0 = MAX(r->x0, r->offset_x);
        r->y0 = MAX(r->y0, r->offset_y);
        if (width) {
            r->x1 = MIN(r->x1, r->offset_x + (int)width);
        }
    }

    r->num_targets = MODE_MRT(mode) + 1;
    for (unsigned i = 0; i < r->num_targets; i++) {
        Target *t = &r->target[i];
        uint32_t out = a3xx_ctx(g, SP_FS_MRT(i));

        info = a3xx_ctx(g, RB_MRT(i) + MRT_BUF_INFO);
        t->s = surface_gmem(g, gmem);
        t->s.base = (a3xx_ctx(g, RB_MRT(i) + MRT_BUF_BASE) >> 4) << 5;
        t->s.pitch = extract32(info, 17, 15) << 5;
        t->s.fmt = extract32(info, 0, 6);
        /* Copying to memory changes the order of components */
        t->s.swap = gmem ? 0 : extract32(info, 10, 2);
        t->s.tile = extract32(info, 6, 2);
        t->s.cpp = color_size(t->s.fmt);
        t->control = a3xx_ctx(g, RB_MRT(i) + MRT_CONTROL);
        t->blend = a3xx_ctx(g, RB_MRT(i) + MRT_BLEND_CONTROL);
        t->regid = extract32(out, 0, 8);
        t->half = extract32(out, 8, 1);
        if (MRT_ROP(t->control) != 0xc) {
            qemu_log_mask(LOG_UNIMP, "%s: raster operation %d\n",
                          TYPE_MSM_A3XX, MRT_ROP(t->control));
        }
        if (!gmem && t->s.tile > 1) {
            qemu_log_mask(LOG_UNIMP, "%s: drawing to layout %d\n",
                          TYPE_MSM_A3XX, t->s.tile);
        }
    }
    if (!(a3xx_ctx(g, RB_MSAA_CONTROL) & MSAA_DISABLE)) {
        qemu_log_mask(LOG_UNIMP, "%s: several samples for each pixel\n",
                      TYPE_MSM_A3XX);
    }

    info = a3xx_ctx(g, RB_DEPTH_INFO);
    r->depth = surface_gmem(g, gmem);
    r->depth.fmt = extract32(info, 0, 2);
    r->depth.cpp = r->depth.fmt ? 4 : 2;
    r->depth.base = (info >> 11) << 12;
    r->depth.pitch = a3xx_ctx(g, RB_DEPTH_PITCH) << 3;
    if (r->depth.fmt == 1) {
        r->stencil = r->depth;
    } else {
        r->stencil = surface_gmem(g, gmem);
        r->stencil.cpp = 1;
        r->stencil.base = (a3xx_ctx(g, RB_STENCIL_INFO) >> 11) << 12;
        r->stencil.pitch = a3xx_ctx(g, RB_STENCIL_PITCH) << 3;
    }
    if (gmem) {
        /*
         * GMEM has room for exactly one tile. Qualcomm's driver sometimes
         * leaves another pitch in RB_MRT_BUF_INFO, which has no effect.
         */
        uint32_t width = RENDER_BIN_WIDTH(r->render_control);

        for (unsigned i = 0; i < r->num_targets; i++) {
            r->target[i].s.pitch = width * r->target[i].s.cpp;
        }
        r->depth.pitch = width * r->depth.cpp;
        r->stencil.pitch = width * r->stencil.cpp;
    }
    r->depth_control = a3xx_ctx(g, RB_DEPTH_CONTROL);
    r->stencil_control = a3xx_ctx(g, RB_STENCIL_CONTROL);
    r->refmask = a3xx_ctx(g, RB_STENCILREFMASK);
    r->mode = a3xx_ctx(g, GRAS_SU_MODE_CONTROL);
    for (int i = 0; i < 4; i++) {
        r->blend_color[i] = a3xx_half_to_float(a3xx_ctx(g, RB_BLEND_RED + i) >>
                                               16);
    }
}

static void draw_primitives(Raster *r, unsigned type, const Vertex *v,
                            const uint32_t *order, unsigned n)
{
    bool last = a3xx_ctx(r->g, PC_PRIM_VTX_CNTL) & PC_PROVOKING_LAST;
#define V(i) (&v[order[i]])

    switch (type) {
    case PRIM_TRIANGLES:
        for (unsigned i = 0; i + 2 < n; i += 3) {
            clip_triangle(r, V(i), V(i + 1), V(i + 2), V(last ? i + 2 : i));
        }
        break;
    case PRIM_STRIP:
        for (unsigned i = 0; i + 2 < n; i++) {
            unsigned odd = i & 1;

            clip_triangle(r, V(i + odd), V(i + !odd), V(i + 2),
                          V(last ? i + 2 : i));
        }
        break;
    case PRIM_FAN:
        for (unsigned i = 1; i + 1 < n; i++) {
            clip_triangle(r, V(0), V(i), V(i + 1), V(last ? i + 1 : i));
        }
        break;
    case PRIM_RECTS:
        for (unsigned i = 0; i + 1 < n; i += 2) {
            draw_rect(r, V(i), V(i + 1), false);
        }
        break;
    case PRIM_LINES:
        for (unsigned i = 0; i + 1 < n; i += 2) {
            draw_line(r, V(i), V(i + 1));
        }
        break;
    case PRIM_LINE_STRIP:
    case PRIM_LINE_LOOP:
        for (unsigned i = 0; i + 1 < n; i++) {
            draw_line(r, V(i), V(i + 1));
        }
        if (type == PRIM_LINE_LOOP && n > 2) {
            draw_line(r, V(n - 1), V(0));
        }
        break;
    case PRIM_POINTS_SIZED:
    case PRIM_POINTS:
        for (unsigned i = 0; i < n; i++) {
            draw_point(r, V(i), type == PRIM_POINTS_SIZED);
        }
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "%s: primitive type %d\n", TYPE_MSM_A3XX,
                      type);
        break;
    }
#undef V
}

/*
 * Reads the indices. Those that appear next to each other are often the same,
 * so "order" says which of the vertices to use at each place.
 */
static unsigned read_indices(MsmA3xxGfx *g, const uint32_t *p, uint32_t n,
                             bool inline_idx, uint32_t count,
                             uint32_t *index, uint32_t *order)
{
    bool restart = a3xx_ctx(g, PC_PRIM_VTX_CNTL) & PC_PRIMITIVE_RESTART;
    uint32_t initiator = p[1];
    unsigned source = extract32(initiator, 6, 2);
    unsigned size = initiator & BIT(11) ? 4 : initiator & BIT(13) ? 1 : 2;
    g_autofree uint8_t *raw = NULL;
    uint32_t min = UINT32_MAX, max = 0, unique = 0;
    g_autofree uint32_t *slot = NULL;

    if (source == SRC_MEMORY && n >= 5) {
        raw = g_malloc0((size_t)count * size);
        read_bytes(g, p[3], raw, MIN(count * size, p[4]));
    }
    for (uint32_t i = 0; i < count; i++) {
        uint32_t v = i;

        if (source == SRC_MEMORY && raw) {
            v = ldn_le_p(raw + i * size, size);
        } else if (source == SRC_INLINE && inline_idx) {
            uint32_t at = 3 + i * size / 4;

            v = at < n ? extract32(p[at], i * size % 4 * 8, size * 8) : 0;
        }
        order[i] = i;
        index[i] = v;
        if (restart && v == (a3xx_ctx(g, PC_RESTART_INDEX) &
                             MAKE_64BIT_MASK(0, size * 8))) {
            order[i] = UINT32_MAX;          /* Starts another primitive */
        } else {
            min = MIN(min, v);
            max = MAX(max, v);
        }
    }
    if (source != SRC_MEMORY || min > max || max - min > count * 4) {
        return count;
    }
    slot = g_new0(uint32_t, max - min + 1);
    for (uint32_t i = 0; i < count; i++) {
        uint32_t v = index[i];

        if (order[i] == UINT32_MAX) {
            continue;
        }
        if (!slot[v - min]) {
            slot[v - min] = ++unique;
            index[unique - 1] = v;
        }
        order[i] = slot[v - min] - 1;
    }
    return unique;
}

void a3xx_draw(MsmA3xxGfx *g, const uint32_t *p, uint32_t n, bool inline_idx)
{
    uint32_t count = p[2] & 0xffffff;
    unsigned instances = MAX(extract32(p[1], 24, 8), 1);
    unsigned type = extract32(p[1], 0, 6);
    unsigned pass = MODE_RENDER(a3xx_ctx(g, RB_MODE_CONTROL));
    uint32_t output = a3xx_ctx(g, SP_FS_OUTPUT);
    g_autofree Raster *r = NULL;
    g_autofree uint32_t *index = NULL, *order = NULL;
    g_autofree Vertex *v = NULL;
    const A3xxShader *vs, *fs;
    uint32_t used;

    if (pass > PASS_RESOLVE || pass == PASS_TILING || !count) {
        return;
    }
    r = g_new0(Raster, 1);
    r->g = g;
    r->x = &g->exec;
    r->x->gfx = g;
    setup(r);
    if (r->x0 >= r->x1 || r->y0 >= r->y1) {
        return;
    }
    if (pass == PASS_RESOLVE) {
        resolve(r);
        return;
    }
    for (unsigned i = 0; i < A3XX_NUM_TEXTURES; i++) {
        g->texture[i].valid = false;
    }
    vs = a3xx_shader_get(g, false, a3xx_ctx(g, SP_VS_OBJ_START) & ~0x1f,
                         a3xx_ctx(g, SP_VS_LENGTH) * 4);
    fs = a3xx_shader_get(g, true, a3xx_ctx(g, SP_FS_OBJ_START) & ~0x1f,
                         a3xx_ctx(g, SP_FS_LENGTH) * 4);
    if (!vs->count || !fs->count) {
        return;
    }
    r->fs = fs;
    r->num_var = MIN(extract32(a3xx_ctx(g, VPC_ATTR), 0, 9),
                     A3XX_NUM_VARYINGS);
    r->early_depth = !fs->kills && !(output & FS_OUTPUT_DEPTH) &&
                     !(r->depth_control & DEPTH_FRAG_WRITES) &&
                     !(r->render_control & RENDER_ALPHA_TEST);

    index = g_new(uint32_t, count);
    order = g_new(uint32_t, count);
    used = read_indices(g, p, n, inline_idx, count, index, order);
    for (uint32_t i = 0; i < used; i++) {
        uint32_t at = index[i] + a3xx_ctx(g, VFD_INDEX_OFFSET);

        index[i] = MIN(MAX(at, a3xx_ctx(g, VFD_INDEX_MIN)),
                       a3xx_ctx(g, VFD_INDEX_MAX));
    }
    v = g_new0(Vertex, used);
    for (unsigned instance = 0; instance < instances; instance++) {
        for (uint32_t i = 0; i < used; i += A3XX_LANES) {
            run_vertices(g, vs, v + i, index + i, MIN(used - i, A3XX_LANES),
                         instance + a3xx_ctx(g, VFD_INSTANCEID_OFFSET));
        }
        r->x->consts = g->consts[1];
        r->x->fragment = true;
        for (uint32_t i = 0; i < count;) {
            uint32_t end = i;

            while (end < count && order[end] != UINT32_MAX) {
                end++;
            }
            draw_primitives(r, type, v, order + i, end - i);
            i = end + 1;
        }
    }
}

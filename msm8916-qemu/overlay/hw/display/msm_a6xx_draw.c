/*
 * Qualcomm Adreno 619 graphics processor: from vertices to pixels
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Fetches vertices, runs the vertex shader, finds the pixels that triangles
 * cover, runs the fragment shader, tests and blends, and copies between the
 * graphics memory (GMEM) and the memory of the machine.
 *
 * The first pass, which finds out what is visible in each tile, is skipped:
 * every tile draws everything and drops what lies outside. GMEM has no
 * interleaved layout here, which only the graphics processor itself could
 * see. With several samples for each pixel, everything is drawn once for each
 * sample; outside of GMEM there is one, whatever drivers ask for. Not modelled:
 * dithering, polygon modes, geometry and tessellation shaders, transform
 * feedback and occlusion queries.
 *
 * Registers from the Freedreno project's documentation (a6xx.xml in Mesa).
 */

#include "qemu/osdep.h"
#include <math.h>
#include "msm_a6xx_internal.h"
#include "qemu/bswap.h"
#include "qemu/log.h"

#define GRAS_CL_CNTL            0x8000
#define   CLIP_DISABLE              BIT(0)
#define   CLIP_ZNEAR_DISABLE        BIT(1)
#define   CLIP_ZFAR_DISABLE         BIT(2)
#define   CLIP_ZERO_TO_ONE          BIT(6)
#define   VP_XFORM_DISABLE          BIT(8)
#define   PERSP_DIVISION_DISABLE    BIT(9)
#define GRAS_CL_VPORT           0x8010
#define GRAS_SU_CNTL            0x8090
#define   SU_CULL_FRONT             BIT(0)
#define   SU_CULL_BACK              BIT(1)
#define   SU_FRONT_CW               BIT(2)
#define   SU_POLY_OFFSET            BIT(11)
#define GRAS_SU_POINT_SIZE      0x8092
#define GRAS_SU_POLY_OFFSET_SCALE 0x8095
#define GRAS_SU_POLY_OFFSET     0x8096
#define GRAS_SC_SCREEN_SCISSOR  0x80b0
#define GRAS_SC_VIEWPORT_SCISSOR 0x80d0
#define GRAS_SC_WINDOW_SCISSOR  0x80f0
#define GRAS_A2D_BLT_CNTL       0x8400
#define   A2D_ROTATE(v)             extract32(v, 0, 3)
#define   A2D_SOLID_COLOR           BIT(7)
#define   A2D_SCISSOR               BIT(16)
#define   A2D_MASK(v)               extract32(v, 20, 4)
#define   A2D_IFMT(v)               extract32(v, 24, 3)
#define     IFMT_INTEGER                5
#define GRAS_A2D_SRC_XMIN       0x8401
#define GRAS_A2D_SRC_XMAX       0x8402
#define GRAS_A2D_SRC_YMIN       0x8403
#define GRAS_A2D_SRC_YMAX       0x8404
#define GRAS_A2D_DEST_TL        0x8405
#define GRAS_A2D_DEST_BR        0x8406
#define GRAS_A2D_SCISSOR_TL     0x840a
#define GRAS_A2D_SCISSOR_BR     0x840b
#define RB_CNTL                 0x8800
#define   BIN_WIDTH(v)              (extract32(v, 0, 6) << 5)
#define   BIN_HEIGHT(v)             (extract32(v, 8, 7) << 4)
#define   CNTL_RENDER_MODE(v)       extract32(v, 18, 3)
#define     RENDER_BINNING              1
#define   CNTL_BUFFERS(v)           extract32(v, 22, 2)
#define     BUFFERS_IN_MEMORY           3
#define RB_RENDER_CNTL          0x8801
#define   RENDER_FS_DISABLE         BIT(7)
#define RB_RAS_MSAA_CNTL        0x8802
#define RB_DEST_MSAA_CNTL       0x8803
#define   MSAA_SAMPLES(v)           (1u << MIN(extract32(v, 0, 2), 2))
#define   MSAA_DISABLE              BIT(2)
#define RB_PS_OUTPUT_CNTL       0x880b
#define   OUTPUT_DUAL_COLOR         BIT(0)
#define   OUTPUT_DEPTH              BIT(1)
#define   OUTPUT_SAMPLE_MASK        BIT(2)
#define RB_PS_MRT_CNTL          0x880c
#define RB_PS_OUTPUT_MASK       0x880d
#define RB_SRGB_CNTL            0x880f
#define RB_MRT(n)               (0x8820 + (n) * 8)
#define   MRT_CONTROL               0
#define     MRT_BLEND                   (BIT(0) | BIT(1))
#define     MRT_ROP_ENABLE              BIT(2)
#define     MRT_ROP(v)                  extract32(v, 3, 4)
#define       ROP_COPY                      12
#define     MRT_COMPONENTS(v)           extract32(v, 7, 4)
#define   MRT_BLEND_CONTROL         1
#define   MRT_BUF_INFO              2
#define   MRT_PITCH                 3
#define   MRT_BASE                  5
#define   MRT_BASE_GMEM             7
#define RB_BLEND_RED            0x8860
#define RB_ALPHA_TEST_CNTL      0x8864
#define   ALPHA_TEST                BIT(8)
#define   ALPHA_FUNC(v)             extract32(v, 9, 3)
#define RB_BLEND_CNTL           0x8865
#define   BLEND_SAMPLE_MASK(v)      extract32(v, 16, 16)
#define RB_DEPTH_CNTL           0x8871
#define   DEPTH_TEST                BIT(0)
#define   DEPTH_WRITE               BIT(1)
#define   DEPTH_FUNC(v)             extract32(v, 2, 3)
#define RB_DEPTH_BUFFER_INFO    0x8872
#define   DEPTH_16                  1
#define   DEPTH_24_8                2
#define RB_DEPTH_BUFFER_PITCH   0x8873
#define RB_DEPTH_BUFFER_BASE    0x8875
#define RB_DEPTH_GMEM_BASE      0x8877
#define RB_STENCIL_CNTL         0x8880
#define   STENCIL_ENABLE            BIT(0)
#define   STENCIL_ENABLE_BF         BIT(1)
#define RB_STENCIL_BUFFER_INFO  0x8881
#define RB_STENCIL_BUFFER_PITCH 0x8882
#define RB_STENCIL_BUFFER_BASE  0x8884
#define RB_STENCIL_GMEM_BASE    0x8886
#define RB_STENCIL_REF_CNTL     0x8887
#define RB_STENCIL_MASK         0x8888
#define RB_STENCIL_WRITE_MASK   0x8889
#define RB_WINDOW_OFFSET        0x8890
#define RB_RESOLVE_TL           0x88d1
#define RB_RESOLVE_BR           0x88d2
#define RB_RESOLVE_BIN          0x88d3
#define RB_RESOLVE_WINDOW_OFFSET 0x88d4
#define RB_RESOLVE_GMEM_INFO    0x88d5
#define RB_RESOLVE_GMEM_BASE    0x88d6
#define RB_RESOLVE_INFO         0x88d7
#define RB_RESOLVE_BASE         0x88d8
#define RB_RESOLVE_PITCH        0x88da
#define RB_RESOLVE_CLEAR_COLOR  0x88df
#define RB_RESOLVE_OPERATION    0x88e3
#define   RESOLVE_TYPE(v)           extract32(v, 0, 2)
#define     RESOLVE_STORE               0
#define     RESOLVE_STORE_AND_CLEAR     1
#define     RESOLVE_CLEAR               2
#define     RESOLVE_LOAD                3
#define   RESOLVE_SAMPLE_0          BIT(2)
#define   RESOLVE_CLEAR_MASK(v)     extract32(v, 4, 4)
#define RB_A2D_DEST_INFO        0x8c17
#define RB_A2D_DEST_BASE        0x8c18
#define RB_A2D_DEST_PITCH       0x8c1a
#define RB_A2D_CLEAR_COLOR      0x8c2c
#define VPC_INTERP(n)           (0x9200 + (n))
#define VPC_PS_REPL(n)          (0x9208 + (n))
#define VPC_VS_CNTL             0x9301
#define PC_RESTART_INDEX        0x9803
#define PC_CNTL                 0x9b00
#define   PC_PRIMITIVE_RESTART      BIT(0)
#define   PC_PROVOKING_LAST         BIT(1)
#define VFD_CNTL_0              0xa000
#define VFD_CNTL_1              0xa001
#define VFD_INDEX_OFFSET        0xa00e
#define VFD_INSTANCE_OFFSET     0xa00f
#define VFD_VERTEX_BUFFER(n)    (0xa010 + (n) * 4)
#define VFD_FETCH_INSTR(n)      (0xa090 + (n) * 2)
#define   FETCH_INSTANCED           BIT(17)
#define   FETCH_FLOAT               BIT(31)
#define VFD_DEST(n)             (0xa0d0 + (n))
#define SP_VS_CNTL_0            0xa800
#define   VS_MERGED_REGS            BIT(20)
#define SP_VS_OUTPUT_CNTL       0xa802
#define SP_VS_OUTPUT(n)         (0xa803 + (n))
#define SP_VS_VPC_DEST(n)       (0xa813 + (n))
#define SP_VS_BASE              0xa81c
#define SP_VS_INSTR_SIZE        0xa824
#define SP_PS_CNTL_0            0xa980
#define   PS_MERGED_REGS            BIT(31)
#define SP_PS_BASE              0xa983
#define SP_PS_OUTPUT_CNTL       0xa98c
#define SP_PS_OUTPUT(n)         (0xa98e + (n))
#define SP_PS_INITIAL_TEX_LOAD_CNTL 0xa99e
#define SP_PS_INITIAL_TEX_LOAD(n) (0xa99f + (n))
#define SP_PS_INITIAL_TEX_INDEX(n) (0xa9a3 + (n))
#define SP_PS_INSTR_SIZE        0xab05
#define TPL1_A2D_SRC_INFO       0xb4c0
#define   A2D_SAMPLES(v)            MSAA_SAMPLES((v) >> 14)
#define   A2D_SRC_FILTER            BIT(16)
#define   A2D_SRC_AVERAGE           BIT(18)
#define TPL1_A2D_SRC_SIZE       0xb4c1
#define TPL1_A2D_SRC_BASE       0xb4c2
#define TPL1_A2D_SRC_PITCH      0xb4c4
#define SP_WINDOW_OFFSET        0xb4d1
#define SP_REG_PROG_ID_0        0xb983
#define SP_REG_PROG_ID_1        0xb984
#define SP_REG_PROG_ID_2        0xb985
#define SP_PS_OUTPUT_HALF       BIT(8)

/* Shader sizes count parts of this many instructions */
#define INSTR_UNIT              16

#define CP_DRAW_INDX_OFFSET     0x38
#define CP_DRAW_INDIRECT        0x28
#define CP_DRAW_INDX_INDIRECT   0x29

/* CP_LOAD_STATE6 */
#define LOAD_OFFSET(v)          extract32(v, 0, 14)
#define LOAD_TYPE(v)            extract32(v, 14, 2)
#define LOAD_SOURCE(v)          extract32(v, 16, 2)
#define LOAD_BLOCK(v)           extract32(v, 18, 4)
#define LOAD_UNITS(v)           extract32(v, 22, 10)
#define   BLOCK_SHADERS             8
#define   BLOCK_IMAGES              14

enum {
    STATE_SHADER, STATE_CONSTANTS, STATE_UBO, STATE_UAV,
};

enum {
    SOURCE_DIRECT, SOURCE_BINDLESS, SOURCE_INDIRECT, SOURCE_UBO,
};

enum {
    PRIM_POINTS_SIZED = 1, PRIM_LINES, PRIM_LINE_STRIP, PRIM_TRIANGLES,
    PRIM_FAN, PRIM_STRIP, PRIM_LINE_LOOP, PRIM_RECTS, PRIM_POINTS,
};

#define INDEX_IN_MEMORY         0

#define SUBPIXEL_BITS           8
#define SUBPIXELS               (1 << SUBPIXEL_BITS)
/* Triangles that reach further than this are cut before drawing */
#define GUARD_BAND              16384.0f

typedef struct Vertex {
    float pos[4];               /* Clip space */
    float x, y, z, iw;          /* On the screen */
    float psize;
    float var[A6XX_NUM_VARYINGS];
} Vertex;

typedef struct Target {
    A6xxSurface s;
    uint32_t control;
    uint32_t blend;
    uint8_t regid;
    bool half;
} Target;

typedef struct Raster {
    MsmA6xxGfx *g;
    A6xxExec *x;
    const A6xxShader *fs;
    unsigned num_var;
    /* Pixels to draw, the last ones excluded */
    int x0, y0, x1, y1;
    int offset_x, offset_y;
    unsigned num_targets;
    Target target[8];
    bool dual_color;
    A6xxSurface depth;
    A6xxSurface stencil;
    uint32_t depth_control;
    uint32_t stencil_control;
    uint32_t mode;
    bool early_depth;
    float blend_color[4];

    unsigned samples;           /* For each pixel, and the one being drawn */
    unsigned sample;
    int shift_x, shift_y;       /* From the center, in parts of a pixel */

    /* The triangle being drawn: values at a vertex and their slopes */
    float origin_x, origin_y;
    float b1_dx, b1_dy, b2_dx, b2_dy;
    float iw0, iw1, iw2;
    float z, z1, z2;
    float z_offset;
    bool back;

    unsigned n;
    int px[A6XX_LANES];
    int py[A6XX_LANES];
    bool cover[A6XX_LANES];
    float zs[A6XX_LANES];

    GArray *metal_tris;
    GArray *metal_vars;
} Raster;

static uint32_t a6xx_ctx(const MsmA6xxGfx *g, uint32_t reg)
{
    return g->regs[reg];
}

static float ctx_float(const MsmA6xxGfx *g, uint32_t reg)
{
    float f;

    memcpy(&f, &g->regs[reg], sizeof(f));
    return f;
}

/* State */

void a6xx_load_state(MsmA6xxGfx *g, const uint32_t *p, uint32_t n)
{
    unsigned block = LOAD_BLOCK(p[0]);
    unsigned type = LOAD_TYPE(p[0]);
    unsigned stage = block % BLOCK_SHADERS;
    uint32_t offset = LOAD_OFFSET(p[0]);
    uint32_t units = LOAD_UNITS(p[0]);
    uint64_t addr = a6xx_addr(p[1] & ~3, p[2]);
    uint32_t *to = NULL, unit = 0, size = 0;

    if (stage < A6XX_STAGES && block >= BLOCK_SHADERS) {
        switch (type) {
        case STATE_SHADER:
            return;             /* Instructions are read where they are */
        case STATE_CONSTANTS:
            to = g->consts[stage];
            unit = 4;
            size = A6XX_NUM_CONSTS;
            break;
        case STATE_UBO:
            to = g->ubo[stage][0];
            unit = 2;
            size = A6XX_NUM_UBOS * unit;
            break;
        }
    } else if (stage < A6XX_STAGES) {
        switch (type) {
        case STATE_SHADER:
            to = g->samp[stage][0];
            unit = A6XX_SAMP_WORDS;
            size = A6XX_NUM_SAMPLERS * unit;
            break;
        case STATE_CONSTANTS:
            to = g->tex[stage][0];
            unit = A6XX_TEX_WORDS;
            size = A6XX_NUM_TEXTURES * unit;
            break;
        }
    }
    if (!to || (LOAD_SOURCE(p[0]) != SOURCE_DIRECT &&
                LOAD_SOURCE(p[0]) != SOURCE_INDIRECT)) {
        if (block < BLOCK_IMAGES) {
            qemu_log_mask(LOG_UNIMP, "%s: load of state 0x%08x\n",
                          TYPE_MSM_A6XX, p[0]);
        }
        return;
    }
    offset *= unit;
    units *= unit;
    if (offset >= size) {
        return;
    }
    units = MIN(units, size - offset);
    if (LOAD_SOURCE(p[0]) == SOURCE_DIRECT) {
        memcpy(to + offset, p + 3, MIN(units, n - 3) * 4);
        return;
    }
    for (uint32_t i = 0; i < units; i++) {
        to[offset + i] = a6xx_read32(g, addr + i * 4);
    }
}

/* Pixels */

/*
 * The bytes of a pixel, or NULL if they do not exist. No format to draw to
 * has pixels that cross the end of a page.
 */
static uint8_t *pixel(Raster *r, const A6xxSurface *s, int x, int y)
{
    uint64_t addr;

    if (s->gmem) {
        addr = s->base + (uint64_t)(y - r->offset_y) * s->pitch +
               (x - r->offset_x) * s->cpp * MAX(s->samples, 1) +
               (s->samples > 1 ? r->sample * s->cpp : 0);
        return addr <= A6XX_GMEM_SIZE - s->cpp ? s->gmem + addr : NULL;
    }
    addr = s->base + a6xx_offset(s, x, y);
    if (addr % A6XX_PAGE_SIZE + s->cpp > A6XX_PAGE_SIZE) {
        return NULL;
    }
    return a6xx_host(r->g, addr, true);
}

static uint32_t to_unorm(float v, uint32_t max)
{
    return v > 0 ? MIN(v, 1.0f) * max + 0.5f : 0;
}

static float blend_factor(const Raster *r, unsigned factor, const float *src,
                          const float *src1, const float *dst, int c)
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
    case 20:
        v = src1[c];
        break;
    case 22:
        v = src1[3];
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "%s: blend factor %d\n", TYPE_MSM_A6XX,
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
                  const float *src1, const float *dst)
{
    uint32_t v = t->blend;
    float out[4];

    /* What nearly everything uses: colours already multiplied by alpha */
    if ((t->control & MRT_BLEND) == MRT_BLEND && v == 0x07010701) {
        float rest = 1 - src[3];

        for (int c = 0; c < 4; c++) {
            src[c] += dst[c] * rest;
        }
        return;
    }
    for (int c = 0; c < 4; c++) {
        unsigned at = c == 3 ? 16 : 0;

        if (!(t->control & (c == 3 ? BIT(1) : BIT(0)))) {
            out[c] = src[c];
            continue;
        }
        out[c] = blend_op(extract32(v, at + 5, 3), src[c],
                          blend_factor(r, extract32(v, at, 5), src, src1,
                                       dst, c),
                          dst[c],
                          blend_factor(r, extract32(v, at + 8, 5), src, src1,
                                       dst, c));
    }
    memcpy(src, out, sizeof(out));
}

static void write_colors(Raster *r, const Target *t)
{
    A6xxExec *x = r->x;
    const A6xxFormat *f = &a6xx_formats[t->s.fmt];
    unsigned mask = MRT_COMPONENTS(t->control);
    unsigned all = t->s.fmt == A6XX_FMT_A8 ? 8 :
                   t->s.fmt == A6XX_FMT_RGBX8 ? 7 : (1u << f->comps) - 1;
    bool integer = f->kind == A6XX_UINT || f->kind == A6XX_SINT;
    bool blends = t->control & MRT_BLEND && !integer;
    bool clamp = f->kind == A6XX_UNORM;
    bool rgba8 = t->s.fmt == A6XX_FMT_RGBA8 && !t->s.srgb;
    const uint8_t *order = a6xx_swap_order[t->s.swap];
    A6xxVec buf[4] QEMU_UNINITIALIZED, buf1[4] QEMU_UNINITIALIZED;
    const A6xxVec *in[4], *in1[4];
    const Target *second = r->dual_color ? &r->target[1] : t;

    if (!mask || !f->cpp) {
        return;
    }
    for (int c = 0; c < 4; c++) {
        in[c] = a6xx_reg_get(x, t->regid + c, t->half, !integer, &buf[c]);
        in1[c] = second == t ? in[c] :
                 a6xx_reg_get(x, second->regid + c, second->half, true,
                              &buf1[c]);
    }
    for (unsigned i = 0; i < r->n; i++) {
        float src[4], src1[4], dst[4];
        uint8_t *p;

        if (!r->cover[i]) {
            continue;
        }
        p = pixel(r, &t->s, r->px[i], r->py[i]);
        if (!p) {
            continue;
        }
        for (int c = 0; c < 4; c++) {
            memcpy(&src[c], &in[c]->f[i], 4);
            src1[c] = in1[c]->f[i];
            if (clamp) {
                src[c] = src[c] > 0 ? MIN(src[c], 1.0f) : 0;
                src1[c] = src1[c] > 0 ? MIN(src1[c], 1.0f) : 0;
            }
        }
        if (blends || (mask & all) != all) {
            if (rgba8) {
                for (int c = 0; c < 4; c++) {
                    dst[order[c]] = p[c] * (1 / 255.0f);
                }
            } else {
                a6xx_unpack(&t->s, p, integer, dst);
            }
            if (blends) {
                blend(r, t, src, src1, dst);
            }
            for (int c = 0; c < 4; c++) {
                if (!(mask & BIT(c))) {
                    memcpy(&src[c], &dst[c], 4);
                }
            }
        }
        if (rgba8) {
            for (int c = 0; c < 4; c++) {
                float v = src[order[c]];

                p[c] = v > 0 ? MIN(v, 1.0f) * 255.0f + 0.5f : 0;
            }
        } else {
            a6xx_pack(&t->s, p, src);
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

/* 24 bits of depth are below the 8 of the stencil in the same word */
static bool test_pixel(Raster *r, unsigned i)
{
    uint32_t control = r->depth_control;
    uint32_t ops = r->stencil_control;
    bool stencil = ops & STENCIL_ENABLE;
    bool passes = true, depth_ok = true;
    uint8_t *sp = NULL, *zp = NULL, old = 0, new, ref = 0, mask = 0;

    if (stencil) {
        unsigned at = 0;

        if (r->back && ops & STENCIL_ENABLE_BF) {
            at = 8;
            ops >>= 12;
        }
        sp = pixel(r, &r->stencil, r->px[i], r->py[i]);
        if (!sp) {
            return false;
        }
        sp += r->stencil.cpp - 1;
        old = *sp;
        ref = extract32(a6xx_ctx(r->g, RB_STENCIL_REF_CNTL), at, 8);
        mask = extract32(a6xx_ctx(r->g, RB_STENCIL_MASK), at, 8);
        passes = compare(extract32(ops, 8, 3), ref & mask, old & mask);
        mask = extract32(a6xx_ctx(r->g, RB_STENCIL_WRITE_MASK), at, 8);
    }
    if (passes && control & DEPTH_TEST) {
        float z = r->zs[i], was;
        uint32_t fixed = 0, v = 0;

        zp = pixel(r, &r->depth, r->px[i], r->py[i]);
        if (!zp) {
            return false;
        }
        switch (r->depth.fmt) {
        case A6XX_FMT_R16:
            fixed = to_unorm(z, 0xffff);
            depth_ok = compare(DEPTH_FUNC(control), fixed, lduw_le_p(zp));
            break;
        case A6XX_FMT_Z24S8:
            /* A float cannot hold 24 bits and a half */
            fixed = z > 0 ? MIN((double)z, 1.0) * 0xffffff + 0.5 : 0;
            v = ldl_le_p(zp);
            depth_ok = compare(DEPTH_FUNC(control), fixed, v & 0xffffff);
            break;
        default:
            memcpy(&was, zp, 4);
            depth_ok = compare(DEPTH_FUNC(control), z, was);
            break;
        }
        if (depth_ok && control & DEPTH_WRITE) {
            switch (r->depth.fmt) {
            case A6XX_FMT_R16:
                stw_le_p(zp, fixed);
                break;
            case A6XX_FMT_Z24S8:
                stl_le_p(zp, fixed | (v & 0xff000000));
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

static void set_input(A6xxExec *x, unsigned regid, bool half, bool is_float,
                      const A6xxVec *v)
{
    if (regid < A6XX_REG_NONE) {
        a6xx_reg_set(x, regid, half, is_float, v);
    }
}

/* Textures that are read before the shader starts */
static void prefetch(Raster *r, const A6xxVec *bi, const A6xxVec *bj)
{
    MsmA6xxGfx *g = r->g;
    A6xxExec *x = r->x;
    unsigned count = MIN(extract32(a6xx_ctx(g, SP_PS_INITIAL_TEX_LOAD_CNTL), 0,
                                   3), 4);

    for (unsigned i = 0; i < count; i++) {
        uint32_t cmd = a6xx_ctx(g, SP_PS_INITIAL_TEX_LOAD(i));
        uint32_t index = a6xx_ctx(g, SP_PS_INITIAL_TEX_INDEX(i));
        unsigned kind = extract32(cmd, 29, 3), loc = extract32(cmd, 0, 7);
        A6xxInstr in = {
            .cat = 5,
            .opc = kind >= 2 && kind <= 5 ? A6XX_GATHER4R + kind - 2 : A6XX_SAM,
            .type = cmd & BIT(26) ? A6XX_F16 : A6XX_F32,
            .samp = extract32(cmd, 7, 4),
            .tex = extract32(cmd, 11, 5),
        };
        A6xxVec c[2] QEMU_UNINITIALIZED;

        if (cmd & BIT(28)) {
            /* The base is where the numbers otherwise are */
            in.flags = A6XX_TEX_INDIRECT;
            in.desc_mode = 6;
            in.desc_base = in.tex;
            in.samp = (index & 0xf) | extract32(index, 16, 4) << 4;
            if ((index & 0xffff) > 15 || index >> 16 > 15) {
                qemu_log_mask(LOG_UNIMP, "%s: early texture 0x%08x\n",
                              TYPE_MSM_A6XX, index);
            }
        }
        for (int n = 0; n < 2; n++) {
            unsigned v = (loc + n) % A6XX_NUM_VARYINGS;

            for (unsigned l = 0; l < x->n; l++) {
                c[n].f[l] = x->var[0][v] + bi->f[l] * x->var[1][v] +
                            bj->f[l] * x->var[2][v];
            }
        }
        a6xx_texture_fetch(x, &in, &c[0], &c[1]);
        for (int n = 0; n < 4; n++) {
            if (extract32(cmd, 22, 4) & BIT(n)) {
                a6xx_reg_set(x, extract32(cmd, 16, 6) + n, cmd & BIT(26), true,
                             &x->tmp[n]);
            }
        }
    }
}

static void fragment_inputs(Raster *r, const A6xxVec *b1, const A6xxVec *b2,
                            const A6xxVec *w)
{
    MsmA6xxGfx *g = r->g;
    A6xxExec *x = r->x;
    uint32_t id0 = a6xx_ctx(g, SP_REG_PROG_ID_0);
    uint32_t id1 = a6xx_ctx(g, SP_REG_PROG_ID_1);
    uint32_t id2 = a6xx_ctx(g, SP_REG_PROG_ID_2);
    /* In perspective or not; at the center, also for each sample */
    const uint8_t persp[] = {
        extract32(id1, 0, 8), extract32(id1, 16, 8), extract32(id2, 0, 8),
    };
    const uint8_t linear[] = {
        extract32(id1, 8, 8), extract32(id1, 24, 8), extract32(id2, 8, 8),
    };
    A6xxVec v[2] QEMU_UNINITIALIZED;

    x->masked = false;
    x->merged = r->fs->merged;
    for (unsigned i = 0; i < x->n; i++) {
        v[0].f[i] = b1->f[i] * r->iw1 * w->f[i];
        v[1].f[i] = b2->f[i] * r->iw2 * w->f[i];
    }
    for (int i = 0; i < 3; i++) {
        if (persp[i] < A6XX_REG_NONE) {
            set_input(x, persp[i], false, true, &v[0]);
            set_input(x, persp[i] + 1, false, true, &v[1]);
        }
        if (linear[i] < A6XX_REG_NONE) {
            set_input(x, linear[i], false, true, b1);
            set_input(x, linear[i] + 1, false, true, b2);
        }
    }
    prefetch(r, &v[0], &v[1]);
    if (extract32(id2, 16, 8) < A6XX_REG_NONE) {
        /* The place on the screen is an integer, in sixteenths of a pixel */
        for (unsigned i = 0; i < x->n; i++) {
            v[0].i[i] = r->px[i] * 16 + 8;
            v[1].i[i] = r->py[i] * 16 + 8;
        }
        set_input(x, extract32(id2, 16, 8), false, false, &v[0]);
        set_input(x, extract32(id2, 16, 8) + 1, false, false, &v[1]);
    }
    for (unsigned i = 0; i < x->n; i++) {
        v[0].f[i] = r->zs[i];
        v[1].f[i] = 1 / w->f[i];
    }
    if (extract32(id2, 24, 8) < A6XX_REG_NONE) {
        set_input(x, extract32(id2, 24, 8), false, true, &v[0]);
        set_input(x, extract32(id2, 24, 8) + 1, false, true, &v[1]);
    }
    set_input(x, extract32(id0, 24, 8), false, true, &v[1]);
    for (unsigned i = 0; i < x->n; i++) {
        v[0].i[i] = r->back ? -1 : 0;
        v[1].u[i] = r->sample;
    }
    set_input(x, extract32(id0, 0, 8), true, false, &v[0]);
    set_input(x, extract32(id0, 8, 8), true, false, &v[1]);
    for (unsigned i = 0; i < x->n; i++) {
        v[0].u[i] = r->cover[i] << r->sample;
    }
    set_input(x, extract32(id0, 16, 8), false, false, &v[0]);
}

static void flush(Raster *r)
{
    MsmA6xxGfx *g = r->g;
    A6xxExec *x = r->x;
    uint32_t alpha = a6xx_ctx(g, RB_ALPHA_TEST_CNTL);
    A6xxVec b1 QEMU_UNINITIALIZED, b2 QEMU_UNINITIALIZED;
    A6xxVec w QEMU_UNINITIALIZED;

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
    if (a6xx_ctx(g, RB_RENDER_CNTL) & RENDER_FS_DISABLE) {
        if (!r->early_depth) {
            test_depth(r);
        }
        r->n = 0;
        return;
    }
    fragment_inputs(r, &b1, &b2, &w);
    if (r->fs->kills) {
        memset(x->killed.u, 0, x->n * 4);
    }
    a6xx_shader_run(x, r->fs);
    x->masked = false;
    if (r->fs->kills) {
        for (unsigned i = 0; i < r->n; i++) {
            r->cover[i] &= !x->killed.u[i];
        }
    }
    if (r->samples > 1 &&
        a6xx_ctx(g, RB_PS_OUTPUT_CNTL) & OUTPUT_SAMPLE_MASK) {
        unsigned num = extract32(a6xx_ctx(g, SP_PS_OUTPUT_CNTL), 16, 8);

        for (unsigned i = 0; i < r->n; i++) {
            r->cover[i] &= x->reg[num].u[i] >> r->sample;
        }
    }
    if (alpha & ALPHA_TEST) {
        const Target *t = &r->target[0];
        const A6xxVec *a = a6xx_reg_get(x, t->regid + 3, t->half, true, &b1);

        for (unsigned i = 0; i < r->n; i++) {
            r->cover[i] &= compare(ALPHA_FUNC(alpha), to_unorm(a->f[i], 255),
                                   extract32(alpha, 0, 8));
        }
    }
    if (!r->early_depth) {
        if (a6xx_ctx(g, RB_PS_OUTPUT_CNTL) & OUTPUT_DEPTH) {
            unsigned num = extract32(a6xx_ctx(g, SP_PS_OUTPUT_CNTL), 8, 8);

            memcpy(r->zs, x->reg[num].f, r->n * 4);
        }
        test_depth(r);
    }
    for (unsigned t = 0; t < (r->dual_color ? 1 : r->num_targets); t++) {
        write_colors(r, &r->target[t]);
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
    MsmA6xxGfx *g = r->g;
    A6xxExec *x = r->x;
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
            fx[i] = llrintf(v[i]->x * SUBPIXELS) - r->shift_x;
            fy[i] = llrintf(v[i]->y * SUBPIXELS) - r->shift_y;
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

        r->z_offset = slope * ctx_float(g, GRAS_SU_POLY_OFFSET_SCALE) +
                      ctx_float(g, GRAS_SU_POLY_OFFSET) / (1 << 24);
    }
    for (unsigned i = 0; i < r->num_var; i++) {
        switch (extract32(a6xx_ctx(g, VPC_INTERP(i / 16)), i % 16 * 2, 2)) {
        case 0:
            x->var[0][i] = v0->var[i];
            x->var[1][i] = v1->var[i] - v0->var[i];
            x->var[2][i] = v2->var[i] - v0->var[i];
            continue;
        case 1:
            memcpy(&x->var[0][i], &flat->var[i], 4);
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

    if (r->metal_tris) {
        A6xxMetalTri tr = {
            .x = { v0->x, v1->x, v2->x },
            .y = { v0->y, v1->y, v2->y },
            .z = { v0->z, v1->z, v2->z },
            .iw = { v0->iw, v1->iw, v2->iw },
            .z_offset = r->z_offset,
            .back = r->back ? 1u : 0u,
            .var_off = r->metal_vars->len,
        };
        g_array_append_val(r->metal_tris, tr);
        if (r->num_var > 0) {
            g_array_append_vals(r->metal_vars, x->var[0], r->num_var);
            g_array_append_vals(r->metal_vars, x->var[1], r->num_var);
            g_array_append_vals(r->metal_vars, x->var[2], r->num_var);
        }
        return;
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
            if (r->n == A6XX_LANES) {
                flush(r);
            }
        }
    }
    flush(r);
}

static void to_screen(const MsmA6xxGfx *g, Vertex *v)
{
    uint32_t clip = a6xx_ctx(g, GRAS_CL_CNTL);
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
    /* From here on pixels have their centers at whole numbers */
    v->x -= 0.5f;
    v->y -= 0.5f;
}

/* Below this a vertex is as good as behind the viewer */
#define W_MIN                   0.000001f

/* Distance to one of the planes that bound what can be drawn */
static float plane_distance(const MsmA6xxGfx *g, const Vertex *v, int plane)
{
    float pos_w = v->pos[3];

    switch (plane) {
    case 0:
        return pos_w - W_MIN;
    case 1:
        return a6xx_ctx(g, GRAS_CL_CNTL) & CLIP_ZERO_TO_ONE ?
               v->pos[2] : v->pos[2] + pos_w;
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
    MsmA6xxGfx *g = r->g;
    uint32_t clip = a6xx_ctx(g, GRAS_CL_CNTL);
    const Vertex *v[] = { v0, v1, v2 };
    g_autofree Vertex *poly = NULL;
    Vertex *in, *out, *spare;
    unsigned planes = 0x79, n = 3;

    if (clip & (CLIP_DISABLE | PERSP_DIVISION_DISABLE | VP_XFORM_DISABLE)) {
        draw_triangle(r, v0, v1, v2, flat, true);
        return;
    }
    planes |= clip & CLIP_ZNEAR_DISABLE ? 0 : BIT(1);
    planes |= clip & CLIP_ZFAR_DISABLE ? 0 : BIT(2);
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
        unsigned repl = extract32(a6xx_ctx(r->g, VPC_PS_REPL(i / 16)),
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
                  (int32_t)a6xx_ctx(r->g, GRAS_SU_POINT_SIZE) / 16.0f) / 2;
    Vertex a = *v, b = *v;

    a.x -= half;
    a.y -= half;
    b.x += half;
    b.y += half;
    draw_rect(r, &a, &b, true);
}

/* Vertices */

static void fetch_vertices(MsmA6xxGfx *g, bool merged, const uint32_t *index,
                           unsigned n, uint32_t instance)
{
    A6xxExec *x = &g->exec;
    uint32_t regids = a6xx_ctx(g, VFD_CNTL_1);
    unsigned count = MIN(extract32(a6xx_ctx(g, VFD_CNTL_0), 8, 6), 32);
    uint32_t start = a6xx_ctx(g, VFD_INSTANCE_OFFSET);
    A6xxVec v[4] QEMU_UNINITIALIZED;

    x->n = ROUND_UP(n, 4);
    x->masked = false;
    x->merged = merged;
    memset(v, 0, sizeof(v));
    for (unsigned d = 0; d < count; d++) {
        uint32_t instr = a6xx_ctx(g, VFD_FETCH_INSTR(d));
        uint32_t step = a6xx_ctx(g, VFD_FETCH_INSTR(d) + 1);
        uint32_t dest = a6xx_ctx(g, VFD_DEST(d));
        uint32_t buffer = VFD_VERTEX_BUFFER(extract32(instr, 0, 5));
        uint64_t addr = a6xx_reg64(g->regs, buffer);
        uint32_t size = a6xx_ctx(g, buffer + 2);
        uint32_t stride = a6xx_ctx(g, buffer + 3);
        A6xxSurface s = {
            .fmt = extract32(instr, 20, 8), .swap = extract32(instr, 28, 2),
        };
        unsigned bytes = a6xx_formats[s.fmt].cpp;

        if (!bytes) {
            qemu_log_mask(LOG_UNIMP, "%s: vertex format 0x%02x\n",
                          TYPE_MSM_A6XX, s.fmt);
        }
        for (unsigned i = 0; i < n; i++) {
            uint64_t at = (uint64_t)stride *
                          (instr & FETCH_INSTANCED ?
                           (step ? instance / step : 0) + start : index[i]) +
                          extract32(instr, 5, 12);
            uint8_t buf[16] = { };
            float c[4];

            if (at + bytes <= size) {
                a6xx_read_bytes(g, addr + at, buf, bytes);
            }
            a6xx_unpack(&s, buf, !(instr & FETCH_FLOAT), c);
            for (int j = 0; j < 4; j++) {
                memcpy(&v[j].u[i], &c[j], 4);
            }
        }
        for (int j = 0; j < 4; j++) {
            if (dest & BIT(j)) {
                a6xx_reg_set(x, extract32(dest, 4, 8) + j, false, true, &v[j]);
            }
        }
    }
    for (unsigned i = 0; i < n; i++) {
        v[0].u[i] = index[i];
        v[1].u[i] = instance + start;
    }
    set_input(x, extract32(regids, 0, 8), false, false, &v[0]);
    set_input(x, extract32(regids, 8, 8), false, false, &v[1]);
}

static void run_vertices(MsmA6xxGfx *g, const A6xxShader *vs, Vertex *out,
                         const uint32_t *index, unsigned n, uint32_t instance)
{
    A6xxExec *x = &g->exec;
    uint32_t cntl = a6xx_ctx(g, VPC_VS_CNTL);
    unsigned pos = extract32(cntl, 8, 8), psize = extract32(cntl, 16, 8);
    unsigned outputs = MIN(extract32(a6xx_ctx(g, SP_VS_OUTPUT_CNTL), 0, 6), 32);

    fetch_vertices(g, vs->merged, index, n, instance);
    a6xx_shader_run(x, vs);
    for (unsigned i = 0; i < n; i++) {
        out[i].pos[0] = out[i].pos[1] = out[i].pos[2] = 0;
        out[i].pos[3] = out[i].psize = 1;
    }
    for (unsigned o = 0; o < outputs; o++) {
        uint32_t v = a6xx_ctx(g, SP_VS_OUTPUT(o / 2)) >> (o & 1 ? 16 : 0);
        unsigned loc = extract32(a6xx_ctx(g, SP_VS_VPC_DEST(o / 4)), o % 4 * 8,
                                 8);

        for (unsigned c = 0; c < 4; c++) {
            const A6xxVec *from = &x->reg[(extract32(v, 0, 8) + c) & 0xff];

            if (!(v & BIT(8 + c))) {
                continue;
            }
            for (unsigned i = 0; i < n; i++) {
                if (loc + c >= pos && loc + c < pos + 4) {
                    out[i].pos[loc + c - pos] = from->f[i];
                } else if (loc + c == psize && psize != 0xff) {
                    out[i].psize = from->f[i];
                }
                if (loc + c < A6XX_NUM_VARYINGS) {
                    memcpy(&out[i].var[loc + c], &from->f[i], 4);
                }
            }
        }
    }
    for (unsigned i = 0; i < n; i++) {
        to_screen(g, &out[i]);
    }
}

/* Between GMEM and memory */

static void clear_pixel(uint8_t *p, const A6xxSurface *s, unsigned mask,
                        const uint8_t *color)
{
    const A6xxFormat *f = &a6xx_formats[s->fmt];

    if (mask == 0xf || (f->comps < 4 && s->fmt != A6XX_FMT_Z24S8)) {
        memcpy(p, color, s->cpp);
    } else if (s->fmt == A6XX_FMT_Z24S8 || s->fmt == A6XX_FMT_Z24S8_RGBA8) {
        memcpy(p, color, mask & 1 ? 3 : 0);
        p[3] = mask & 2 ? color[3] : p[3];
    } else if (f->bits[0] % 8 == 0) {
        unsigned bytes = f->bits[0] / 8;

        for (unsigned c = 0; c < f->comps; c++) {
            memcpy(p + c * bytes, color + c * bytes, mask & BIT(c) ? bytes : 0);
        }
    } else {
        memcpy(p, color, s->cpp);
    }
}

/* The mean of a pixel's samples in GMEM, which are side by side */
static void average(const A6xxSurface *s, const uint8_t *p, float *c)
{
    memset(c, 0, 4 * sizeof(*c));
    for (unsigned i = 0; i < s->samples; i++) {
        float part[4];

        a6xx_unpack(s, p + i * s->cpp, false, part);
        for (int n = 0; n < 4; n++) {
            c[n] += part[n] / s->samples;
        }
    }
}

static bool can_average(const A6xxSurface *s)
{
    unsigned kind = a6xx_formats[s->fmt].kind;

    return s->samples > 1 && kind != A6XX_UINT && kind != A6XX_SINT &&
           s->fmt != A6XX_FMT_Z24S8 && s->fmt != A6XX_FMT_Z24S8_RGBA8;
}

void a6xx_resolve(MsmA6xxGfx *g)
{
    if (a6xx_metal_resolve(g)) {
        return;
    }
    a6xx_metal_sync_all(g);
    a6xx_metal_mark_cpu_gmem(g, false, false);
    uint32_t op = a6xx_ctx(g, RB_RESOLVE_OPERATION);
    uint32_t info = a6xx_ctx(g, RB_RESOLVE_INFO);
    uint32_t tl = a6xx_ctx(g, RB_RESOLVE_TL), br = a6xx_ctx(g, RB_RESOLVE_BR);
    uint32_t offset = a6xx_ctx(g, RB_RESOLVE_WINDOW_OFFSET);
    uint32_t bin = a6xx_ctx(g, RB_RESOLVE_BIN);
    unsigned type = RESOLVE_TYPE(op);
    g_autofree Raster *r = g_new0(Raster, 1);
    uint8_t color[16];
    A6xxSurface mem = {
        .base = a6xx_reg64(g->regs, RB_RESOLVE_BASE),
        .pitch = a6xx_ctx(g, RB_RESOLVE_PITCH) << 6,
        .fmt = extract32(info, 7, 8),
        .swap = extract32(info, 5, 2),
        .tiled = extract32(info, 0, 2),
    };
    A6xxSurface gmem;
    bool mean;

    r->g = g;
    r->offset_x = extract32(offset, 0, 14);
    r->offset_y = extract32(offset, 16, 14);
    r->x0 = MAX((int)extract32(tl, 0, 14), r->offset_x);
    r->y0 = MAX((int)extract32(tl, 16, 14), r->offset_y);
    r->x1 = MIN((int)extract32(br, 0, 14) + 1,
                r->offset_x + (int)BIN_WIDTH(bin));
    r->y1 = MIN((int)extract32(br, 16, 14) + 1,
                r->offset_y + (int)BIN_HEIGHT(bin));
    a6xx_surface_init(&mem);
    gmem = (A6xxSurface) {
        .gmem = g->gmem,
        .base = a6xx_ctx(g, RB_RESOLVE_GMEM_BASE),
        .samples = MSAA_SAMPLES(a6xx_ctx(g, RB_RESOLVE_GMEM_INFO) >> 3),
        .cpp = mem.cpp,
        .fmt = mem.fmt,
    };
    gmem.pitch = BIN_WIDTH(bin) * mem.cpp * gmem.samples;
    mean = can_average(&gmem) && !(op & RESOLVE_SAMPLE_0);
    if (!mem.cpp) {
        qemu_log_mask(LOG_UNIMP, "%s: copy of format 0x%02x\n", TYPE_MSM_A6XX,
                      mem.fmt);
        return;
    }
    for (int i = 0; i < 4; i++) {
        stl_le_p(color + i * 4, a6xx_ctx(g, RB_RESOLVE_CLEAR_COLOR + i));
    }
    for (int y = r->y0; y < r->y1; y++) {
        for (int x = r->x0; x < r->x1; x++) {
            uint8_t *inside = pixel(r, &gmem, x, y);
            uint8_t *from, *to;

            if (!inside) {
                break;
            }
            if (type != RESOLVE_CLEAR) {
                uint8_t *outside = pixel(r, &mem, x, y);

                if (!outside) {
                    continue;
                }
                from = type == RESOLVE_LOAD ? outside : inside;
                to = type == RESOLVE_LOAD ? inside : outside;
                if (type != RESOLVE_LOAD && mean) {
                    float c[4];

                    average(&gmem, from, c);
                    a6xx_pack(&mem, to, c);
                } else if (!mem.swap) {
                    memcpy(to, from, mem.cpp);
                } else {
                    float c[4];

                    a6xx_unpack(type == RESOLVE_LOAD ? &mem : &gmem, from, true,
                                c);
                    a6xx_pack(type == RESOLVE_LOAD ? &gmem : &mem, to, c);
                }
            }
            if (type == RESOLVE_CLEAR || type == RESOLVE_STORE_AND_CLEAR) {
                clear_pixel(inside, &gmem, RESOLVE_CLEAR_MASK(op), color);
            }
            if (type != RESOLVE_STORE) {
                for (unsigned i = 1; i < gmem.samples; i++) {
                    clear_pixel(inside + i * gmem.cpp, &gmem,
                                type == RESOLVE_LOAD ? 0xf :
                                RESOLVE_CLEAR_MASK(op),
                                type == RESOLVE_LOAD ? inside : color);
                }
            }
        }
    }
}

/* A texel for the copier: the mean of its samples, or the first one */
static void blit_texel(MsmA6xxGfx *g, const A6xxSurface *s, int x, int y,
                       bool mean, bool raw, float *c)
{
    uint64_t addr = s->base + a6xx_offset(s, x * s->samples, y);
    uint8_t buf[4 * 16];

    a6xx_read_bytes(g, addr, buf, s->cpp * (mean ? s->samples : 1));
    if (mean) {
        average(s, buf, c);
    } else {
        a6xx_unpack(s, buf, raw, c);
    }
}

/* Copies a rectangle in memory, or fills one */
void a6xx_blit(MsmA6xxGfx *g)
{
    if (a6xx_metal_blit(g)) {
        return;
    }
    a6xx_metal_sync_all(g);
    a6xx_metal_mark_cpu_gmem(g, false, true);
    uint32_t cntl = a6xx_ctx(g, GRAS_A2D_BLT_CNTL);
    uint32_t to_info = a6xx_ctx(g, RB_A2D_DEST_INFO);
    uint32_t from_info = a6xx_ctx(g, TPL1_A2D_SRC_INFO);
    uint32_t size = a6xx_ctx(g, TPL1_A2D_SRC_SIZE);
    uint32_t tl = a6xx_ctx(g, GRAS_A2D_DEST_TL);
    uint32_t br = a6xx_ctx(g, GRAS_A2D_DEST_BR);
    int dx0 = extract32(tl, 0, 14), dy0 = extract32(tl, 16, 14);
    int dx1 = extract32(br, 0, 14) + 1, dy1 = extract32(br, 16, 14) + 1;
    int x0 = dx0, y0 = dy0, x1 = dx1, y1 = dy1;
    /* In parts of a pixel, the last one included */
    float sx0 = (int32_t)a6xx_ctx(g, GRAS_A2D_SRC_XMIN) / 256.0f;
    float sx1 = (int32_t)a6xx_ctx(g, GRAS_A2D_SRC_XMAX) / 256.0f + 1;
    float sy0 = (int32_t)a6xx_ctx(g, GRAS_A2D_SRC_YMIN) / 256.0f;
    float sy1 = (int32_t)a6xx_ctx(g, GRAS_A2D_SRC_YMAX) / 256.0f + 1;
    unsigned rotate = A2D_ROTATE(cntl), mask = A2D_MASK(cntl);
    bool solid = cntl & A2D_SOLID_COLOR, turned = rotate == 1 || rotate == 3;
    bool integer = A2D_IFMT(cntl) >= IFMT_INTEGER;
    bool linear = from_info & A2D_SRC_FILTER && !integer;
    int w = MAX(extract32(size, 0, 15), 1), h = MAX(extract32(size, 15, 15), 1);
    g_autofree Raster *r = g_new0(Raster, 1);
    float fill[4], scale_x, scale_y;
    A6xxSurface to = {
        .base = a6xx_reg64(g->regs, RB_A2D_DEST_BASE),
        .pitch = (a6xx_ctx(g, RB_A2D_DEST_PITCH) & 0xffff) << 6,
        .fmt = extract32(to_info, 0, 8),
        .tiled = extract32(to_info, 8, 2),
        .swap = extract32(to_info, 10, 2),
        .srgb = extract32(to_info, 13, 1),
    };
    A6xxSurface from = {
        .base = a6xx_reg64(g->regs, TPL1_A2D_SRC_BASE),
        .pitch = extract32(a6xx_ctx(g, TPL1_A2D_SRC_PITCH), 9, 15) << 6,
        .fmt = extract32(from_info, 0, 8),
        .tiled = extract32(from_info, 8, 2),
        .swap = extract32(from_info, 10, 2),
        .srgb = extract32(from_info, 13, 1),
    };
    int left = 0, top = 0;
    bool same, mean;

    r->g = g;
    if (extract32(from_info, 8, 2) == TILE_DRAWN &&
        a6xx_gmem_page(g, from.base)) {
        /* It only has the section of the screen that starts here */
        uint32_t offset = a6xx_ctx(g, SP_WINDOW_OFFSET);

        left = extract32(offset, 0, 14);
        top = extract32(offset, 16, 14);
    }
    /* The internal memory has no tiles here */
    to.samples = a6xx_gmem_page(g, to.base) ? A2D_SAMPLES(to_info) : 1;
    from.samples = a6xx_gmem_page(g, from.base) ? A2D_SAMPLES(from_info) : 1;
    to.tiled &= !a6xx_gmem_page(g, to.base);
    from.tiled &= !a6xx_gmem_page(g, from.base);
    mean = can_average(&from) && !integer && from_info & A2D_SRC_AVERAGE;
    a6xx_surface_init(&to);
    a6xx_surface_init(&from);
    if (!to.cpp || (!solid && !from.cpp)) {
        qemu_log_mask(LOG_UNIMP, "%s: copy from format 0x%02x to 0x%02x\n",
                      TYPE_MSM_A6XX, from.fmt, to.fmt);
        return;
    }
    if (cntl & A2D_SCISSOR) {
        tl = a6xx_ctx(g, GRAS_A2D_SCISSOR_TL);
        br = a6xx_ctx(g, GRAS_A2D_SCISSOR_BR);
        x0 = MAX(x0, (int)extract32(tl, 0, 14));
        y0 = MAX(y0, (int)extract32(tl, 16, 14));
        x1 = MIN(x1, (int)extract32(br, 0, 14) + 1);
        y1 = MIN(y1, (int)extract32(br, 16, 14) + 1);
    }
    for (int i = 0; i < 4; i++) {
        uint32_t v = a6xx_ctx(g, RB_A2D_CLEAR_COLOR + i);

        /* In the format in between, which is not always that of the pixels */
        switch (A2D_IFMT(cntl)) {
        case 0:
        case 1:
            fill[i] = (v & 0xff) / 255.0f;
            break;
        case 2:
            fill[i] = MAX((int8_t)v / 127.0f, -1.0f);
            break;
        case 3:
            fill[i] = a6xx_half_to_float(v);
            break;
        default:
            memcpy(&fill[i], &v, 4);
            break;
        }
    }
    scale_x = (sx1 - sx0) / (turned ? dy1 - dy0 : dx1 - dx0);
    scale_y = (sy1 - sy0) / (turned ? dx1 - dx0 : dy1 - dy0);
    same = !solid && !rotate && from.fmt == to.fmt && from.swap == to.swap &&
           from.srgb == to.srgb && mask == 0xf && scale_x == 1 &&
           scale_y == 1 && !mean;
    for (int y = y0; y < y1; y++) {
        for (int place = x0 * to.samples; place < x1 * to.samples; place++) {
            uint8_t *p = pixel(r, &to, place, y), buf[16];
            float u, v, c[4];
            int tx, ty, x = place / to.samples;

            if (!p) {
                continue;
            }
            if (solid) {
                memcpy(c, fill, sizeof(c));
            } else {
                u = x + 0.5f - dx0;
                v = y + 0.5f - dy0;
                if (turned) {
                    float t = u;

                    u = rotate == 1 ? v : dy1 - dy0 - v;
                    v = rotate == 1 ? dx1 - dx0 - t : t;
                } else {
                    u = rotate == 2 || rotate == 4 ? dx1 - dx0 - u : u;
                    v = rotate == 2 || rotate == 5 ? dy1 - dy0 - v : v;
                }
                u = sx0 + u * scale_x;
                v = sy0 + v * scale_y;
                tx = MAX(MIN(MAX((int)floorf(u), 0), w - 1) - left, 0);
                ty = MAX(MIN(MAX((int)floorf(v), 0), h - 1) - top, 0);
                if (linear && (scale_x != 1 || scale_y != 1)) {
                    float fx = u - 0.5f - floorf(u - 0.5f);
                    float fy = v - 0.5f - floorf(v - 0.5f);

                    memset(c, 0, sizeof(c));
                    for (int i = 0; i < 4; i++) {
                        float part[4];
                        float weight = (i & 1 ? fx : 1 - fx) *
                                       (i & 2 ? fy : 1 - fy);

                        tx = (int)floorf(u - 0.5f) + (i & 1);
                        ty = (int)floorf(v - 0.5f) + (i >> 1);
                        tx = MAX(MIN(MAX(tx, 0), w - 1) - left, 0);
                        ty = MAX(MIN(MAX(ty, 0), h - 1) - top, 0);
                        blit_texel(g, &from, tx, ty, mean, false, part);
                        for (int n = 0; n < 4; n++) {
                            c[n] += part[n] * weight;
                        }
                    }
                } else {
                    if (same) {
                        a6xx_read_bytes(g, from.base +
                                           a6xx_offset(&from,
                                                       tx * from.samples, ty),
                                        buf, from.cpp);
                        memcpy(p, buf, to.cpp);
                        continue;
                    }
                    blit_texel(g, &from, tx, ty, mean, integer, c);
                }
            }
            if (mask != 0xf) {
                float old[4];

                a6xx_unpack(&to, p, integer, old);
                for (int n = 0; n < 4; n++) {
                    if (!(mask & BIT(n))) {
                        memcpy(&c[n], &old[n], 4);
                    }
                }
            }
            a6xx_pack(&to, p, c);
        }
    }
}

/* Drawing */

static void setup_surface(Raster *r, A6xxSurface *s, bool in_gmem,
                          uint32_t gmem_base, uint64_t base, uint32_t pitch)
{
    a6xx_surface_init(s);
    if (in_gmem) {
        *s = (A6xxSurface) {
            .gmem = r->g->gmem, .base = gmem_base, .cpp = s->cpp,
            .fmt = s->fmt, .srgb = s->srgb, .samples = r->samples,
            .pitch = BIN_WIDTH(a6xx_ctx(r->g, RB_CNTL)) * s->cpp * r->samples,
        };
    } else {
        s->base = base;
        s->pitch = pitch;
        a6xx_surface_init(s);
    }
}

static void setup(Raster *r)
{
    static const uint16_t scissors[] = {
        GRAS_SC_SCREEN_SCISSOR, GRAS_SC_VIEWPORT_SCISSOR,
        GRAS_SC_WINDOW_SCISSOR,
    };
    MsmA6xxGfx *g = r->g;
    uint32_t cntl = a6xx_ctx(g, RB_CNTL);
    bool gmem = CNTL_BUFFERS(cntl) != BUFFERS_IN_MEMORY;
    uint32_t offset = a6xx_ctx(g, RB_WINDOW_OFFSET);
    uint32_t outputs = a6xx_ctx(g, RB_PS_OUTPUT_MASK);
    unsigned depth = extract32(a6xx_ctx(g, RB_DEPTH_BUFFER_INFO), 0, 3);

    r->samples = gmem ? MSAA_SAMPLES(a6xx_ctx(g, RB_DEST_MSAA_CNTL)) : 1;
    r->x1 = r->y1 = INT_MAX;
    for (int i = 0; i < ARRAY_SIZE(scissors); i++) {
        uint32_t tl = a6xx_ctx(g, scissors[i]);
        uint32_t br = a6xx_ctx(g, scissors[i] + 1);

        r->x0 = MAX(r->x0, (int)extract32(tl, 0, 16));
        r->y0 = MAX(r->y0, (int)extract32(tl, 16, 16));
        r->x1 = MIN(r->x1, (int)extract32(br, 0, 16) + 1);
        r->y1 = MIN(r->y1, (int)extract32(br, 16, 16) + 1);
    }
    if (gmem) {
        r->offset_x = extract32(offset, 0, 14);
        r->offset_y = extract32(offset, 16, 14);
        r->x0 = MAX(r->x0, r->offset_x);
        r->y0 = MAX(r->y0, r->offset_y);
        r->x1 = MIN(r->x1, r->offset_x + (int)BIN_WIDTH(cntl));
        r->y1 = MIN(r->y1, r->offset_y + (int)BIN_HEIGHT(cntl));
    }

    r->dual_color = a6xx_ctx(g, RB_PS_OUTPUT_CNTL) & OUTPUT_DUAL_COLOR;
    r->num_targets = MIN(extract32(a6xx_ctx(g, RB_PS_MRT_CNTL), 0, 4),
                         ARRAY_SIZE(r->target));
    for (unsigned i = 0; i < ARRAY_SIZE(r->target); i++) {
        Target *t = &r->target[i];
        uint32_t out = a6xx_ctx(g, SP_PS_OUTPUT(i));
        uint32_t info = a6xx_ctx(g, RB_MRT(i) + MRT_BUF_INFO);

        t->regid = extract32(out, 0, 8);
        t->half = out & SP_PS_OUTPUT_HALF;
        if (i >= r->num_targets) {
            continue;
        }
        t->s.fmt = extract32(info, 0, 8);
        t->s.tiled = extract32(info, 8, 2);
        t->s.swap = extract32(info, 13, 2);
        t->s.srgb = a6xx_ctx(g, RB_SRGB_CNTL) & BIT(i);
        setup_surface(r, &t->s, gmem,
                      a6xx_ctx(g, RB_MRT(i) + MRT_BASE_GMEM),
                      a6xx_reg64(g->regs, RB_MRT(i) + MRT_BASE),
                      (a6xx_ctx(g, RB_MRT(i) + MRT_PITCH) & 0xffff) << 6);
        t->control = a6xx_ctx(g, RB_MRT(i) + MRT_CONTROL);
        t->blend = a6xx_ctx(g, RB_MRT(i) + MRT_BLEND_CONTROL);
        if (!extract32(outputs, i * 4, 4) || t->regid >= A6XX_REG_NONE) {
            t->control &= ~(0xfu << 7);
        }
        if (t->control & MRT_ROP_ENABLE && MRT_ROP(t->control) != ROP_COPY) {
            qemu_log_mask(LOG_UNIMP, "%s: raster operation %d\n",
                          TYPE_MSM_A6XX, MRT_ROP(t->control));
        }
        if (!t->s.cpp && t->s.fmt != 0xff && MRT_COMPONENTS(t->control)) {
            qemu_log_mask(LOG_UNIMP, "%s: drawing to format 0x%02x\n",
                          TYPE_MSM_A6XX, t->s.fmt);
        }
    }

    r->depth.fmt = depth == DEPTH_16 ? A6XX_FMT_R16 :
                   depth == DEPTH_24_8 ? A6XX_FMT_Z24S8 : A6XX_FMT_R32F;
    r->depth.tiled = true;
    setup_surface(r, &r->depth, gmem, a6xx_ctx(g, RB_DEPTH_GMEM_BASE),
                  a6xx_reg64(g->regs, RB_DEPTH_BUFFER_BASE),
                  extract32(a6xx_ctx(g, RB_DEPTH_BUFFER_PITCH), 0, 14) << 6);
    r->stencil = r->depth;
    if (a6xx_ctx(g, RB_STENCIL_BUFFER_INFO) & 1) {
        r->stencil = (A6xxSurface) { .fmt = 0x05, .tiled = true };
        setup_surface(r, &r->stencil, gmem, a6xx_ctx(g, RB_STENCIL_GMEM_BASE),
                      a6xx_reg64(g->regs, RB_STENCIL_BUFFER_BASE),
                      extract32(a6xx_ctx(g, RB_STENCIL_BUFFER_PITCH), 0, 12) <<
                      6);
    }
    r->depth_control = depth ? a6xx_ctx(g, RB_DEPTH_CNTL) : 0;
    r->stencil_control = a6xx_ctx(g, RB_STENCIL_CNTL);
    r->mode = a6xx_ctx(g, GRAS_SU_CNTL);
    for (int i = 0; i < 4; i++) {
        r->blend_color[i] = ctx_float(g, RB_BLEND_RED + i);
    }
}

static void draw_primitives(Raster *r, unsigned type, const Vertex *v,
                            const uint32_t *order, unsigned n)
{
    bool last = a6xx_ctx(r->g, PC_CNTL) & PC_PROVOKING_LAST;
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
        qemu_log_mask(LOG_UNIMP, "%s: primitive type %d\n", TYPE_MSM_A6XX,
                      type);
        break;
    }
#undef V
}

typedef struct Draw {
    uint32_t initiator;
    uint32_t instances;
    uint32_t count;
    uint32_t first;
    uint64_t index;             /* Where the indices are */
    uint32_t max;               /* How many of them */
} Draw;

/* More than this in one draw is taken for a mistake */
#define MAX_COUNT               (16 * MiB)

/*
 * Reads the indices. Those that appear next to each other are often the same,
 * so "order" says which of the vertices to use at each place.
 */
static unsigned read_indices(MsmA6xxGfx *g, const Draw *d, uint32_t *index,
                             uint32_t *order)
{
    bool restart = a6xx_ctx(g, PC_CNTL) & PC_PRIMITIVE_RESTART;
    unsigned size = 1u << MIN(extract32(d->initiator, 10, 2), 2);
    uint32_t min = UINT32_MAX, max = 0, unique = 0, count = d->count;
    g_autofree uint8_t *raw = NULL;
    g_autofree uint32_t *slot = NULL;

    if (extract32(d->initiator, 6, 2) != INDEX_IN_MEMORY) {
        for (uint32_t i = 0; i < count; i++) {
            order[i] = index[i] = i;
        }
        return count;
    }
    raw = g_malloc0((size_t)count * size);
    if (d->first < d->max) {
        a6xx_read_bytes(g, d->index + (uint64_t)d->first * size, raw,
                        MIN(count, d->max - d->first) * size);
    }
    for (uint32_t i = 0; i < count; i++) {
        uint32_t v = ldn_le_p(raw + i * size, size);

        order[i] = i;
        index[i] = v;
        if (restart && v == (a6xx_ctx(g, PC_RESTART_INDEX) &
                             MAKE_64BIT_MASK(0, size * 8))) {
            order[i] = UINT32_MAX;          /* Starts another primitive */
        } else {
            min = MIN(min, v);
            max = MAX(max, v);
        }
    }
    if (min > max || max - min > count * 4ULL) {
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

/* Selects the sample to draw. Returns false if software masked it. */
static bool set_sample(Raster *r, unsigned sample)
{
    /* In sixteenths of a pixel */
    static const int8_t places[2][4][2] = {
        { { 4, 4 }, { -4, -4 } },
        { { -2, -6 }, { 6, -2 }, { -6, 2 }, { 2, 6 } },
    };
    uint32_t cntl = a6xx_ctx(r->g, RB_DEST_MSAA_CNTL);

    r->sample = sample;
    r->shift_x = r->shift_y = 0;
    if (r->samples == 1) {
        return true;
    }
    if (!(cntl & MSAA_DISABLE) &&
        MSAA_SAMPLES(a6xx_ctx(r->g, RB_RAS_MSAA_CNTL)) == r->samples) {
        const int8_t *place = places[r->samples == 4][sample];

        r->shift_x = place[0] * (SUBPIXELS / 16);
        r->shift_y = place[1] * (SUBPIXELS / 16);
    }
    return BLEND_SAMPLE_MASK(a6xx_ctx(r->g, RB_BLEND_CNTL)) & BIT(sample);
}

static void draw(MsmA6xxGfx *g, const Draw *d)
{
    uint32_t vs_cntl = a6xx_ctx(g, SP_VS_CNTL_0);
    uint32_t ps_cntl = a6xx_ctx(g, SP_PS_CNTL_0);
    g_autofree Raster *r = NULL;
    g_autofree uint32_t *index = NULL, *order = NULL;
    g_autofree Vertex *v = NULL;
    const A6xxShader *vs, *fs;
    A6xxExec *x = &g->exec;
    bool prepared = false;
    uint32_t used;

    if (CNTL_RENDER_MODE(a6xx_ctx(g, RB_CNTL)) == RENDER_BINNING || !d->count ||
        d->count > MAX_COUNT) {
        return;
    }
    r = g_new0(Raster, 1);
    r->g = g;
    r->x = x;
    x->gfx = g;
    setup(r);
    if (r->x0 >= r->x1 || r->y0 >= r->y1) {
        return;
    }
    if (extract32(d->initiator, 16, 2)) {
        qemu_log_mask(LOG_UNIMP, "%s: draw 0x%08x with more shaders\n",
                      TYPE_MSM_A6XX, d->initiator);
    }
    vs = a6xx_shader_get(g, A6XX_VS, a6xx_reg64(g->regs, SP_VS_BASE),
                         a6xx_ctx(g, SP_VS_INSTR_SIZE) * INSTR_UNIT,
                         vs_cntl & VS_MERGED_REGS);
    fs = a6xx_shader_get(g, A6XX_FS, a6xx_reg64(g->regs, SP_PS_BASE),
                         a6xx_ctx(g, SP_PS_INSTR_SIZE) * INSTR_UNIT,
                         ps_cntl & PS_MERGED_REGS);
    if (!vs->count) {
        return;
    }
    r->fs = fs;
    r->num_var = MIN(extract32(a6xx_ctx(g, VPC_VS_CNTL), 0, 8),
                     A6XX_NUM_VARYINGS);
    r->early_depth = !fs->kills &&
                     !(a6xx_ctx(g, RB_PS_OUTPUT_CNTL) &
                       (OUTPUT_DEPTH | OUTPUT_SAMPLE_MASK)) &&
                     !(a6xx_ctx(g, RB_ALPHA_TEST_CNTL) & ALPHA_TEST);

    index = g_new(uint32_t, d->count);
    order = g_new(uint32_t, d->count);
    used = read_indices(g, d, index, order);
    for (uint32_t i = 0; i < used; i++) {
        index[i] += a6xx_ctx(g, VFD_INDEX_OFFSET);
    }
    v = g_new0(Vertex, used);
    x->prepared = false;
    for (uint32_t instance = 0; instance < d->instances; instance++) {
        x->consts = g->consts[A6XX_VS];
        x->stage = A6XX_VS;
        x->prepared = instance > 0;
        for (uint32_t i = 0; i < used; i += A6XX_LANES) {
            run_vertices(g, vs, v + i, index + i, MIN(used - i, A6XX_LANES),
                         instance);
        }
        x->consts = g->consts[A6XX_FS];
        x->stage = A6XX_FS;
        x->prepared = prepared;
        bool use_metal = a6xx_metal_enabled(g) &&
                         CNTL_BUFFERS(a6xx_ctx(g, RB_CNTL)) != BUFFERS_IN_MEMORY;
        bool drew_metal = false;
        if (use_metal) {
            uint32_t rb_cntl = a6xx_ctx(g, RB_CNTL);
            r->metal_tris = g_array_new(FALSE, FALSE, sizeof(A6xxMetalTri));
            r->metal_vars = g_array_new(FALSE, FALSE, sizeof(float));
            r->sample = 0;
            r->shift_x = r->shift_y = 0;
            for (uint32_t i = 0; i < d->count;) {
                uint32_t end = i;

                while (end < d->count && order[end] != UINT32_MAX) {
                    end++;
                }
                draw_primitives(r, extract32(d->initiator, 0, 6), v,
                                order + i, end - i);
                i = end + 1;
            }
            if (r->metal_tris->len == 0) {
                drew_metal = true;
            } else {
                a6xx_shader_run_preamble(x, r->fs);
                A6xxMetalDraw md = {
                    .fs = r->fs,
                    .num_var = r->num_var,
                    .x0 = r->x0, .y0 = r->y0, .x1 = r->x1, .y1 = r->y1,
                    .offset_x = r->offset_x, .offset_y = r->offset_y,
                    .bin_w = BIN_WIDTH(rb_cntl), .bin_h = BIN_HEIGHT(rb_cntl),
                    .gmem = true,
                    .samples = r->samples,
                    .num_targets = r->num_targets,
                    .dual_color = r->dual_color,
                    .depth = &r->depth,
                    .stencil = &r->stencil,
                    .depth_control = r->depth_control,
                    .stencil_control = r->stencil_control,
                };
                for (unsigned ti = 0; ti < r->num_targets; ti++) {
                    md.target[ti] = (A6xxMetalTarget){
                        .s = &r->target[ti].s,
                        .control = r->target[ti].control,
                        .blend = r->target[ti].blend,
                        .regid = r->target[ti].regid,
                        .half = r->target[ti].half,
                    };
                }
                memcpy(md.blend_color, r->blend_color, sizeof(md.blend_color));
                drew_metal = a6xx_metal_draw(
                    g, &md,
                    (const A6xxMetalTri *)r->metal_tris->data,
                    r->metal_tris->len,
                    (const float *)r->metal_vars->data,
                    r->metal_vars->len);
            }
            g_array_free(r->metal_tris, TRUE);
            g_array_free(r->metal_vars, TRUE);
            r->metal_tris = NULL;
            r->metal_vars = NULL;
        }
        if (!drew_metal) {
            if (a6xx_metal_enabled(g)) {
                a6xx_metal_sync_all(g);
                a6xx_metal_mark_cpu_gmem(g, !use_metal, false);
            }
            for (unsigned sample = 0; sample < r->samples; sample++) {
                if (!set_sample(r, sample)) {
                    continue;
                }
                for (uint32_t i = 0; i < d->count;) {
                    uint32_t end = i;

                    while (end < d->count && order[end] != UINT32_MAX) {
                        end++;
                    }
                    draw_primitives(r, extract32(d->initiator, 0, 6), v,
                                    order + i, end - i);
                    i = end + 1;
                }
            }
        }
        prepared = x->prepared;
    }
}

void a6xx_draw(MsmA6xxGfx *g, uint8_t opcode, const uint32_t *p, uint32_t n)
{
    Draw d = { .initiator = p[0] };
    uint64_t addr;

    switch (opcode) {
    case CP_DRAW_INDX_OFFSET:
        d.instances = p[1];
        d.count = p[2];
        if (n >= 7) {
            d.first = p[3];
            d.index = a6xx_addr(p[4], p[5]);
            d.max = p[6];
        }
        break;
    case CP_DRAW_INDIRECT:
        if (n < 3) {
            return;
        }
        addr = a6xx_addr(p[1], p[2]);
        d.count = a6xx_read32(g, addr);
        d.instances = a6xx_read32(g, addr + 4);
        break;
    case CP_DRAW_INDX_INDIRECT:
        if (n < 6) {
            return;
        }
        addr = a6xx_addr(p[4], p[5]);
        d.index = a6xx_addr(p[1], p[2]);
        d.max = p[3];
        d.count = a6xx_read32(g, addr);
        d.instances = a6xx_read32(g, addr + 4);
        d.first = a6xx_read32(g, addr + 8);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "%s: draw command 0x%02x\n", TYPE_MSM_A6XX,
                      opcode);
        return;
    }
    draw(g, &d);
}

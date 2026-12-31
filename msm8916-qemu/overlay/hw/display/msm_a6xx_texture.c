/*
 * Qualcomm Adreno 619 graphics processor: textures
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Not modelled: compressed formats, those of videos other than 4:2:0, anisotropic filtering, shadow
 * comparison and several samples for each pixel (the first counts).
 *
 * Descriptors from the Freedreno project's documentation (a6xx_descriptors.xml
 * in Mesa), the places of mipmaps from its fd6_layout.c.
 */

#include "qemu/osdep.h"
#include <math.h>
#include "msm_a6xx_internal.h"
#include "qemu/bswap.h"
#include "qemu/log.h"

#define TPL1_GFX_BORDER_COLOR_BASE 0xb302
#define TPL1_WINDOW_OFFSET      0xb307
#define   BORDER_COLOR_SIZE         128

enum {
    TEX_1D, TEX_2D, TEX_CUBE, TEX_3D, TEX_BUFFER,
};

enum {
    WRAP_REPEAT, WRAP_CLAMP, WRAP_MIRROR, WRAP_BORDER, WRAP_MIRROR_CLAMP,
};

/* Smaller levels than this have no tiles, unless the descriptor says so */
#define MIN_TILED_WIDTH         16

/* How an instruction names its texture and sampler */
enum {
    DESC_UNIFORM, DESC_BINDLESS_A1_UNIFORM, DESC_BINDLESS_NONUNIFORM,
    DESC_BINDLESS_A1_NONUNIFORM, DESC_NONUNIFORM, DESC_BINDLESS_UNIFORM,
    DESC_BINDLESS_IMM, DESC_BINDLESS_A1_IMM,
};

typedef struct A6xxSampler {
    bool mag_linear;
    bool min_linear;
    bool mip_linear;
    bool unnormalized;
    bool chroma_linear;
    uint8_t wrap[3];
    float bias;
    float min_lod;
    float max_lod;
    float border[4];
} A6xxSampler;

static bool format_is_unorm8(unsigned fmt)
{
    switch (fmt) {
    case A6XX_FMT_A8:
    case A6XX_FMT_R8:
    case A6XX_FMT_4444:
    case A6XX_FMT_5551:
    case A6XX_FMT_565:
    case A6XX_FMT_RG8:
    case A6XX_FMT_L8A8:
    case A6XX_FMT_RGB8:
    case A6XX_FMT_RGBA8:
    case A6XX_FMT_RGBX8:
        return true;
    }
    return false;
}

static void texture_decode(MsmA6xxGfx *g, A6xxTexture *t)
{
    const uint32_t *c = t->desc;
    uint32_t pitch = extract32(c[2], 7, 22);
    uint32_t align = 64u << extract32(c[2], 0, 4);
    uint64_t layer = (uint64_t)extract32(c[3], 0, 23) << 12;
    uint64_t min_layer = (uint64_t)extract32(c[3], 23, 4) << 12;
    uint64_t addr = (uint64_t)extract32(c[5], 0, 17) << 32 | (c[4] & ~31u);
    uint64_t addr0 = addr;
    bool tile_all = c[3] & BIT(27);
    A6xxSurface s = {
        .fmt = extract32(c[0], 22, 8),
        .swap = extract32(c[0], 30, 2),
        .srgb = extract32(c[0], 2, 1),
    };

    t->planes = s.fmt == A6XX_FMT_NV12 || s.fmt == A6XX_FMT_NV12_4R ? 2 :
                s.fmt == A6XX_FMT_YV12 ? 3 : 0;
    if (t->planes) {
        s.fmt = A6XX_FMT_R8;
        t->chroma_mid[0] = c[0] & BIT(16);
        t->chroma_mid[1] = c[0] & BIT(18);
        for (int i = 0; i < t->planes - 1; i++) {
            A6xxSurface *p = &t->chroma[i];

            *p = (A6xxSurface) {
                .fmt = t->planes == 2 ? A6XX_FMT_RG8 : A6XX_FMT_R8,
                .base = (uint64_t)extract32(c[8 + i * 2], 0, 17) << 32 |
                        (c[7 + i * 2] & ~31u),
                .pitch = extract32(c[6], 8, 24),
                .tiled = extract32(c[0], 0, 2),
            };
            a6xx_surface_init(p);
        }
    }
    t->type = extract32(c[2], 29, 3);
    t->levels = t->planes ? 1 :
                MIN(extract32(c[0], 16, 4) + 1, A6XX_MAX_LEVELS);
    t->width = MAX(extract32(c[1], 0, 15), 1);
    t->height = MAX(extract32(c[1], 15, 15), 1);
    t->depth = MAX(extract32(c[5], 17, 13), 1);
    if (t->type == TEX_BUFFER) {
        t->width = MAX(extract32(c[1], 0, 30), 1);
        t->height = 1;
        t->levels = 1;
    }
    for (int i = 0; i < 4; i++) {
        t->swiz[i] = extract32(c[0], 4 + i * 3, 3);
    }
    t->unorm8 = format_is_unorm8(s.fmt) && !s.srgb && !t->planes;
    if (!a6xx_formats[s.fmt].cpp) {
        qemu_log_mask(LOG_UNIMP, "%s: texture format 0x%02x\n", TYPE_MSM_A6XX,
                      s.fmt);
    }
    for (unsigned l = 0; l < t->levels; l++) {
        uint32_t rows = MAX(t->height >> l, 1);
        uint64_t size;

        s.base = addr;
        s.pitch = l ? ROUND_UP(pitch >> l, align) : pitch;
        s.tiled = extract32(c[0], 0, 2) && !a6xx_gmem_page(g, addr) &&
                  (tile_all || (t->width >> l) >= MIN_TILED_WIDTH);
        a6xx_surface_init(&s);
        t->level[l] = s;
        if (s.tiled) {
            rows = ROUND_UP(rows, s.cpp == 1 ? 32 : 16);
        }
        size = (uint64_t)rows * s.pitch;
        if (t->type == TEX_3D) {
            size = MAX(layer >> (l * 2), min_layer);
            t->layer_size[l] = size;
            size *= MAX(t->depth >> l, 1);
        } else {
            t->layer_size[l] = layer;
        }
        addr += size;
    }
    /* What is drawn at the moment, as opposed to other data in there */
    t->drawn = extract32(c[0], 0, 2) == TILE_DRAWN && a6xx_gmem_page(g, addr0);
    t->samples = 1 << MIN(extract32(c[0], 20, 2), 2);
    t->valid = true;
}

static const A6xxTexture *texture_get(MsmA6xxGfx *g, const uint32_t *desc)
{
    uint32_t hash = desc[4] / 4096 ^ desc[1] ^ desc[0] >> 22;
    A6xxTexture *t = &g->texture[hash % ARRAY_SIZE(g->texture)];

    if (!t->valid || memcmp(t->desc, desc, sizeof(t->desc))) {
        memcpy(t->desc, desc, sizeof(t->desc));
        texture_decode(g, t);
    }
    return t;
}

static A6xxSampler sampler_get(MsmA6xxGfx *g, const uint32_t *c)
{
    A6xxSampler s = {
        .mip_linear = extract32(c[0], 0, 1),
        .mag_linear = extract32(c[0], 1, 2),
        .min_linear = extract32(c[0], 3, 2),
        .wrap = {
            extract32(c[0], 5, 3), extract32(c[0], 8, 3),
            extract32(c[0], 11, 3),
        },
        .bias = sextract32(c[0], 19, 13) / 256.0f,
        .unnormalized = extract32(c[1], 5, 1),
        .chroma_linear = extract32(c[2], 5, 1),
        .max_lod = extract32(c[1], 8, 12) / 256.0f,
        .min_lod = extract32(c[1], 20, 12) / 256.0f,
    };

    if (s.wrap[0] != WRAP_BORDER && s.wrap[1] != WRAP_BORDER) {
        return s;
    }
    if (c[2] & BIT(4)) {
        unsigned color = extract32(c[2], 2, 2);

        s.border[0] = s.border[1] = s.border[2] = color >> 1;
        s.border[3] = color & 1;
    } else {
        a6xx_read_bytes(g, a6xx_reg64(g->regs, TPL1_GFX_BORDER_COLOR_BASE) +
                           (uint64_t)(c[2] >> 7) * BORDER_COLOR_SIZE,
                        s.border, sizeof(s.border));
    }
    return s;
}

/* Copies one texel; those of three parts can cross the end of a page */
static const uint8_t *texel(MsmA6xxGfx *g, const A6xxTexture *t,
                            unsigned level, unsigned layer, uint32_t tx,
                            uint32_t ty, uint8_t *buf)
{
    const A6xxSurface *s = &t->level[level];
    uint64_t addr;

    if (unlikely(t->drawn)) {
        /* Software gives the position on the screen, not in its section */
        uint32_t offset = g->regs[TPL1_WINDOW_OFFSET];

        tx -= MIN(tx, extract32(offset, 0, 14));
        ty -= MIN(ty, extract32(offset, 16, 14));
        /* Only the first sample */
        tx *= t->samples;
    }
    addr = s->base + layer * t->layer_size[level] + a6xx_offset(s, tx, ty);
    if (likely(addr % A6XX_PAGE_SIZE + s->cpp <= A6XX_PAGE_SIZE)) {
        return a6xx_host(g, addr, false);
    }
    a6xx_read_bytes(g, addr, buf, s->cpp);
    return buf;
}

/* As red, green, blue and alpha from the lowest byte on */
static uint32_t texel_unorm8(const A6xxSurface *s, const uint8_t *p)
{
    uint32_t v, r, g, b, a = 0xff;

    switch (s->fmt) {
    case A6XX_FMT_RGBA8:
    case A6XX_FMT_RGBX8:
        v = ldl_le_p(p);
        switch (s->swap) {
        case 0:
            break;
        case 1:
            v = (v & 0xff00ff00) | (v >> 16 & 0xff) | (v & 0xff) << 16;
            break;
        case 2:
            v = ror32(v, 8);
            break;
        default:
            v = bswap32(v);
            break;
        }
        return s->fmt == A6XX_FMT_RGBX8 ? v | 0xff000000 : v;
    case A6XX_FMT_RGB8:
        return s->swap & 1 ? p[2] | p[1] << 8 | p[0] << 16 | 0xff000000
                           : p[0] | p[1] << 8 | p[2] << 16 | 0xff000000;
    case A6XX_FMT_RG8:
        return p[0] | p[1] << 8 | 0xff000000;
    case A6XX_FMT_L8A8:
        return p[0] * 0x10101u | (uint32_t)p[1] << 24;
    case A6XX_FMT_R8:
        return p[0] | 0xff000000;
    case A6XX_FMT_A8:
        return (uint32_t)p[0] << 24;
    case A6XX_FMT_565:
        v = lduw_le_p(p);
        r = extract32(v, 0, 5);
        g = extract32(v, 5, 6);
        b = extract32(v, 11, 5);
        r = r << 3 | r >> 2;
        g = g << 2 | g >> 4;
        b = b << 3 | b >> 2;
        break;
    case A6XX_FMT_5551:
        v = lduw_le_p(p);
        r = extract32(v, 0, 5);
        g = extract32(v, 5, 5);
        b = extract32(v, 10, 5);
        r = r << 3 | r >> 2;
        g = g << 3 | g >> 2;
        b = b << 3 | b >> 2;
        a = v & 0x8000 ? 0xff : 0;
        break;
    default:
        v = lduw_le_p(p);
        v = (v & 0xf) | (v & 0xf0) << 4 | (v & 0xf00) << 8 | (v & 0xf000) << 12;
        v *= 0x11;
        r = extract32(v, 0, 8);
        g = extract32(v, 8, 8);
        b = extract32(v, 16, 8);
        a = v >> 24;
        break;
    }
    if (s->swap & 1) {
        return b | g << 8 | r << 16 | a << 24;
    }
    return r | g << 8 | b << 16 | a << 24;
}

/* Returns -1 for places outside that have the colour of the border */
static int32_t wrap(int32_t v, int32_t size, unsigned mode)
{
    if (likely((uint32_t)v < size)) {
        return v;
    }
    switch (mode) {
    case WRAP_REPEAT:
        v %= size;
        return v < 0 ? v + size : v;
    case WRAP_MIRROR:
        v %= size * 2;
        v = v < 0 ? v + size * 2 : v;
        return v < size ? v : size * 2 - 1 - v;
    case WRAP_MIRROR_CLAMP:
        v = v < 0 ? -1 - v : v;
        break;
    case WRAP_BORDER:
        return -1;
    }
    return v < 0 ? 0 : MIN(v, size - 1);
}

/* Far away coordinates must still fit an integer */
static float limit(float v)
{
    return v > -1e6f ? MIN(v, 1e6f) : -1e6f;
}

/* The four texels around a position, and where between them it is */
typedef struct Square {
    int32_t x[2];
    int32_t y[2];
    uint32_t fx;
    uint32_t fy;
} Square;

static Square square_at(const A6xxSampler *s, int32_t w, int32_t h, float u,
                        float v)
{
    /* Positions between texels have a precision of 1/256 */
    int32_t x0 = lrintf(limit(u) * 256) - 128;
    int32_t y0 = lrintf(limit(v) * 256) - 128;

    return (Square) {
        .x = { wrap(x0 >> 8, w, s->wrap[0]), wrap((x0 >> 8) + 1, w,
                                                  s->wrap[0]) },
        .y = { wrap(y0 >> 8, h, s->wrap[1]), wrap((y0 >> 8) + 1, h,
                                                  s->wrap[1]) },
        .fx = x0 & 0xff,
        .fy = y0 & 0xff,
    };
}

static void texel_float(MsmA6xxGfx *g, const A6xxTexture *t,
                        const A6xxSampler *s, unsigned level, unsigned layer,
                        int32_t tx, int32_t ty, float *c)
{
    uint8_t buf[16];

    if (tx < 0 || ty < 0) {
        memcpy(c, s->border, sizeof(s->border));
    } else {
        a6xx_unpack(&t->level[level], texel(g, t, level, layer, tx, ty, buf),
                    false, c);
    }
}

/* Blends four texels of one plane of a video */
static void plane_sample(MsmA6xxGfx *g, const A6xxSurface *p, const Square *q,
                         uint64_t offset, float *out)
{
    for (int i = 0; i < 4; i++) {
        uint32_t weight = (i & 1 ? q->fx : 256 - q->fx) *
                          (i & 2 ? q->fy : 256 - q->fy);
        uint64_t addr = p->base + offset +
                        a6xx_offset(p, q->x[i & 1], q->y[i >> 1]);
        uint8_t buf[2] = { };

        if (weight) {
            a6xx_read_bytes(g, addr, buf, p->cpp);
            for (int n = 0; n < p->cpp; n++) {
                out[n] += buf[n] * weight / (255.0f * 65536);
            }
        }
    }
}

/* A video's brightness as red, and its colours as green and blue */
static void video_sample(MsmA6xxGfx *g, const A6xxTexture *t,
                         const A6xxSampler *s, unsigned layer, bool linear,
                         float u, float v, float *out)
{
    int32_t w = DIV_ROUND_UP(t->width, 2), h = DIV_ROUND_UP(t->height, 2);
    uint64_t offset = layer * t->layer_size[0];
    /* Without a filter: the middle of a texel */
    float x = linear ? u : floorf(limit(u)) + 0.5f;
    float y = linear ? v : floorf(limit(v)) + 0.5f;
    A6xxSampler edge = *s;
    Square q;

    edge.wrap[0] = edge.wrap[1] = WRAP_CLAMP;
    q = square_at(&edge, t->width, t->height, x, y);
    memset(out, 0, 4 * sizeof(*out));
    plane_sample(g, &t->level[0], &q, offset, out);
    if (s->chroma_linear) {
        x = x / 2 + (t->chroma_mid[0] ? 0 : 0.25f);
        y = y / 2 + (t->chroma_mid[1] ? 0 : 0.25f);
    } else {
        x = floorf(limit(x) / 2) + 0.5f;
        y = floorf(limit(y) / 2) + 0.5f;
    }
    q = square_at(&edge, w, h, x, y);
    for (int i = 0; i < t->planes - 1; i++) {
        plane_sample(g, &t->chroma[i], &q, offset, out + 1 + i);
    }
    out[3] = 1;
}

static void sample(MsmA6xxGfx *g, const A6xxTexture *t, const A6xxSampler *s,
                   unsigned level, unsigned layer, bool linear, float u,
                   float v, A6xxVec *out, unsigned lane)
{
    int32_t w = MAX(t->width >> level, 1);
    int32_t h = MAX(t->height >> level, 1);
    float sum[4] = { };
    uint8_t buf[16];
    Square q;

    if (!s->unnormalized) {
        u *= w;
        v *= h;
    }
    if (t->planes) {
        video_sample(g, t, s, layer, linear, u, v, sum);
        for (int i = 0; i < 4; i++) {
            out[i].f[lane] = sum[i];
        }
        return;
    }
    if (!linear) {
        texel_float(g, t, s, level, layer, wrap(floorf(limit(u)), w,
                                                s->wrap[0]),
                    wrap(floorf(limit(v)), h, s->wrap[1]), sum);
        for (int i = 0; i < 4; i++) {
            out[i].f[lane] = sum[i];
        }
        return;
    }
    q = square_at(s, w, h, u, v);
    if (likely(t->unorm8 && (q.x[0] | q.x[1] | q.y[0] | q.y[1]) >= 0)) {
        uint64_t rb = 0, ga = 0;

        for (int i = 0; i < 4; i++) {
            uint32_t weight = (i & 1 ? q.fx : 256 - q.fx) *
                              (i & 2 ? q.fy : 256 - q.fy);
            uint32_t c;

            if (!weight) {
                continue;
            }
            c = texel_unorm8(&t->level[level],
                             texel(g, t, level, layer, q.x[i & 1], q.y[i >> 1],
                                   buf));
            rb += ((c & 0xff) | (uint64_t)(c & 0xff0000) << 16) * weight;
            ga += ((c >> 8 & 0xff) | (uint64_t)(c >> 24) << 32) * weight;
        }
        out[0].f[lane] = (int32_t)rb * (1 / (255.0f * 65536));
        out[1].f[lane] = (int32_t)ga * (1 / (255.0f * 65536));
        out[2].f[lane] = (int32_t)(rb >> 32) * (1 / (255.0f * 65536));
        out[3].f[lane] = (int32_t)(ga >> 32) * (1 / (255.0f * 65536));
        return;
    }
    for (int i = 0; i < 4; i++) {
        float weight = (i & 1 ? q.fx : 256 - q.fx) *
                       (i & 2 ? q.fy : 256 - q.fy) / 65536.0f;
        float c[4];

        texel_float(g, t, s, level, layer, q.x[i & 1], q.y[i >> 1], c);
        for (int n = 0; n < 4; n++) {
            sum[n] += c[n] * weight;
        }
    }
    for (int i = 0; i < 4; i++) {
        out[i].f[lane] = sum[i];
    }
}

/* One component of all four texels, against the clock from the lower left */
static void gather(MsmA6xxGfx *g, const A6xxTexture *t, const A6xxSampler *s,
                   unsigned layer, unsigned comp, float u, float v,
                   A6xxVec *out, unsigned lane)
{
    static const uint8_t order[4] = { 2, 3, 1, 0 };
    float scale_x = s->unnormalized ? 1 : t->width;
    float scale_y = s->unnormalized ? 1 : t->height;
    Square q = square_at(s, t->width, t->height, u * scale_x, v * scale_y);
    unsigned from = t->swiz[comp];

    for (int i = 0; i < 4; i++) {
        float c[4];

        texel_float(g, t, s, 0, layer, q.x[order[i] & 1], q.y[order[i] >> 1],
                    c);
        out[i].f[lane] = from < 4 ? c[from] : from == 5;
    }
}

/* Selects the face of a cube and the position on it */
static unsigned cube_face(float *u, float *v, float r)
{
    float ax = fabsf(*u), ay = fabsf(*v), az = fabsf(r), m, s, t;
    unsigned face;

    if (ax >= ay && ax >= az) {
        face = *u < 0;
        m = ax;
        s = *u < 0 ? r : -r;
        t = -*v;
    } else if (ay >= az) {
        face = 2 + (*v < 0);
        m = ay;
        s = *u;
        t = *v < 0 ? -r : r;
    } else {
        face = 4 + (r < 0);
        m = az;
        s = r < 0 ? -*u : *u;
        t = -*v;
    }
    m = m > 0 ? 0.5f / m : 0;
    *u = s * m + 0.5f;
    *v = t * m + 0.5f;
    return face;
}

static void swizzle(A6xxExec *x, const A6xxTexture *t, bool raw,
                    const A6xxVec *in)
{
    for (unsigned c = 0; c < 4; c++) {
        unsigned from = t->swiz[c];

        if (from < 4) {
            memcpy(x->tmp[c].u, in[from].u, x->n * 4);
            continue;
        }
        for (unsigned i = 0; i < x->n; i++) {
            if (raw) {
                x->tmp[c].u[i] = from == 5;
            } else {
                x->tmp[c].f[i] = from == 5;
            }
        }
    }
}

/* Where a texture instruction gets its numbers from */
typedef struct Coords {
    const A6xxVec *c[6];
    A6xxVec buf[6];
} Coords;

/* Coordinates are whole numbers for some instructions */
static void coords_get(A6xxExec *x, const A6xxSrc *s, unsigned n, bool is_float,
                       Coords *to)
{
    for (unsigned i = 0; i < n; i++) {
        to->c[i] = a6xx_reg_get(x, s->num + i, s->half, is_float, &to->buf[i]);
    }
}

static void run_sample(A6xxExec *x, const A6xxInstr *in, const A6xxTexture *t,
                       const A6xxSampler *s, const Coords *co,
                       const A6xxVec *extra)
{
    const A6xxVec *cu = co->c[0], *cv = co->c[1];
    bool cube = t->type == TEX_CUBE;
    bool is_gather = in->opc >= A6XX_GATHER4R && in->opc <= A6XX_GATHER4A;
    unsigned third = 2 + cube;
    const A6xxVec *cr = cube ? co->c[2] : NULL;
    const A6xxVec *cl = in->flags & A6XX_TEX_ARRAY || t->type == TEX_3D ?
                        co->c[third] : NULL;
    const A6xxVec *cq = in->flags & A6XX_TEX_PROJ ? co->c[third + !!cl] : NULL;
    /* Without mipmaps and with one filter the size on screen is no matter */
    bool need_lod = t->levels > 1 || s->mag_linear != s->min_linear;
    A6xxVec out[4] QEMU_UNINITIALIZED, u QEMU_UNINITIALIZED;
    A6xxVec v QEMU_UNINITIALIZED;
    uint8_t face[A6XX_LANES] = { };

    for (unsigned i = 0; i < x->n; i++) {
        float q = cq ? 1 / cq->f[i] : 1;

        u.f[i] = cu->f[i] * q;
        v.f[i] = t->type == TEX_1D ? 0 : cv->f[i] * q;
        if (cube) {
            face[i] = cube_face(&u.f[i], &v.f[i], cr->f[i]);
        }
    }
    for (unsigned quad = 0; quad < x->n; quad += 4) {
        float lod = 0;

        if (need_lod && x->stage == A6XX_FS && in->opc != A6XX_SAML) {
            float w = s->unnormalized ? 1 : t->width;
            float h = s->unnormalized ? 1 : t->height;
            float ux = (u.f[quad + 1] - u.f[quad]) * w;
            float vx = (v.f[quad + 1] - v.f[quad]) * h;
            float uy = (u.f[quad + 2] - u.f[quad]) * w;
            float vy = (v.f[quad + 2] - v.f[quad]) * h;
            float rho = MAX(ux * ux + vx * vx, uy * uy + vy * vy);

            lod = rho > 0 ? 0.5f * log2f(rho) : -16;
        }
        for (unsigned i = quad; i < quad + 4; i++) {
            float l = lod;
            unsigned layer = face[i], level;
            bool linear;

            if (x->masked && !x->mask.u[i]) {
                continue;
            }
            if (in->opc == A6XX_SAML) {
                l = extra->f[i];
            } else if (in->opc == A6XX_SAMB) {
                l += extra->f[i];
            }
            if (need_lod) {
                l = MIN(MAX(l + s->bias, s->min_lod), s->max_lod);
            }
            if (cl) {
                float max = t->depth - 1;
                float n = t->type == TEX_3D ? cl->f[i] * t->depth :
                                              cl->f[i] + 0.5f;

                layer = n > 0 ? MIN(n, max) : 0;
                layer = cube ? layer * 6 + face[i] : layer;
            }
            if (is_gather) {
                gather(x->gfx, t, s, layer, in->opc - A6XX_GATHER4R, u.f[i],
                       v.f[i], out, i);
                continue;
            }
            linear = l > 0 ? s->min_linear : s->mag_linear;
            l = MIN(MAX(l, 0), t->levels - 1);
            level = s->mip_linear ? (unsigned)l : (unsigned)(l + 0.5f);
            sample(x->gfx, t, s, level, layer, linear, u.f[i], v.f[i], out, i);
            if (s->mip_linear && l > level) {
                float first[4], f = l - level;

                for (int c = 0; c < 4; c++) {
                    first[c] = out[c].f[i];
                }
                sample(x->gfx, t, s, level + 1, layer, linear, u.f[i], v.f[i],
                       out, i);
                for (int c = 0; c < 4; c++) {
                    out[c].f[i] = first[c] + (out[c].f[i] - first[c]) * f;
                }
            }
        }
    }
    if (is_gather) {
        memcpy(x->tmp, out, sizeof(out));
    } else {
        swizzle(x, t, false, out);
    }
}

/* Reads single texels, at whole numbers */
static void run_fetch(A6xxExec *x, const A6xxInstr *in, const A6xxTexture *t,
                      const Coords *co, const A6xxVec *lod)
{
    unsigned kind = a6xx_formats[t->level[0].fmt].kind;
    bool raw = (kind == A6XX_UINT || kind == A6XX_SINT) &&
               in->type != A6XX_F16 && in->type != A6XX_F32;
    bool layers = in->flags & A6XX_TEX_ARRAY || t->type == TEX_3D;
    A6xxVec out[4] QEMU_UNINITIALIZED;

    for (unsigned i = 0; i < x->n; i++) {
        unsigned level = in->opc == A6XX_ISAML ? MIN(lod->u[i], t->levels - 1)
                                               : 0;
        uint32_t last_x = MAX(t->width >> level, 1) - 1;
        uint32_t last_y = MAX(t->height >> level, 1) - 1;
        unsigned layer = layers ? MIN(co->c[2]->u[i], t->depth - 1) : 0;
        uint8_t buf[16];
        float c[4];

        if (x->masked && !x->mask.u[i]) {
            continue;
        }
        a6xx_unpack(&t->level[level],
                    texel(x->gfx, t, level, layer, MIN(co->c[0]->u[i], last_x),
                          t->type == TEX_1D || t->type == TEX_BUFFER ? 0 :
                          MIN(co->c[1]->u[i], last_y), buf), raw, c);
        for (int n = 0; n < 4; n++) {
            memcpy(&out[n].u[i], &c[n], 4);
        }
    }
    swizzle(x, t, raw, out);
}

/* Finds the descriptors, in what was loaded or by address ("bindless") */
static void descriptors(A6xxExec *x, const A6xxInstr *in, uint32_t *tex,
                        uint32_t *samp)
{
    MsmA6xxGfx *g = x->gfx;
    unsigned tex_num = in->tex, samp_num = in->samp;
    unsigned tex_base = in->desc_base, samp_base = in->desc_base;
    bool bindless = false;
    unsigned lane = 0;

    if (in->flags & A6XX_TEX_INDIRECT) {
        uint32_t a1;

        while (x->masked && !x->mask.u[lane] && lane < x->n - 1) {
            lane++;
        }
        a1 = x->reg[A6XX_REG_A1].u[lane];
        bindless = in->desc_mode != DESC_UNIFORM &&
                   in->desc_mode != DESC_NONUNIFORM;
        switch (in->desc_mode) {
        case DESC_BINDLESS_IMM:
            samp_num = extract32(in->samp, 0, 4);
            tex_num = extract32(in->samp, 4, 4);
            break;
        case DESC_BINDLESS_A1_IMM:
            samp_base = a1 & 7;
            tex_num = (a1 & 0xffff) >> 3;
            break;
        case DESC_BINDLESS_A1_UNIFORM:
        case DESC_BINDLESS_A1_NONUNIFORM:
            samp_base = a1 & 7;
            /* fall through */
        default:
            tex_num = a6xx_reg_get(x, in->samp, !bindless, false,
                                   &x->src[3])->u[lane];
            samp_num = a6xx_reg_get(x, in->samp + 1, !bindless, false,
                                    &x->src[3])->u[lane];
            break;
        }
    }
    if (bindless) {
        const unsigned size = A6XX_TEX_WORDS * 4;

        tex_base = MIN(tex_base, A6XX_NUM_BINDLESS - 1);
        samp_base = MIN(samp_base, A6XX_NUM_BINDLESS - 1);
        a6xx_read_bytes(g, a6xx_bindless_base(g, x->stage, tex_base) +
                           (uint64_t)tex_num * size, tex, size);
        a6xx_read_bytes(g, a6xx_bindless_base(g, x->stage, samp_base) +
                           (uint64_t)samp_num * size, samp,
                        A6XX_SAMP_WORDS * 4);
    } else {
        memcpy(tex, g->tex[x->stage][tex_num % A6XX_NUM_TEXTURES],
               A6XX_TEX_WORDS * 4);
        memcpy(samp, g->samp[x->stage][samp_num % A6XX_NUM_SAMPLERS],
               A6XX_SAMP_WORDS * 4);
    }
}

static void run_texture(A6xxExec *x, const A6xxInstr *in, const Coords *co,
                        const A6xxVec *extra)
{
    uint32_t tex[A6XX_TEX_WORDS], samp[A6XX_SAMP_WORDS];
    const A6xxTexture *t;
    A6xxSampler s;

    descriptors(x, in, tex, samp);
    t = texture_get(x->gfx, tex);
    switch (in->opc) {
    case A6XX_SAM:
    case A6XX_SAMB:
    case A6XX_SAML:
    case A6XX_GATHER4R:
    case A6XX_GATHER4G:
    case A6XX_GATHER4B:
    case A6XX_GATHER4A:
        s = sampler_get(x->gfx, samp);
        run_sample(x, in, t, &s, co, extra);
        break;
    case A6XX_ISAM:
    case A6XX_ISAML:
    case A6XX_ISAMM:
        run_fetch(x, in, t, co, extra);
        break;
    case A6XX_GETSIZE:
    case A6XX_GETINFO:
        for (unsigned i = 0; i < x->n; i++) {
            unsigned level = in->opc == A6XX_GETSIZE ? co->c[0]->u[i] % 16 : 0;

            x->tmp[0].u[i] = MAX(t->width >> level, 1);
            x->tmp[1].u[i] = MAX(t->height >> level, 1);
            x->tmp[2].u[i] = t->depth;
            x->tmp[3].u[i] = t->levels;
        }
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "%s: texture instruction %d\n",
                      TYPE_MSM_A6XX, in->opc);
        memset(x->tmp, 0, sizeof(x->tmp));
        break;
    }
}

void a6xx_texture_fetch(A6xxExec *x, const A6xxInstr *in, const A6xxVec *u,
                        const A6xxVec *v)
{
    Coords co QEMU_UNINITIALIZED;

    for (int i = 0; i < ARRAY_SIZE(co.c); i++) {
        co.c[i] = i ? v : u;
    }
    run_texture(x, in, &co, v);
}

void a6xx_texture_instr(A6xxExec *x, const A6xxInstr *in)
{
    bool whole = in->opc <= A6XX_ISAMM || in->opc == A6XX_GETSIZE;
    Coords co QEMU_UNINITIALIZED;
    A6xxVec buf QEMU_UNINITIALIZED;
    const A6xxVec *extra;

    if (in->opc == A6XX_DSX || in->opc == A6XX_DSY ||
        in->opc == A6XX_DSXPP || in->opc == A6XX_DSYPP) {
        unsigned step = in->opc == A6XX_DSX || in->opc == A6XX_DSXPP ? 1 : 2;

        coords_get(x, &in->src[0], 4, true, &co);
        for (unsigned c = 0; c < 4; c++) {
            for (unsigned i = 0; i < x->n && in->wrmask & BIT(c); i++) {
                unsigned from = i & ~step;

                x->tmp[c].f[i] = co.c[c]->f[from + step] - co.c[c]->f[from];
            }
        }
        return;
    }
    if (in->flags & (A6XX_TEX_OFFSET | A6XX_TEX_SHADOW)) {
        qemu_log_mask(LOG_UNIMP, "%s: texture instruction flags 0x%x\n",
                      TYPE_MSM_A6XX, in->flags);
    }
    coords_get(x, &in->src[0], ARRAY_SIZE(co.c), !whole, &co);
    extra = a6xx_reg_get(x, in->src[1].num, in->src[1].half, !whole, &buf);
    run_texture(x, in, &co, extra);
}

/*
 * Qualcomm Adreno 306 graphics processor: textures
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Not modelled: compressed and YUV formats, border colours, anisotropic
 * filtering and shadow comparison.
 */

#include "qemu/osdep.h"
#include <math.h>
#include "msm_a3xx_internal.h"
#include "qemu/bswap.h"
#include "qemu/log.h"

#define VS_TEX_OFFSET           0x2340
#define FS_TEX_OFFSET           0x2342

enum {
    TEX_1D, TEX_2D, TEX_CUBE, TEX_3D,
};

enum {
    WRAP_REPEAT, WRAP_CLAMP, WRAP_MIRROR, WRAP_BORDER, WRAP_MIRROR_CLAMP,
};

typedef struct A3xxSampler {
    bool mag_linear;
    bool min_linear;
    bool mip_linear;
    bool unnormalized;
    uint8_t wrap[3];
    float bias;
    float min_lod;
    float max_lod;
} A3xxSampler;

/* Bytes for each texel, or 0 if the format is not modelled */
static unsigned format_size(unsigned fmt)
{
    switch (fmt) {
    case 0x2c: case 0x2d: case 0x30: case 0x34: case 0x38: case 0x3c:
        return 1;
    case 0x04: case 0x05: case 0x07: case 0x09: case 0x2f: case 0x31:
    case 0x35: case 0x39: case 0x3d: case 0x40: case 0x44: case 0x48:
    case 0x4c: case 0x50:
        return 2;
    case 0x32: case 0x36: case 0x3a: case 0x3e:
        return 3;
    case 0x0a: case 0x0b: case 0x28: case 0x29: case 0x33: case 0x37:
    case 0x3b: case 0x3f: case 0x41: case 0x45: case 0x49: case 0x4d:
    case 0x51: case 0x54: case 0x58: case 0x5c: case 0x60: case 0x61:
        return 4;
    case 0x43: case 0x47: case 0x4b: case 0x4f: case 0x53: case 0x55:
    case 0x59: case 0x5d:
        return 8;
    case 0x57: case 0x5b: case 0x5f:
        return 16;
    }
    return 0;
}

static bool format_is_unorm8(unsigned fmt)
{
    return fmt == 0x04 || fmt == 0x05 || fmt == 0x07 || fmt == 0x2c ||
           fmt == 0x2d || fmt == 0x2f || (fmt >= 0x30 && fmt <= 0x33);
}

static const A3xxTexture *texture_get(A3xxExec *x, unsigned num)
{
    MsmA3xxGfx *g = x->gfx;
    uint32_t offset = a3xx_ctx(g, x->fragment ? FS_TEX_OFFSET : VS_TEX_OFFSET);
    unsigned at = (extract32(offset, 8, 8) + num) % A3XX_NUM_TEXTURES;
    A3xxTexture *t = &g->texture[at];
    const uint32_t *c = g->tex[at];
    uint32_t pitch, align, first;

    if (t->valid) {
        return t;
    }
    *t = (A3xxTexture) {
        .valid = true,
        .fmt = extract32(c[0], 22, 7),
        .type = extract32(c[0], 30, 2),
        .tile = extract32(c[0], 0, 2),
        .swap = extract32(c[2], 30, 2),
        .srgb = extract32(c[0], 2, 1),
        .levels = MIN(extract32(c[0], 16, 4) + 1, A3XX_MAX_LEVELS),
        .width = MAX(extract32(c[1], 14, 14), 1),
        .height = MAX(extract32(c[1], 0, 14), 1),
        .depth = extract32(c[3], 17, 11),
        .layer_size = extract32(c[3], 0, 17) << 12,
    };
    t->cpp = format_size(t->fmt);
    t->unorm8 = format_is_unorm8(t->fmt) && !t->srgb;
    for (int i = 0; i < 4; i++) {
        t->swiz[i] = extract32(c[0], 4 + i * 3, 3);
    }
    if (!t->cpp || t->tile > 1) {
        qemu_log_mask(LOG_UNIMP, "%s: texture format 0x%02x, layout %d\n",
                      TYPE_MSM_A3XX, t->fmt, t->tile);
    }
    pitch = extract32(c[2], 12, 18);
    align = 16u << extract32(c[1], 28, 4);
    first = extract32(offset, 16, 16) + extract32(c[2], 0, 9);
    for (unsigned l = 0; l < t->levels; l++) {
        t->pitch[l] = l ? ROUND_UP(pitch >> l, align) : pitch;
        t->addr[l] = g->mipaddr[(first + l) % A3XX_NUM_MIPADDRS];
    }
    return t;
}

static A3xxSampler sampler_get(A3xxExec *x, unsigned num)
{
    MsmA3xxGfx *g = x->gfx;
    uint32_t offset = a3xx_ctx(g, x->fragment ? FS_TEX_OFFSET : VS_TEX_OFFSET);
    const uint32_t *c = g->samp[(extract32(offset, 0, 8) + num) %
                                A3XX_NUM_TEXTURES];

    return (A3xxSampler) {
        .mag_linear = extract32(c[0], 2, 2),
        .min_linear = extract32(c[0], 4, 2),
        .mip_linear = extract32(c[0], 1, 1),
        .unnormalized = extract32(c[0], 31, 1),
        .wrap = {
            extract32(c[0], 6, 3), extract32(c[0], 9, 3),
            extract32(c[0], 12, 3),
        },
        .bias = sextract32(c[1], 0, 11) / 64.0f,
        .max_lod = extract32(c[1], 12, 10) / 64.0f,
        .min_lod = extract32(c[1], 22, 10) / 64.0f,
    };
}

/* Copies one texel; three-byte texels can cross the end of a page */
static const uint8_t *texel(MsmA3xxGfx *g, const A3xxTexture *t,
                            unsigned level, unsigned layer, uint32_t tx,
                            uint32_t ty, uint8_t *buf)
{
    uint32_t addr = t->addr[level] + layer * t->layer_size;

    if (t->tile) {
        /* Blocks of four by four; the pitch covers one row of blocks */
        addr += (ty >> 2) * t->pitch[level] +
                ((tx >> 2) * 16 + (ty & 3) * 4 + (tx & 3)) * t->cpp;
    } else {
        addr += ty * t->pitch[level] + tx * t->cpp;
    }
    if (likely(addr % A3XX_PAGE_SIZE + t->cpp <= A3XX_PAGE_SIZE)) {
        return a3xx_host(g, addr, false);
    }
    for (unsigned i = 0; i < t->cpp; i++) {
        buf[i] = *a3xx_host(g, addr + i, false);
    }
    return buf;
}

/* As red, green, blue and alpha from the lowest byte on */
static uint32_t texel_unorm8(const A3xxTexture *t, const uint8_t *p)
{
    uint32_t v, r, g, b, a = 0xff;

    switch (t->fmt) {
    case 0x33:
        v = ldl_le_p(p);
        switch (t->swap) {
        case 0:
            return v;
        case 1:
            return (v & 0xff00ff00) | (v >> 16 & 0xff) | (v & 0xff) << 16;
        case 2:
            return ror32(v, 8);
        default:
            return bswap32(v);
        }
    case 0x32:
        return t->swap & 1 ? p[2] | p[1] << 8 | p[0] << 16 | 0xff000000
                           : p[0] | p[1] << 8 | p[2] << 16 | 0xff000000;
    case 0x31:
        return p[0] | p[1] << 8 | 0xff000000;
    case 0x2f:
        return p[0] * 0x10001 | p[1] * 0x1000100u;
    case 0x30:
        return p[0] | 0xff000000;
    case 0x2c:
        /* Android draws black text with the bare texture: no colour */
        return (uint32_t)p[0] << 24;
    case 0x2d:
        return p[0] * 0x10101u | 0xff000000;
    case 0x04:
        v = lduw_le_p(p);
        r = extract32(v, 0, 5);
        g = extract32(v, 5, 6);
        b = extract32(v, 11, 5);
        r = r << 3 | r >> 2;
        g = g << 2 | g >> 4;
        b = b << 3 | b >> 2;
        break;
    case 0x05:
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
        r = extract32(v, 0, 4) * 0x11;
        g = extract32(v, 4, 4) * 0x11;
        b = extract32(v, 8, 4) * 0x11;
        a = extract32(v, 12, 4) * 0x11;
        break;
    }
    if (t->swap & 1) {
        return b | g << 8 | r << 16 | a << 24;
    }
    return r | g << 8 | b << 16 | a << 24;
}

/* Formats with numbers of one kind in 8, 16 or 32 bits, from 0x30 to 0x5f */
static void texel_plain(const A3xxTexture *t, const uint8_t *p, bool raw,
                        A3xxVec *out, unsigned lane)
{
    enum { UNORM, SNORM, UINT, SINT, FLOAT } kind;
    static const uint8_t kinds16[] = { FLOAT, UINT, SINT, UNORM, SNORM };
    static const uint8_t kinds32[] = { FLOAT, UINT, SINT };
    unsigned bytes, count = (t->fmt & 3) + 1;

    if (t->fmt < 0x40) {
        kind = extract32(t->fmt, 2, 2);
        bytes = 1;
    } else if (t->fmt < 0x54) {
        kind = kinds16[(t->fmt - 0x40) >> 2];
        bytes = 2;
    } else {
        kind = kinds32[(t->fmt - 0x54) >> 2];
        bytes = 4;
    }
    for (unsigned c = 0; c < count; c++) {
        uint32_t v = ldn_le_p(p + c * bytes, bytes);
        int32_t s = sextract32(v, 0, bytes * 8);

        switch (kind) {
        case UNORM:
            out[c].f[lane] = v / (float)MAKE_64BIT_MASK(0, bytes * 8);
            break;
        case SNORM:
            out[c].f[lane] = MAX(s / (float)MAKE_64BIT_MASK(0, bytes * 8 - 1),
                                 -1.0f);
            break;
        case FLOAT:
            if (bytes == 2) {
                out[c].f[lane] = a3xx_half_to_float(v);
            } else {
                out[c].u[lane] = v;
            }
            break;
        case UINT:
            if (raw) {
                out[c].u[lane] = v;
            } else {
                out[c].f[lane] = v;
            }
            break;
        case SINT:
            if (raw) {
                out[c].i[lane] = s;
            } else {
                out[c].f[lane] = s;
            }
            break;
        }
    }
}

static float srgb_to_linear(float v)
{
    return v <= 0.04045f ? v / 12.92f : powf((v + 0.055f) / 1.055f, 2.4f);
}

static void texel_float(const A3xxTexture *t, const uint8_t *p, bool raw,
                        A3xxVec *out, unsigned lane)
{
    uint32_t v;

    for (int c = 0; c < 3; c++) {
        out[c].f[lane] = 0;
    }
    out[3].f[lane] = 1;
    if (!t->cpp) {
        return;
    }
    if (format_is_unorm8(t->fmt)) {
        v = texel_unorm8(t, p);
        for (int c = 0; c < 4; c++) {
            out[c].f[lane] = extract32(v, c * 8, 8) / 255.0f;
            if (t->srgb && c < 3) {
                out[c].f[lane] = srgb_to_linear(out[c].f[lane]);
            }
        }
        return;
    }
    switch (t->fmt) {
    case 0x09:
        out[0].f[lane] = lduw_le_p(p) / 65535.0f;
        break;
    case 0x0a:
        out[0].f[lane] = (ldl_le_p(p) >> 8) / 16777215.0f;
        break;
    case 0x0b:
        out[0].u[lane] = ldl_le_p(p);
        break;
    case 0x28:
    case 0x29:
        v = ldl_le_p(p);
        for (int c = 0; c < 3; c++) {
            out[c].f[lane] = extract32(v, c * 10, 10) / 1023.0f;
        }
        out[3].f[lane] = extract32(v, 30, 2) / 3.0f;
        break;
    case 0x34 ... 0x5f:
        texel_plain(t, p, raw, out, lane);
        break;
    }
    if (t->swap == 1) {
        v = out[0].u[lane];
        out[0].u[lane] = out[2].u[lane];
        out[2].u[lane] = v;
    }
}

static uint32_t wrap(int32_t v, int32_t size, unsigned mode)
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
    }
    return v < 0 ? 0 : MIN(v, size - 1);
}

/* Far away coordinates must still fit an integer */
static float limit(float v)
{
    return v > -1e6f ? MIN(v, 1e6f) : -1e6f;
}

static void sample(MsmA3xxGfx *g, const A3xxTexture *t, const A3xxSampler *s,
                   unsigned level, unsigned layer, bool linear, float u,
                   float v, A3xxVec *out, unsigned lane)
{
    int32_t w = MAX(t->width >> level, 1);
    int32_t h = MAX(t->height >> level, 1);
    uint8_t buf[16];
    int32_t x0, y0;
    uint32_t xs[2], ys[2], fx, fy;

    if (!s->unnormalized) {
        u *= w;
        v *= h;
    }
    u = limit(u);
    v = limit(v);
    if (!linear) {
        const uint8_t *p = texel(g, t, level, layer,
                                 wrap(floorf(u), w, s->wrap[0]),
                                 wrap(floorf(v), h, s->wrap[1]), buf);

        if (t->unorm8) {
            uint32_t c = texel_unorm8(t, p);

            for (int i = 0; i < 4; i++) {
                out[i].f[lane] = extract32(c, i * 8, 8) * (1 / 255.0f);
            }
        } else {
            texel_float(t, p, false, out, lane);
        }
        return;
    }
    /* Positions between texels have a precision of 1/256 */
    x0 = lrintf(u * 256) - 128;
    y0 = lrintf(v * 256) - 128;
    fx = x0 & 0xff;
    fy = y0 & 0xff;
    xs[0] = wrap(x0 >> 8, w, s->wrap[0]);
    xs[1] = wrap((x0 >> 8) + 1, w, s->wrap[0]);
    ys[0] = wrap(y0 >> 8, h, s->wrap[1]);
    ys[1] = wrap((y0 >> 8) + 1, h, s->wrap[1]);

    if (likely(t->unorm8)) {
        uint64_t rb = 0, ga = 0;

        for (int i = 0; i < 4; i++) {
            uint32_t weight = (i & 1 ? fx : 256 - fx) *
                              (i & 2 ? fy : 256 - fy);
            uint32_t c;

            if (!weight) {
                continue;
            }
            c = texel_unorm8(t, texel(g, t, level, layer, xs[i & 1],
                                      ys[i >> 1], buf));
            rb += ((c & 0xff) | (uint64_t)(c & 0xff0000) << 16) * weight;
            ga += ((c >> 8 & 0xff) | (uint64_t)(c >> 24) << 32) * weight;
        }
        out[0].f[lane] = (int32_t)rb * (1 / (255.0f * 65536));
        out[1].f[lane] = (int32_t)ga * (1 / (255.0f * 65536));
        out[2].f[lane] = (int32_t)(rb >> 32) * (1 / (255.0f * 65536));
        out[3].f[lane] = (int32_t)(ga >> 32) * (1 / (255.0f * 65536));
    } else {
        float sum[4] = { };

        for (int i = 0; i < 4; i++) {
            float weight = (i & 1 ? fx : 256 - fx) * (i & 2 ? fy : 256 - fy) /
                           65536.0f;

            texel_float(t, texel(g, t, level, layer, xs[i & 1], ys[i >> 1],
                                 buf), false, out, lane);
            for (int c = 0; c < 4; c++) {
                sum[c] += out[c].f[lane] * weight;
            }
        }
        for (int c = 0; c < 4; c++) {
            out[c].f[lane] = sum[c];
        }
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

static void swizzle(A3xxExec *x, const A3xxTexture *t, bool raw,
                    const A3xxVec *in)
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

static const A3xxVec *coordinate(A3xxExec *x, const A3xxSrc *s, unsigned n)
{
    unsigned num = (s->num + n) & 0xff;

    return s->half ? &x->half[num] : &x->full[num];
}

static void run_sample(A3xxExec *x, const A3xxInstr *in, const A3xxTexture *t,
                       const A3xxSampler *s)
{
    const A3xxVec *cu = coordinate(x, &in->src[0], 0);
    const A3xxVec *cv = coordinate(x, &in->src[0], 1);
    bool cube = t->type == TEX_CUBE;
    unsigned third = 1 + (t->type != TEX_1D) + cube;
    const A3xxVec *cr = cube ? coordinate(x, &in->src[0], 2) : NULL;
    const A3xxVec *cl = in->flags & A3XX_TEX_ARRAY || t->type == TEX_3D ?
                        coordinate(x, &in->src[0], third) : NULL;
    const A3xxVec *cq = in->flags & A3XX_TEX_PROJ ?
                        coordinate(x, &in->src[0], third + !!cl) : NULL;
    const A3xxVec *extra = coordinate(x, &in->src[1], 0);
    /* Without mipmaps and with one filter the size on screen is no matter */
    bool need_lod = t->levels > 1 || s->mag_linear != s->min_linear;
    A3xxVec out[4] QEMU_UNINITIALIZED, u QEMU_UNINITIALIZED;
    A3xxVec v QEMU_UNINITIALIZED;
    uint8_t face[A3XX_LANES] = { };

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

        if (need_lod && x->fragment && in->opc != A3XX_SAML) {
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
            if (in->opc == A3XX_SAML) {
                l = extra->f[i];
            } else if (in->opc == A3XX_SAMB) {
                l += extra->f[i];
            }
            if (need_lod) {
                l = MIN(MAX(l + s->bias, s->min_lod), s->max_lod);
            }
            if (cl) {
                float max = MAX(t->depth, 1) - (t->type == TEX_3D);
                float n = t->type == TEX_3D ? cl->f[i] * t->depth :
                                              cl->f[i] + 0.5f;

                layer = n > 0 ? MIN(n, max) : 0;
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
    swizzle(x, t, false, out);
}

/* Reads single texels, at whole numbers */
static void run_fetch(A3xxExec *x, const A3xxInstr *in, const A3xxTexture *t)
{
    const A3xxVec *cu = coordinate(x, &in->src[0], 0);
    const A3xxVec *cv = coordinate(x, &in->src[0], 1);
    const A3xxVec *cl = coordinate(x, &in->src[1], 0);
    bool raw = in->type != A3XX_F16 && in->type != A3XX_F32;
    A3xxVec out[4] QEMU_UNINITIALIZED;

    for (unsigned i = 0; i < x->n; i++) {
        unsigned level = in->opc == A3XX_ISAML ? MIN(cl->u[i], t->levels - 1)
                                               : 0;
        uint32_t last_x = MAX(t->width >> level, 1) - 1;
        uint32_t last_y = MAX(t->height >> level, 1) - 1;
        uint8_t buf[16];

        if (x->masked && !x->mask.u[i]) {
            continue;
        }
        texel_float(t, texel(x->gfx, t, level, 0, MIN(cu->u[i], last_x),
                             t->type == TEX_1D ? 0 : MIN(cv->u[i], last_y),
                             buf), raw, out, i);
    }
    swizzle(x, t, raw, out);
}

void a3xx_texture_instr(A3xxExec *x, const A3xxInstr *in)
{
    const A3xxTexture *t;
    A3xxSampler s;

    if (in->opc == A3XX_DSX || in->opc == A3XX_DSY) {
        unsigned step = in->opc == A3XX_DSX ? 1 : 2;

        for (unsigned c = 0; c < 4; c++) {
            const A3xxVec *a = coordinate(x, &in->src[0], c);

            for (unsigned i = 0; i < x->n && in->wrmask & BIT(c); i++) {
                unsigned from = i & ~step;

                x->tmp[c].f[i] = a->f[from + step] - a->f[from];
            }
        }
        return;
    }
    if (in->flags & (A3XX_TEX_INDIRECT | A3XX_TEX_OFFSET | A3XX_TEX_SHADOW)) {
        qemu_log_mask(LOG_UNIMP, "%s: texture instruction flags 0x%x\n",
                      TYPE_MSM_A3XX, in->flags);
    }
    t = texture_get(x, in->tex);
    switch (in->opc) {
    case A3XX_SAM:
    case A3XX_SAMB:
    case A3XX_SAML:
        s = sampler_get(x, in->samp);
        run_sample(x, in, t, &s);
        break;
    case A3XX_ISAM:
    case A3XX_ISAML:
        run_fetch(x, in, t);
        break;
    case A3XX_GETSIZE:
        for (unsigned i = 0; i < x->n; i++) {
            unsigned level = coordinate(x, &in->src[0], 0)->u[i] % 16;

            x->tmp[0].u[i] = MAX(t->width >> level, 1);
            x->tmp[1].u[i] = MAX(t->height >> level, 1);
            x->tmp[2].u[i] = t->depth;
            x->tmp[3].u[i] = t->levels;
        }
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "%s: texture instruction %d\n",
                      TYPE_MSM_A3XX, in->opc);
        memset(x->tmp, 0, sizeof(x->tmp));
        break;
    }
}

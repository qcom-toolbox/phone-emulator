/*
 * Qualcomm Adreno 619 graphics processor: pictures in memory
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Compression (UBWC) is left out: pictures that have it are tiled like others
 * and what describes the compression is neither read nor written. That is
 * allowed, except that the display must do the same.
 *
 * Formats and tiles from the Freedreno project (a6xx_enums.xml and
 * fd6_tiled_memcpy.cc in Mesa).
 */

#include "qemu/osdep.h"
#include <math.h>
#include "msm_a6xx_internal.h"
#include "qemu/bswap.h"
#include "qemu/log.h"

#define PLAIN(kind, comps, bits) \
    { kind, (comps) * (bits) / 8, comps, { bits, bits, bits, bits } }
#define PACKED(kind, cpp, comps, r, g, b, a) \
    { kind, cpp, comps, { r, g, b, a } }

const A6xxFormat a6xx_formats[256] = {
    [0x02] = PLAIN(A6XX_UNORM, 1, 8),
    [0x03] = PLAIN(A6XX_UNORM, 1, 8),
    [0x04] = PLAIN(A6XX_SNORM, 1, 8),
    [0x05] = PLAIN(A6XX_UINT, 1, 8),
    [0x06] = PLAIN(A6XX_SINT, 1, 8),
    [0x08] = PACKED(A6XX_UNORM, 2, 4, 4, 4, 4, 4),
    [0x0a] = PACKED(A6XX_UNORM, 2, 4, 5, 5, 5, 1),
    [0x0c] = PACKED(A6XX_UNORM, 2, 4, 1, 5, 5, 5),
    [0x0e] = PACKED(A6XX_UNORM, 2, 3, 5, 6, 5, 0),
    [0x0f] = PLAIN(A6XX_UNORM, 2, 8),
    [0x10] = PLAIN(A6XX_SNORM, 2, 8),
    [0x11] = PLAIN(A6XX_UINT, 2, 8),
    [0x12] = PLAIN(A6XX_SINT, 2, 8),
    [0x13] = PLAIN(A6XX_UNORM, 2, 8),
    [0x15] = PLAIN(A6XX_UNORM, 1, 16),
    [0x16] = PLAIN(A6XX_SNORM, 1, 16),
    [0x17] = PLAIN(A6XX_FLOAT, 1, 16),
    [0x18] = PLAIN(A6XX_UINT, 1, 16),
    [0x19] = PLAIN(A6XX_SINT, 1, 16),
    [0x21] = PLAIN(A6XX_UNORM, 3, 8),
    [0x22] = PLAIN(A6XX_SNORM, 3, 8),
    [0x23] = PLAIN(A6XX_UINT, 3, 8),
    [0x24] = PLAIN(A6XX_SINT, 3, 8),
    [0x30] = PLAIN(A6XX_UNORM, 4, 8),
    [0x31] = PLAIN(A6XX_UNORM, 4, 8),
    [0x32] = PLAIN(A6XX_SNORM, 4, 8),
    [0x33] = PLAIN(A6XX_UINT, 4, 8),
    [0x34] = PLAIN(A6XX_SINT, 4, 8),
    [0x35] = PACKED(A6XX_FLOAT, 4, 3, 9, 9, 9, 0),
    [0x36] = PACKED(A6XX_UNORM, 4, 4, 10, 10, 10, 2),
    [0x37] = PACKED(A6XX_UNORM, 4, 4, 10, 10, 10, 2),
    [0x39] = PACKED(A6XX_SNORM, 4, 4, 10, 10, 10, 2),
    [0x3a] = PACKED(A6XX_UINT, 4, 4, 10, 10, 10, 2),
    [0x3b] = PACKED(A6XX_SINT, 4, 4, 10, 10, 10, 2),
    [0x42] = PACKED(A6XX_FLOAT, 4, 3, 11, 11, 10, 0),
    [0x43] = PLAIN(A6XX_UNORM, 2, 16),
    [0x44] = PLAIN(A6XX_SNORM, 2, 16),
    [0x45] = PLAIN(A6XX_FLOAT, 2, 16),
    [0x46] = PLAIN(A6XX_UINT, 2, 16),
    [0x47] = PLAIN(A6XX_SINT, 2, 16),
    [0x48] = PLAIN(A6XX_UNORM, 1, 32),
    [0x49] = PLAIN(A6XX_SNORM, 1, 32),
    [0x4a] = PLAIN(A6XX_FLOAT, 1, 32),
    [0x4b] = PLAIN(A6XX_UINT, 1, 32),
    [0x4c] = PLAIN(A6XX_SINT, 1, 32),
    [0x4d] = PLAIN(A6XX_FIXED, 1, 32),
    [0x58] = PLAIN(A6XX_UNORM, 3, 16),
    [0x59] = PLAIN(A6XX_SNORM, 3, 16),
    [0x5a] = PLAIN(A6XX_FLOAT, 3, 16),
    [0x5b] = PLAIN(A6XX_UINT, 3, 16),
    [0x5c] = PLAIN(A6XX_SINT, 3, 16),
    [0x60] = PLAIN(A6XX_UNORM, 4, 16),
    [0x61] = PLAIN(A6XX_SNORM, 4, 16),
    [0x62] = PLAIN(A6XX_FLOAT, 4, 16),
    [0x63] = PLAIN(A6XX_UINT, 4, 16),
    [0x64] = PLAIN(A6XX_SINT, 4, 16),
    [0x65] = PLAIN(A6XX_UNORM, 2, 32),
    [0x66] = PLAIN(A6XX_SNORM, 2, 32),
    [0x67] = PLAIN(A6XX_FLOAT, 2, 32),
    [0x68] = PLAIN(A6XX_UINT, 2, 32),
    [0x69] = PLAIN(A6XX_SINT, 2, 32),
    [0x6a] = PLAIN(A6XX_FIXED, 2, 32),
    [0x70] = PLAIN(A6XX_UNORM, 3, 32),
    [0x71] = PLAIN(A6XX_SNORM, 3, 32),
    [0x72] = PLAIN(A6XX_UINT, 3, 32),
    [0x73] = PLAIN(A6XX_SINT, 3, 32),
    [0x74] = PLAIN(A6XX_FLOAT, 3, 32),
    [0x75] = PLAIN(A6XX_FIXED, 3, 32),
    [0x80] = PLAIN(A6XX_UNORM, 4, 32),
    [0x81] = PLAIN(A6XX_SNORM, 4, 32),
    [0x82] = PLAIN(A6XX_FLOAT, 4, 32),
    [0x83] = PLAIN(A6XX_UINT, 4, 32),
    [0x84] = PLAIN(A6XX_SINT, 4, 32),
    [0x85] = PLAIN(A6XX_FIXED, 4, 32),
    [0x91] = PLAIN(A6XX_UNORM, 4, 8),
    [0x94] = PLAIN(A6XX_UNORM, 1, 8),
    [0x95] = PLAIN(A6XX_UNORM, 2, 8),
    [0xa0] = PACKED(A6XX_UNORM, 4, 1, 24, 0, 0, 0),
    [0xea] = PACKED(A6XX_UINT, 4, 1, 24, 0, 0, 0),
};

const uint8_t a6xx_swap_order[4][4] = {
    { 0, 1, 2, 3 }, { 2, 1, 0, 3 }, { 3, 0, 1, 2 }, { 3, 2, 1, 0 },
};

void a6xx_surface_init(A6xxSurface *s)
{
    s->cpp = a6xx_formats[s->fmt].cpp;
    if (s->tiled) {
        s->tiles = msm_tiles(s->pitch, s->cpp);
    }
}

void a6xx_read_bytes(MsmA6xxGfx *g, uint64_t addr, void *buf, uint32_t len)
{
    uint8_t *out = buf;

    while (len) {
        uint32_t part = MIN(len, A6XX_PAGE_SIZE - addr % A6XX_PAGE_SIZE);

        memcpy(out, a6xx_host(g, addr, false), part);
        out += part;
        addr += part;
        len -= part;
    }
}

void a6xx_write_bytes(MsmA6xxGfx *g, uint64_t addr, const void *buf,
                      uint32_t len)
{
    const uint8_t *in = buf;

    while (len) {
        uint32_t part = MIN(len, A6XX_PAGE_SIZE - addr % A6XX_PAGE_SIZE);

        memcpy(a6xx_host(g, addr, true), in, part);
        in += part;
        addr += part;
        len -= part;
    }
}

static float srgb_to_linear(float v)
{
    return v <= 0.04045f ? v / 12.92f : powf((v + 0.055f) / 1.055f, 2.4f);
}

static float linear_to_srgb(float v)
{
    return v <= 0.0031308f ? v * 12.92f : 1.055f * powf(v, 1 / 2.4f) - 0.055f;
}

/* Floats of 11 or 10 bits: like those of 16 without a sign */
static float small_to_float(uint32_t v, unsigned bits)
{
    return a6xx_half_to_float(v << (15 - bits));
}

static uint32_t float_to_small(float f, unsigned bits)
{
    return f > 0 ? a6xx_float_to_half(f) >> (15 - bits) : 0;
}

void a6xx_unpack(const A6xxSurface *s, const uint8_t *p, bool raw, float *out)
{
    const A6xxFormat *f = &a6xx_formats[s->fmt];
    const uint8_t *order = a6xx_swap_order[s->swap];
    union {
        float f[4];
        uint32_t u[4];
    } c = { };
    bool plain = f->bits[0] * f->comps == f->cpp * 8 && f->bits[0] >= 8;
    uint32_t packed = plain || !f->cpp ? 0 : ldn_le_p(p, f->cpp);

    if (raw) {
        c.u[3] = 1;
    } else {
        c.f[3] = 1;
    }
    if (!f->cpp) {
        memcpy(out, &c, sizeof(c));     /* Black instead of what is not known */
        return;
    }
    if (s->fmt == A6XX_FMT_9995) {
        float scale = ldexpf(1, (int)(packed >> 27) - 24);

        for (int i = 0; i < 3; i++) {
            c.f[i] = extract32(packed, i * 9, 9) * scale;
        }
        memcpy(out, &c, sizeof(c));
        return;
    }
    for (unsigned i = 0; i < f->comps; i++) {
        unsigned bits = f->bits[i];
        uint32_t v = plain ? ldn_le_p(p + i * bits / 8, bits / 8)
                           : extract32(packed, 0, bits);
        int32_t n = sextract32(v, 0, bits);
        unsigned to = f->comps >= 3 ? order[i] : i;

        packed >>= bits & 31;
        switch (f->kind) {
        case A6XX_UNORM:
            c.f[to] = v / (float)MAKE_64BIT_MASK(0, bits);
            break;
        case A6XX_SNORM:
            c.f[to] = MAX(n / (float)MAKE_64BIT_MASK(0, bits - 1), -1.0f);
            break;
        case A6XX_FLOAT:
            if (bits == 32) {
                c.u[to] = v;
            } else if (bits == 16) {
                c.f[to] = a6xx_half_to_float(v);
            } else {
                c.f[to] = small_to_float(v, bits);
            }
            break;
        case A6XX_FIXED:
            c.f[to] = n / 65536.0f;
            break;
        case A6XX_UINT:
            if (raw) {
                c.u[to] = v;
            } else {
                c.f[to] = v;
            }
            break;
        case A6XX_SINT:
            if (raw) {
                c.u[to] = n;
            } else {
                c.f[to] = n;
            }
            break;
        }
    }
    if (s->srgb) {
        for (int i = 0; i < 3; i++) {
            c.f[i] = srgb_to_linear(c.f[i]);
        }
    }
    switch (s->fmt) {
    case A6XX_FMT_A8:
        c.f[3] = c.f[0];
        c.f[0] = 0;
        break;
    case A6XX_FMT_L8A8:
        c.f[3] = c.f[1];
        c.f[1] = c.f[2] = c.f[0];
        break;
    case A6XX_FMT_RGBX8:
        c.f[3] = 1;
        break;
    }
    memcpy(out, &c, sizeof(c));
}

/* Whole numbers are in "in" as such, not as floats */
void a6xx_pack(const A6xxSurface *s, uint8_t *p, const float *in)
{
    const A6xxFormat *f = &a6xx_formats[s->fmt];
    const uint8_t *order = a6xx_swap_order[s->swap];
    bool plain = f->bits[0] * f->comps == f->cpp * 8 && f->bits[0] >= 8;
    uint32_t packed = 0;
    unsigned at = 0;

    if (!f->cpp || s->fmt == A6XX_FMT_9995) {
        qemu_log_mask(LOG_UNIMP, "%s: colour format 0x%02x\n", TYPE_MSM_A6XX,
                      s->fmt);
        return;
    }
    for (unsigned i = 0; i < f->comps; i++) {
        unsigned bits = f->bits[i];
        unsigned from = s->fmt == A6XX_FMT_A8 ? 3 :
                        f->comps >= 3 ? order[i] : i;
        double max = MAKE_64BIT_MASK(0, bits);
        float c = in[from];
        uint32_t v;

        switch (f->kind) {
        case A6XX_UNORM:
            if (s->srgb && from < 3 && c > 0) {
                c = linear_to_srgb(MIN(c, 1.0f));
            }
            v = c > 0 ? MIN(c, 1.0f) * max + 0.5 : 0;
            break;
        case A6XX_SNORM:
            v = (int32_t)lrint(MIN(MAX(c, -1.0f), 1.0f) * (max - 1) / 2);
            break;
        case A6XX_FLOAT:
            if (bits == 16) {
                v = a6xx_float_to_half(c);
                break;
            } else if (bits < 16) {
                v = float_to_small(c, bits);
                break;
            }
            /* fall through */
        default:
            memcpy(&v, &in[from], 4);
            break;
        }
        if (plain) {
            stn_le_p(p + i * bits / 8, bits / 8, v);
        } else {
            packed |= (v & (uint32_t)max) << at;
            at += bits;
        }
    }
    if (!plain) {
        stn_le_p(p, f->cpp, packed);
    }
}

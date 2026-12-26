/*
 * Qualcomm Adreno 306 graphics processor: shader interpreter
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Runs the instructions that the driver's own compiler made, on many vertices
 * or fragments at once. Their encoding is from the Freedreno project's
 * documentation (ir3 in Mesa).
 *
 * The synchronization flags and the pauses in the code have no effect: every
 * result is there before the next instruction. The repetitions of one
 * instruction are different. They read all their sources before the first of
 * them writes, and compiled code relies on that.
 */

#include "qemu/osdep.h"
#include <math.h>
#include "msm_a3xx_internal.h"
#include "qemu/host-utils.h"
#include "qemu/log.h"

/* A shader that runs longer than this does not end */
#define MAX_STEPS               200000

enum {
    OPC_NOP, OPC_BR, OPC_JUMP, OPC_CALL, OPC_RET, OPC_KILL, OPC_END,
};

/* cat2 */
enum {
    ADD_F, MIN_F, MAX_F, MUL_F, SIGN_F, CMPS_F, ABSNEG_F, CMPV_F,
    FLOOR_F = 9, CEIL_F, RNDNE_F, RNDAZ_F, TRUNC_F,
    ADD_U = 16, ADD_S, SUB_U, SUB_S, CMPS_U, CMPS_S, MIN_U, MIN_S, MAX_U,
    MAX_S, ABSNEG_S,
    AND_B = 28, OR_B, NOT_B, XOR_B,
    CMPV_U = 33, CMPV_S,
    MUL_U = 48, MUL_S, MULL_U, BFREV_B, CLZ_S, CLZ_B, SHL_B, SHR_B, ASHR_B,
    BARY_F, MGEN_B, GETBIT_B, SETRM, CBITS_B,
};

/* cat3 */
enum {
    MAD_U16, MADSH_U16, MAD_S16, MADSH_M16, MAD_U24, MAD_S24, MAD_F16,
    MAD_F32, SEL_B16, SEL_B32, SEL_S16, SEL_S32, SEL_F16, SEL_F32, SAD_S16,
    SAD_S32,
};

/* cat4 */
enum {
    RCP, RSQ, LOG2, EXP2, SIN, COS, SQRT,
};

#define FOR_VECS(j)     for (unsigned j = 0; j < x->n / A3XX_VEC_LANES; j++)
#define FOR_LANES(i)    for (unsigned i = 0; i < x->n; i++)
#define SELECT(m, a, b) (((a) & (m)) | ((b) & ~(m)))

/* Numbers that float instructions can name directly */
static const float float_table[] = {
    0.0f, 0.5f, 1.0f, 2.0f, 2.7182818f, 3.1415927f, 0.31830989f, 0.69314718f,
    1.4426950f, 0.30103f, 3.3219281f, 4.0f,
};

static uint32_t float_bits(float f)
{
    union {
        float f;
        uint32_t u;
    } v = { .f = f };

    return v.u;
}

static A3xxSrc decode_src16(uint32_t v, bool half, bool repeat)
{
    A3xxSrc s = {
        .half = half, .repeat = repeat,
        .neg = extract32(v, 14, 1), .abs = extract32(v, 15, 1),
    };

    switch (extract32(v, 11, 3)) {
    case 0:
        s.kind = A3XX_SRC_REG;
        s.num = extract32(v, 0, 8);
        break;
    case 1:
        s.kind = v & BIT(10) ? A3XX_SRC_REL_CONST : A3XX_SRC_REL_REG;
        s.num = sextract32(v, 0, 10);
        break;
    case 2:
    case 6:
        s.kind = A3XX_SRC_CONST;
        s.num = extract32(v, 0, 11);
        break;
    case 5:
        s.kind = A3XX_SRC_IMMEDIATE;
        s.num = float_bits(float_table[MIN(extract32(v, 0, 10),
                                           ARRAY_SIZE(float_table) - 1)]);
        break;
    default:
        s.kind = A3XX_SRC_IMMEDIATE;
        s.num = sextract32(v, 0, 11);
        break;
    }
    return s;
}

static A3xxSrc decode_src13(uint32_t v, bool half, bool repeat, bool neg)
{
    A3xxSrc s = { .half = half, .repeat = repeat, .neg = neg };

    if (v & BIT(12)) {
        s.kind = A3XX_SRC_CONST;
        s.num = extract32(v, 0, 11);
    } else if (v & BIT(11)) {
        s.kind = v & BIT(10) ? A3XX_SRC_REL_CONST : A3XX_SRC_REL_REG;
        s.num = sextract32(v, 0, 10);
    } else {
        s.kind = A3XX_SRC_REG;
        s.num = extract32(v, 0, 8);
    }
    return s;
}

static bool type_is_half(unsigned type)
{
    return type != A3XX_F32 && type != A3XX_U32 && type != A3XX_S32;
}

static void decode(A3xxInstr *in, uint32_t lo, uint32_t hi)
{
    static const uint16_t cat3_full =
        BIT(MADSH_U16) | BIT(MADSH_M16) | BIT(MAD_U24) | BIT(MAD_S24) |
        BIT(MAD_F32) | BIT(SEL_B32) | BIT(SEL_S32) | BIT(SEL_F32) |
        BIT(SAD_S32);
    bool half;

    *in = (A3xxInstr) {
        .cat = extract32(hi, 29, 3),
        .repeat = extract32(hi, 8, 2),
        .dst = extract32(hi, 0, 8),
        .sat = extract32(hi, 10, 1),
    };
    switch (in->cat) {
    case 0:
        in->opc = extract32(hi, 23, 4);
        in->cond = extract32(hi, 5, 3);
        in->target = lo;
        in->inv[0] = extract32(hi, 20, 1);
        in->comp[0] = extract32(hi, 21, 2);
        in->inv[1] = extract32(hi, 13, 1);
        in->comp[1] = extract32(hi, 14, 2);
        break;
    case 1:
        in->opc = extract32(hi, 25, 2);
        in->sat = false;
        in->type = extract32(hi, 14, 3);
        in->src_type = extract32(hi, 18, 3);
        in->dst_half = type_is_half(in->type);
        in->dst_rel = extract32(hi, 17, 1);
        half = type_is_half(in->src_type);
        switch (extract32(hi, 21, 2)) {
        case 0:
            in->src[0] = decode_src16(lo & 0xfff, half, extract32(hi, 11, 1));
            break;
        case 1:
            in->src[0] = (A3xxSrc) {
                .kind = A3XX_SRC_CONST, .half = half,
                .repeat = extract32(hi, 11, 1), .num = extract32(lo, 0, 11),
            };
            break;
        default:
            in->src[0] = (A3xxSrc) {
                .kind = A3XX_SRC_IMMEDIATE, .half = half,
                .num = in->src_type == A3XX_F16 ?
                       float_bits(a3xx_half_to_float(lo)) : lo,
            };
            break;
        }
        break;
    case 2:
        in->opc = extract32(hi, 21, 6);
        in->cond = extract32(hi, 16, 3);
        half = !extract32(hi, 20, 1);
        in->dst_half = half ^ extract32(hi, 14, 1);
        in->src[0] = decode_src16(lo, half, extract32(hi, 11, 1));
        in->src[1] = decode_src16(lo >> 16, half, extract32(hi, 19, 1));
        break;
    case 3:
        in->opc = extract32(hi, 23, 4);
        half = !(cat3_full & BIT(in->opc));
        in->dst_half = half ^ extract32(hi, 14, 1);
        in->src[0] = decode_src13(lo, half, extract32(hi, 11, 1),
                                  extract32(lo, 14, 1));
        in->src[1] = (A3xxSrc) {
            .kind = A3XX_SRC_REG, .half = half,
            .repeat = extract32(lo, 15, 1), .neg = extract32(lo, 30, 1),
            .num = extract32(hi, 15, 8),
        };
        in->src[2] = decode_src13(lo >> 16, half, extract32(lo, 29, 1),
                                  extract32(lo, 31, 1));
        break;
    case 4:
        in->opc = extract32(hi, 21, 6);
        half = !extract32(hi, 20, 1);
        in->dst_half = half ^ extract32(hi, 14, 1);
        in->src[0] = decode_src16(lo, half, extract32(hi, 11, 1));
        break;
    case 5:
        in->opc = extract32(hi, 22, 5);
        in->repeat = 0;
        in->sat = false;
        half = !(lo & 1);
        in->type = extract32(hi, 12, 3);
        in->dst_half = type_is_half(in->type);
        in->wrmask = extract32(hi, 8, 4);
        in->flags = extract32(hi, 16, 6);
        in->src[0] = (A3xxSrc) {
            .kind = A3XX_SRC_REG, .half = half, .num = extract32(lo, 1, 8),
        };
        in->src[1] = (A3xxSrc) {
            .kind = A3XX_SRC_REG, .half = half, .num = extract32(lo, 9, 8),
        };
        in->samp = extract32(lo, 21, 4);
        in->tex = extract32(lo, 25, 7);
        break;
    }
}

const A3xxShader *a3xx_shader_get(MsmA3xxGfx *g, bool fragment, uint32_t addr,
                                  uint32_t count)
{
    A3xxShader *sh = &g->shader[fragment][addr / 32 % A3XX_NUM_SHADERS];
    uint32_t words = MIN(count, 4096) * 2;
    bool same = sh->code && sh->addr == addr && sh->words == words;
    g_autofree uint32_t *code = g_new(uint32_t, words + 1);

    for (uint32_t i = 0; i < words;) {
        const uint8_t *p = a3xx_host(g, addr + i * 4, false);
        uint32_t part = MIN(words - i, (A3XX_PAGE_SIZE -
                                        (addr + i * 4) % A3XX_PAGE_SIZE) / 4);

        for (uint32_t j = 0; j < part; j++) {
            code[i + j] = ldl_le_p(p + j * 4);
        }
        i += part;
    }
    if (same && !memcmp(code, sh->code, words * 4)) {
        return sh;
    }
    g_free(sh->code);
    g_free(sh->instr);
    sh->code = g_steal_pointer(&code);
    sh->addr = addr;
    sh->words = words;
    sh->count = words / 2;
    sh->instr = g_new(A3xxInstr, sh->count + 1);
    sh->kills = false;
    for (uint32_t i = 0; i < sh->count; i++) {
        decode(&sh->instr[i], sh->code[i * 2], sh->code[i * 2 + 1]);
        sh->kills |= !sh->instr[i].cat && sh->instr[i].opc == OPC_KILL;
    }
    /* Code that runs over its end stops there */
    sh->instr[sh->count] = (A3xxInstr) { .opc = OPC_END };
    return sh;
}

void a3xx_shader_cleanup(MsmA3xxGfx *g)
{
    for (unsigned i = 0; i < A3XX_NUM_SHADERS; i++) {
        for (int n = 0; n < 2; n++) {
            g_free(g->shader[n][i].code);
            g_free(g->shader[n][i].instr);
        }
    }
}

/* The address and predicate registers exist once, not for each precision */
static A3xxVec *reg(A3xxExec *x, unsigned num, bool half)
{
    num &= 0xff;
    return half || num >= A3XX_REG_A0 ? &x->half[num] : &x->full[num];
}

typedef enum Interp {
    AS_FLOAT, AS_INT, AS_BITS,
} Interp;

static const A3xxVec *fetch(A3xxExec *x, const A3xxSrc *s, unsigned rpt,
                            unsigned slot, Interp interp)
{
    A3xxVec *t = &x->src[slot];
    const A3xxVec *v = t;
    int32_t num = s->num + (s->repeat ? rpt : 0);
    uint32_t val;

    switch (s->kind) {
    case A3XX_SRC_REG:
        v = reg(x, num, s->half);
        break;
    case A3XX_SRC_CONST:
    case A3XX_SRC_IMMEDIATE:
        val = s->kind == A3XX_SRC_CONST ?
              x->consts[num % A3XX_NUM_CONSTS] : s->num;
        if (s->half && s->kind == A3XX_SRC_CONST && interp == AS_FLOAT) {
            val = a3xx_round_half((A3xxU32) { val })[0];
        }
        FOR_VECS(j) {
            t->vu[j] = (A3xxU32) { val, val, val, val };
        }
        break;
    default:
        FOR_LANES(i) {
            int32_t at = num + (int16_t)x->half[A3XX_REG_A0].i[i];

            if (s->kind == A3XX_SRC_REL_CONST) {
                t->u[i] = x->consts[(uint32_t)at % A3XX_NUM_CONSTS];
            } else {
                t->u[i] = reg(x, at, s->half)->u[i];
            }
        }
        break;
    }
    if (!s->neg && !s->abs) {
        return v;
    }
    if (interp == AS_FLOAT) {
        uint32_t keep = s->abs ? 0x7fffffff : 0xffffffff;
        uint32_t flip = s->neg ? 0x80000000 : 0;

        FOR_VECS(j) {
            t->vu[j] = (v->vu[j] & keep) ^ flip;
        }
    } else if (interp == AS_INT) {
        FOR_LANES(i) {
            int32_t n = s->half ? (int16_t)v->i[i] : v->i[i];

            if (s->abs && n < 0) {
                n = -(uint32_t)n;
            }
            t->i[i] = s->neg ? -(uint32_t)n : n;
        }
    } else {
        FOR_VECS(j) {
            t->vu[j] = ~v->vu[j];
        }
    }
    return v == t ? v : t;
}

static void store(A3xxExec *x, A3xxVec *d, const A3xxVec *v)
{
    if (x->masked) {
        FOR_VECS(j) {
            d->vu[j] = SELECT(x->mask.vu[j], v->vu[j], d->vu[j]);
        }
    } else {
        FOR_VECS(j) {
            d->vu[j] = v->vu[j];
        }
    }
}

static void write_result(A3xxExec *x, const A3xxInstr *in, unsigned rpt,
                         const A3xxVec *v)
{
    if (!in->dst_rel) {
        store(x, reg(x, in->dst + rpt, in->dst_half), v);
        return;
    }
    FOR_LANES(i) {
        if (!x->masked || x->mask.u[i]) {
            int32_t at = sextract32(in->dst, 0, 8) + rpt +
                         (int16_t)x->half[A3XX_REG_A0].i[i];

            reg(x, at, in->dst_half)->u[i] = v->u[i];
        }
    }
}

static void saturate(A3xxExec *x, A3xxVec *d)
{
    const A3xxF32 one = { 1, 1, 1, 1 };

    FOR_VECS(j) {
        A3xxU32 above = (A3xxU32)(d->vf[j] > one);

        /* Also turns "not a number" into zero */
        d->vu[j] &= (A3xxU32)(d->vf[j] > 0.0f);
        d->vu[j] = SELECT(above, (A3xxU32)one, d->vu[j]);
    }
}

static void round_half(A3xxExec *x, A3xxVec *d)
{
    FOR_VECS(j) {
        d->vu[j] = a3xx_round_half(d->vu[j]);
    }
}

static int64_t to_integer(float f, int64_t min, int64_t max)
{
    if (isnan(f)) {
        return 0;
    }
    return f <= min ? min : f >= max ? max : (int64_t)f;
}

static void run_cat1(A3xxExec *x, const A3xxInstr *in)
{
    static const int64_t min[] = {
        [A3XX_U16] = 0, [A3XX_U32] = 0, [A3XX_S16] = INT16_MIN,
        [A3XX_S32] = INT32_MIN, [A3XX_U8] = 0, [A3XX_S8] = INT8_MIN,
    };
    static const int64_t max[] = {
        [A3XX_U16] = UINT16_MAX, [A3XX_U32] = UINT32_MAX,
        [A3XX_S16] = INT16_MAX, [A3XX_S32] = INT32_MAX,
        [A3XX_U8] = UINT8_MAX, [A3XX_S8] = INT8_MAX,
    };
    bool from_float = in->src_type == A3XX_F16 || in->src_type == A3XX_F32;
    bool to_float = in->type == A3XX_F16 || in->type == A3XX_F32;
    /* Without a conversion the bits go through, whatever they stand for */
    bool copy = in->src_type == in->type ||
                (!from_float && !to_float && in->src[0].half == in->dst_half &&
                 in->src_type != A3XX_U8 && in->src_type != A3XX_S8 &&
                 in->type != A3XX_U8 && in->type != A3XX_S8);

    if (in->opc) {
        qemu_log_mask(LOG_UNIMP, "%s: conversion instruction %d\n",
                      TYPE_MSM_A3XX, in->opc);
        return;
    }
    for (unsigned r = 0; r <= in->repeat; r++) {
        const A3xxVec *a = fetch(x, &in->src[0], r, 0,
                                 from_float ? AS_FLOAT : AS_BITS);
        A3xxVec *d = &x->tmp[r];

        if (copy || (from_float && to_float)) {
            FOR_VECS(j) {
                d->vu[j] = a->vu[j];
            }
            if (!copy && in->type == A3XX_F16) {
                round_half(x, d);
            }
            continue;
        }
        FOR_LANES(i) {
            int64_t n;

            switch (in->src_type) {
            case A3XX_F16:
            case A3XX_F32:
                n = to_integer(a->f[i], min[in->type], max[in->type]);
                break;
            case A3XX_U16:
                n = (uint16_t)a->u[i];
                break;
            case A3XX_S16:
                n = (int16_t)a->u[i];
                break;
            case A3XX_U8:
                n = (uint8_t)a->u[i];
                break;
            case A3XX_S8:
                n = (int8_t)a->u[i];
                break;
            case A3XX_S32:
                n = a->i[i];
                break;
            default:
                n = a->u[i];
                break;
            }
            if (to_float) {
                d->f[i] = n;
            } else {
                d->u[i] = in->type == A3XX_U8 ? (uint8_t)n : n;
            }
        }
        if (in->type == A3XX_F16) {
            round_half(x, d);
        }
    }
    for (unsigned r = 0; r <= in->repeat; r++) {
        write_result(x, in, r, &x->tmp[r]);
    }
}

#define COMPARE(field) do { \
        FOR_VECS(j) { \
            A3xxU32 m; \
            \
            switch (in->cond) { \
            case 0: \
                m = (A3xxU32)(a->field[j] < b->field[j]); \
                break; \
            case 1: \
                m = (A3xxU32)(a->field[j] <= b->field[j]); \
                break; \
            case 2: \
                m = (A3xxU32)(a->field[j] > b->field[j]); \
                break; \
            case 3: \
                m = (A3xxU32)(a->field[j] >= b->field[j]); \
                break; \
            case 4: \
                m = (A3xxU32)(a->field[j] == b->field[j]); \
                break; \
            default: \
                m = (A3xxU32)(a->field[j] != b->field[j]); \
                break; \
            } \
            d->vu[j] = m; \
        } \
    } while (0)

static Interp cat2_interp(unsigned opc)
{
    if (opc < ADD_U || opc == BARY_F) {
        return AS_FLOAT;
    }
    return (opc >= AND_B && opc <= XOR_B) ? AS_BITS : AS_INT;
}

/* Half registers may hold anything above their sixteen bits */
static const A3xxVec *narrow(A3xxExec *x, const A3xxInstr *in, unsigned slot,
                             const A3xxVec *v, bool is_signed)
{
    A3xxVec *t = &x->src[slot];

    if (!in->src[slot].half) {
        return v;
    }
    FOR_VECS(j) {
        t->vi[j] = is_signed ? (v->vi[j] << 16) >> 16 :
                               (A3xxS32)(v->vu[j] & 0xffff);
    }
    return t;
}

static void run_cat2(A3xxExec *x, const A3xxInstr *in)
{
    Interp interp = cat2_interp(in->opc);

    for (unsigned r = 0; r <= in->repeat; r++) {
        const A3xxVec *a, *b;
        A3xxVec *d = &x->tmp[r];

        a = fetch(x, &in->src[0], r, 0, in->opc == BARY_F ? AS_INT : interp);
        b = fetch(x, &in->src[1], r, 1, interp);
        if (interp == AS_INT) {
            bool is_signed = in->opc == CMPS_S || in->opc == MIN_S ||
                             in->opc == MAX_S || in->opc == CMPV_S ||
                             in->opc == MUL_S || in->opc == ASHR_B ||
                             in->opc == CLZ_S;

            a = narrow(x, in, 0, a, is_signed);
            b = narrow(x, in, 1, b, is_signed);
        }
        switch (in->opc) {
        case ADD_F:
            FOR_VECS(j) {
                d->vf[j] = a->vf[j] + b->vf[j];
            }
            break;
        case MUL_F:
            FOR_VECS(j) {
                d->vf[j] = a->vf[j] * b->vf[j];
            }
            break;
        case MIN_F:
        case MAX_F:
            FOR_VECS(j) {
                A3xxU32 m = (A3xxU32)(in->opc == MIN_F ?
                                      a->vf[j] < b->vf[j] :
                                      a->vf[j] > b->vf[j]);

                /* The other one if one is not a number */
                m |= (A3xxU32)(b->vf[j] != b->vf[j]);
                d->vu[j] = SELECT(m, a->vu[j], b->vu[j]);
            }
            break;
        case SIGN_F:
            FOR_LANES(i) {
                d->f[i] = (a->f[i] > 0) - (a->f[i] < 0);
            }
            break;
        case CMPS_F:
        case CMPV_F:
            COMPARE(vf);
            break;
        case CMPS_U:
        case CMPV_U:
            COMPARE(vu);
            break;
        case CMPS_S:
        case CMPV_S:
            COMPARE(vi);
            break;
        case ABSNEG_F:
        case ABSNEG_S:
        case SETRM:
            FOR_VECS(j) {
                d->vu[j] = a->vu[j];
            }
            break;
        case FLOOR_F:
            FOR_LANES(i) {
                d->f[i] = floorf(a->f[i]);
            }
            break;
        case CEIL_F:
            FOR_LANES(i) {
                d->f[i] = ceilf(a->f[i]);
            }
            break;
        case RNDNE_F:
            FOR_LANES(i) {
                d->f[i] = rintf(a->f[i]);
            }
            break;
        case RNDAZ_F:
            FOR_LANES(i) {
                d->f[i] = roundf(a->f[i]);
            }
            break;
        case TRUNC_F:
            FOR_LANES(i) {
                d->f[i] = truncf(a->f[i]);
            }
            break;
        case ADD_U:
        case ADD_S:
            FOR_VECS(j) {
                d->vu[j] = a->vu[j] + b->vu[j];
            }
            break;
        case SUB_U:
        case SUB_S:
            FOR_VECS(j) {
                d->vu[j] = a->vu[j] - b->vu[j];
            }
            break;
        case MIN_U:
        case MAX_U:
            FOR_VECS(j) {
                A3xxU32 m = (A3xxU32)(a->vu[j] < b->vu[j]);

                m = in->opc == MIN_U ? m : ~m;
                d->vu[j] = SELECT(m, a->vu[j], b->vu[j]);
            }
            break;
        case MIN_S:
        case MAX_S:
            FOR_VECS(j) {
                A3xxU32 m = (A3xxU32)(a->vi[j] < b->vi[j]);

                m = in->opc == MIN_S ? m : ~m;
                d->vu[j] = SELECT(m, a->vu[j], b->vu[j]);
            }
            break;
        case AND_B:
            FOR_VECS(j) {
                d->vu[j] = a->vu[j] & b->vu[j];
            }
            break;
        case OR_B:
            FOR_VECS(j) {
                d->vu[j] = a->vu[j] | b->vu[j];
            }
            break;
        case NOT_B:
            FOR_VECS(j) {
                d->vu[j] = ~a->vu[j];
            }
            break;
        case XOR_B:
            FOR_VECS(j) {
                d->vu[j] = a->vu[j] ^ b->vu[j];
            }
            break;
        case MUL_U:
            FOR_VECS(j) {
                d->vu[j] = (a->vu[j] & 0xffffff) * (b->vu[j] & 0xffffff);
            }
            break;
        case MUL_S:
            FOR_LANES(i) {
                d->u[i] = (uint32_t)sextract32(a->u[i], 0, 24) *
                          (uint32_t)sextract32(b->u[i], 0, 24);
            }
            break;
        case MULL_U:
            FOR_VECS(j) {
                d->vu[j] = (a->vu[j] & 0xffff) * (b->vu[j] & 0xffff);
            }
            break;
        case BFREV_B:
            FOR_LANES(i) {
                d->u[i] = revbit32(a->u[i]) >> (in->src[0].half ? 16 : 0);
            }
            break;
        case CLZ_S:
        case CLZ_B:
            FOR_LANES(i) {
                uint32_t v = a->u[i];

                if (in->opc == CLZ_S && (int32_t)v < 0) {
                    v = ~v;
                }
                d->u[i] = v ? clz32(v) - (in->src[0].half ? 16 : 0)
                            : UINT32_MAX;
            }
            break;
        case SHL_B:
            FOR_VECS(j) {
                d->vu[j] = a->vu[j] << (b->vu[j] & 31);
            }
            break;
        case SHR_B:
            FOR_VECS(j) {
                d->vu[j] = a->vu[j] >> (b->vu[j] & 31);
            }
            break;
        case ASHR_B:
            FOR_VECS(j) {
                d->vi[j] = a->vi[j] >> (b->vi[j] & 31);
            }
            break;
        case BARY_F: {
            /* The second source names the first of two registers */
            const A3xxSrc js = {
                .kind = A3XX_SRC_REG, .half = in->src[1].half,
                .num = in->src[1].num + 1,
            };
            const A3xxVec *vj = fetch(x, &js, 0, 2, AS_FLOAT);

            if (in->src[0].kind == A3XX_SRC_IMMEDIATE) {
                unsigned v = (in->src[0].num + (in->src[0].repeat ? r : 0)) %
                             A3XX_NUM_VARYINGS;

                FOR_VECS(j) {
                    d->vf[j] = x->var[0][v] + b->vf[j] * x->var[1][v] +
                               vj->vf[j] * x->var[2][v];
                }
            } else {
                FOR_LANES(i) {
                    unsigned v = a->u[i] % A3XX_NUM_VARYINGS;

                    d->f[i] = x->var[0][v] + b->f[i] * x->var[1][v] +
                              vj->f[i] * x->var[2][v];
                }
            }
            break;
        }
        case MGEN_B:
            FOR_LANES(i) {
                d->u[i] = ((1u << (a->u[i] & 31)) - 1) << (b->u[i] & 31);
            }
            break;
        case GETBIT_B:
            FOR_LANES(i) {
                d->u[i] = a->u[i] >> (b->u[i] & 31) & 1;
            }
            break;
        case CBITS_B:
            FOR_LANES(i) {
                d->u[i] = ctpop32(a->u[i]);
            }
            break;
        default:
            qemu_log_mask(LOG_UNIMP, "%s: cat2 instruction %d\n",
                          TYPE_MSM_A3XX, in->opc);
            return;
        }
        switch (in->opc) {
        case CMPS_F:
        case CMPS_U:
        case CMPS_S:
            /* One for true; the "v" forms set every bit instead */
            FOR_VECS(j) {
                d->vu[j] &= 1;
            }
            break;
        case CMPV_F:
        case CMPV_U:
        case CMPV_S:
            break;
        default:
            if (interp == AS_FLOAT) {
                if (in->sat) {
                    saturate(x, d);
                }
                if (in->dst_half) {
                    round_half(x, d);
                }
            }
            break;
        }
    }
    for (unsigned r = 0; r <= in->repeat; r++) {
        write_result(x, in, r, &x->tmp[r]);
    }
}

static void run_cat3(A3xxExec *x, const A3xxInstr *in)
{
    bool is_float = in->opc == MAD_F16 || in->opc == MAD_F32 ||
                    in->opc == SEL_F16 || in->opc == SEL_F32;
    bool is_bits = in->opc == SEL_B16 || in->opc == SEL_B32;
    Interp interp = is_float ? AS_FLOAT : is_bits ? AS_BITS : AS_INT;

    for (unsigned r = 0; r <= in->repeat; r++) {
        const A3xxVec *a = fetch(x, &in->src[0], r, 0, interp);
        const A3xxVec *b = fetch(x, &in->src[1], r, 1, interp);
        const A3xxVec *c = fetch(x, &in->src[2], r, 2, interp);
        A3xxVec *d = &x->tmp[r];

        switch (in->opc) {
        case MAD_F16:
        case MAD_F32:
            FOR_VECS(j) {
                d->vf[j] = a->vf[j] * b->vf[j] + c->vf[j];
            }
            break;
        case MAD_U16:
        case MAD_S16:
            FOR_VECS(j) {
                d->vu[j] = (a->vu[j] & 0xffff) * (b->vu[j] & 0xffff) +
                           c->vu[j];
            }
            if (in->dst_half) {
                FOR_VECS(j) {
                    d->vu[j] &= 0xffff;
                }
            }
            break;
        case MADSH_U16:
        case MADSH_M16:
            FOR_VECS(j) {
                d->vu[j] = (((a->vu[j] >> 16) * (b->vu[j] & 0xffff)) << 16) +
                           c->vu[j];
            }
            break;
        case MAD_U24:
            FOR_VECS(j) {
                d->vu[j] = (a->vu[j] & 0xffffff) * (b->vu[j] & 0xffffff) +
                           c->vu[j];
            }
            break;
        case MAD_S24:
            FOR_LANES(i) {
                d->u[i] = (uint32_t)sextract32(a->u[i], 0, 24) *
                          (uint32_t)sextract32(b->u[i], 0, 24) + c->u[i];
            }
            break;
        case SEL_B16:
        case SEL_B32:
            FOR_VECS(j) {
                A3xxU32 m = (A3xxU32)(b->vu[j] != 0);

                d->vu[j] = SELECT(m, a->vu[j], c->vu[j]);
            }
            break;
        case SEL_S16:
        case SEL_S32:
            FOR_VECS(j) {
                A3xxS32 v = in->src[1].half ? b->vi[j] << 16 : b->vi[j];
                A3xxU32 m = (A3xxU32)(v >= 0);

                d->vu[j] = SELECT(m, a->vu[j], c->vu[j]);
            }
            break;
        case SEL_F16:
        case SEL_F32:
            FOR_VECS(j) {
                A3xxU32 m = (A3xxU32)(b->vf[j] >= 0.0f);

                d->vu[j] = SELECT(m, a->vu[j], c->vu[j]);
            }
            break;
        default:
            FOR_LANES(i) {
                d->i[i] = ABS(a->i[i] - b->i[i]) + c->i[i];
            }
            break;
        }
        if (is_float) {
            if (in->sat) {
                saturate(x, d);
            }
            if (in->dst_half) {
                round_half(x, d);
            }
        }
    }
    for (unsigned r = 0; r <= in->repeat; r++) {
        write_result(x, in, r, &x->tmp[r]);
    }
}

static void run_cat4(A3xxExec *x, const A3xxInstr *in)
{
    for (unsigned r = 0; r <= in->repeat; r++) {
        const A3xxVec *a = fetch(x, &in->src[0], r, 0, AS_FLOAT);
        A3xxVec *d = &x->tmp[r];

        switch (in->opc) {
        case RCP:
            FOR_VECS(j) {
                d->vf[j] = 1.0f / a->vf[j];
            }
            break;
        case RSQ:
            FOR_LANES(i) {
                d->f[i] = 1.0f / sqrtf(a->f[i]);
            }
            break;
        case LOG2:
            FOR_LANES(i) {
                d->f[i] = log2f(a->f[i]);
            }
            break;
        case EXP2:
            FOR_LANES(i) {
                d->f[i] = exp2f(a->f[i]);
            }
            break;
        case SIN:
            FOR_LANES(i) {
                d->f[i] = sinf(a->f[i]);
            }
            break;
        case COS:
            FOR_LANES(i) {
                d->f[i] = cosf(a->f[i]);
            }
            break;
        case SQRT:
            FOR_LANES(i) {
                d->f[i] = sqrtf(a->f[i]);
            }
            break;
        default:
            qemu_log_mask(LOG_UNIMP, "%s: cat4 instruction %d\n",
                          TYPE_MSM_A3XX, in->opc);
            return;
        }
        if (in->sat) {
            saturate(x, d);
        }
        if (in->dst_half) {
            round_half(x, d);
        }
    }
    for (unsigned r = 0; r <= in->repeat; r++) {
        write_result(x, in, r, &x->tmp[r]);
    }
}

static void run_cat5(A3xxExec *x, const A3xxInstr *in)
{
    a3xx_texture_instr(x, in);
    for (unsigned c = 0; c < 4; c++) {
        if (in->wrmask & BIT(c)) {
            if (in->type == A3XX_F16) {
                round_half(x, &x->tmp[c]);
            }
            write_result(x, in, c, &x->tmp[c]);
        }
    }
}

/* Whether the condition of a branch or kill holds in a lane */
static bool predicate(A3xxExec *x, const A3xxInstr *in, unsigned lane)
{
    bool a = !!x->half[A3XX_REG_P0 + in->comp[0]].u[lane] ^ in->inv[0];
    bool b = !!x->half[A3XX_REG_P0 + in->comp[1]].u[lane] ^ in->inv[1];

    if (in->opc == OPC_BR && in->cond == 1) {
        return a || b;
    }
    if (in->opc == OPC_BR && in->cond == 2) {
        return a && b;
    }
    return a;
}

/* Picks the lanes that are furthest behind; returns false at the end */
static bool schedule(A3xxExec *x, uint32_t *pc)
{
    uint32_t next = UINT32_MAX;
    bool all = true;

    FOR_LANES(i) {
        next = MIN(next, x->pc[i]);
    }
    if (next == UINT32_MAX) {
        return false;
    }
    FOR_LANES(i) {
        x->mask.u[i] = x->pc[i] == next ? UINT32_MAX : 0;
        all &= x->pc[i] == next;
    }
    x->masked = !all;
    *pc = next;
    return true;
}

static void continue_at(A3xxExec *x, uint32_t pc)
{
    FOR_LANES(i) {
        if (!x->masked || x->mask.u[i]) {
            x->pc[i] = pc;
        }
    }
}

void a3xx_shader_run(A3xxExec *x, const A3xxShader *sh)
{
    uint32_t pc = 0;

    x->masked = false;
    for (unsigned steps = 0; steps < MAX_STEPS; steps++) {
        const A3xxInstr *in = &sh->instr[MIN(pc, sh->count)];

        switch (in->cat) {
        case 0:
            switch (in->opc) {
            case OPC_END:
                if (!x->masked) {
                    return;
                }
                continue_at(x, UINT32_MAX);
                if (!schedule(x, &pc)) {
                    return;
                }
                continue;
            case OPC_KILL:
                FOR_LANES(i) {
                    if ((!x->masked || x->mask.u[i]) && predicate(x, in, i)) {
                        x->killed.u[i] = UINT32_MAX;
                    }
                }
                break;
            case OPC_JUMP:
            case OPC_BR: {
                unsigned taken = 0, active = 0;

                if (in->opc == OPC_BR && in->cond > 2) {
                    qemu_log_mask(LOG_UNIMP, "%s: branch type %d\n",
                                  TYPE_MSM_A3XX, in->cond);
                }
                if (in->opc == OPC_JUMP && !x->masked) {
                    pc += in->target;
                    continue;
                }
                FOR_LANES(i) {
                    if (!x->masked || x->mask.u[i]) {
                        bool t = in->opc == OPC_JUMP || predicate(x, in, i);

                        x->pc[i] = pc + (t ? in->target : 1);
                        taken += t;
                        active++;
                    }
                }
                if (!x->masked && (!taken || taken == active)) {
                    pc += taken ? in->target : 1;
                } else if (!schedule(x, &pc)) {
                    return;
                }
                continue;
            }
            case OPC_NOP:
                break;
            default:
                qemu_log_mask(LOG_UNIMP, "%s: flow instruction %d\n",
                              TYPE_MSM_A3XX, in->opc);
                break;
            }
            break;
        case 1:
            run_cat1(x, in);
            break;
        case 2:
            run_cat2(x, in);
            break;
        case 3:
            run_cat3(x, in);
            break;
        case 4:
            run_cat4(x, in);
            break;
        case 5:
            run_cat5(x, in);
            break;
        default:
            qemu_log_mask(LOG_UNIMP, "%s: cat%d instruction\n", TYPE_MSM_A3XX,
                          in->cat);
            break;
        }
        pc++;
        if (x->masked) {
            continue_at(x, pc);
            if (!schedule(x, &pc)) {
                return;
            }
        }
    }
    qemu_log_mask(LOG_GUEST_ERROR, "%s: shader does not end\n", TYPE_MSM_A3XX);
}

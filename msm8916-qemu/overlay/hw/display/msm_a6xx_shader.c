/*
 * Qualcomm Adreno 619 graphics processor: shader interpreter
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
 *
 * Half registers are the two halves of full ones ("merged"), or a file of
 * their own if the driver asks for that. Between instructions floats of half
 * precision are kept as such; inside they are in single precision.
 */

#include "qemu/osdep.h"
#include <math.h>
#include "msm_a6xx_internal.h"
#include "qemu/host-utils.h"
#include "qemu/log.h"

/* A shader that runs longer than this does not end */
#define MAX_STEPS               200000

enum {
    OPC_NOP, OPC_BR, OPC_JUMP, OPC_CALL, OPC_RET, OPC_KILL, OPC_END,
    OPC_EMIT, OPC_CUT, OPC_CHMASK, OPC_CHSH, OPC_FLOW_REV,
    /* With bit 49 of the encoding */
    OPC_BKT = 16, OPC_GETLAST = 20, OPC_GETONE = 21, OPC_SHPS = 23,
    OPC_SHPE = 24, OPC_PREDT = 29, OPC_PREDF, OPC_PREDE,
};

/* Kinds of branches */
enum {
    BR, BR_OR, BR_AND, BR_CONST, BR_ANY, BR_ALL, BR_X,
};

/* cat2 */
enum {
    ADD_F, MIN_F, MAX_F, MUL_F, SIGN_F, CMPS_F, ABSNEG_F, CMPV_F,
    FLOOR_F = 9, CEIL_F, RNDNE_F, RNDAZ_F, TRUNC_F,
    ADD_U = 16, ADD_S, SUB_U, SUB_S, CMPS_U, CMPS_S, MIN_U, MIN_S, MAX_U,
    MAX_S, ABSNEG_S,
    AND_B = 28, OR_B, NOT_B, XOR_B,
    CMPV_U = 33, CMPV_S,
    MUL_F_MUL2 = 35, ADD_F_MUL2, MUL_F_DIV2, ADD_F_DIV2,
    MUL_U = 48, MUL_S, MULL_U, BFREV_B, CLZ_S, CLZ_B, SHL_B, SHR_B, ASHR_B,
    BARY_F, MGEN_B, GETBIT_B, SETRM, CBITS_B,
};

/* cat3 */
enum {
    MAD_U16, MADSH_U16, MAD_S16, MADSH_M16, MAD_U24, MAD_S24, MAD_F16,
    MAD_F32, SEL_B16, SEL_B32, SEL_S16, SEL_S32, SEL_F16, SEL_F32, SAD_S16,
    SAD_S32,
    /* With bit 13 of the encoding */
    MAD_F16_MUL2 = 20, MAD_F32_MUL2, MAD_F16_DIV2, MAD_F32_DIV2,
    SHRM, SHLM, SHRG, SHLG, ANDG, DPACC, WMM,
};

/* cat4 */
enum {
    RCP, RSQ, LOG2, EXP2, SIN, COS, SQRT, HRSQ = 9, HLOG2, HEXP2,
};

/* cat6: those of this generation, and the older ones after them */
enum {
    LDIB = 6, RESBASE = 12, RESINFO = 15, STIB = 29, LDC = 30,
    GETSPID = 36, GETWID, GETFIBERID,
    OLD = 64, LDG = OLD, LDL, LDP, STG, STL, STP, LDLW = OLD + 10, STLW,
    STC = OLD + 28, STSC, LDLV = OLD + 31,
};

#define FOR_VECS(j)     for (unsigned j = 0; j < x->n / A6XX_VEC_LANES; j++)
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

static A6xxSrc decode_src16(uint32_t v, bool half, bool repeat)
{
    A6xxSrc s = {
        .half = half, .repeat = repeat,
        .neg = extract32(v, 14, 1), .abs = extract32(v, 15, 1),
    };

    switch (extract32(v, 11, 3)) {
    case 0:
        s.kind = A6XX_SRC_REG;
        s.num = extract32(v, 0, 8);
        break;
    case 1:
        s.kind = v & BIT(10) ? A6XX_SRC_REL_CONST : A6XX_SRC_REL_REG;
        s.num = sextract32(v, 0, 10);
        break;
    case 2:
    case 6:
        s.kind = A6XX_SRC_CONST;
        s.num = extract32(v, 0, 11);
        break;
    case 5:
        s.kind = A6XX_SRC_IMMEDIATE;
        s.num = float_bits(float_table[MIN(extract32(v, 0, 10),
                                           ARRAY_SIZE(float_table) - 1)]);
        break;
    default:
        s.kind = A6XX_SRC_IMMEDIATE;
        s.num = sextract32(v, 0, 11);
        break;
    }
    return s;
}

static A6xxSrc decode_src13(uint32_t v, bool half, bool repeat, bool neg)
{
    A6xxSrc s = { .half = half, .repeat = repeat, .neg = neg };

    if (v & BIT(12)) {
        s.kind = A6XX_SRC_CONST;
        s.num = extract32(v, 0, 11);
    } else if (v & BIT(11)) {
        s.kind = v & BIT(10) ? A6XX_SRC_REL_CONST : A6XX_SRC_REL_REG;
        s.num = sextract32(v, 0, 10);
    } else if (extract32(v, 8, 3) == 7) {
        s.kind = A6XX_SRC_IMMEDIATE;
        s.num = float_bits(float_table[MIN(extract32(v, 0, 4),
                                           ARRAY_SIZE(float_table) - 1)]);
    } else if (extract32(v, 8, 3) == 6) {
        s.kind = A6XX_SRC_IMMEDIATE;
        s.num = sextract32(v, 0, 8);
    } else {
        s.kind = A6XX_SRC_REG;
        s.num = extract32(v, 0, 8);
    }
    return s;
}

static bool type_is_half(unsigned type)
{
    return type != A6XX_F32 && type != A6XX_U32 && type != A6XX_S32;
}

static void decode(A6xxInstr *in, uint32_t lo, uint32_t hi)
{
    static const uint32_t cat3_full =
        BIT(MAD_F32_MUL2) | BIT(MAD_F32_DIV2) | BIT(DPACC) |
        BIT(MADSH_U16) | BIT(MADSH_M16) | BIT(MAD_U24) | BIT(MAD_S24) |
        BIT(MAD_F32) | BIT(SEL_B32) | BIT(SEL_S32) | BIT(SEL_F32) |
        BIT(SAD_S32);
    bool half;

    *in = (A6xxInstr) {
        .cat = extract32(hi, 29, 3),
        .repeat = extract32(hi, 8, 2),
        .dst = extract32(hi, 0, 8),
        .sat = extract32(hi, 10, 1),
        .lo = lo, .hi = hi,
    };
    switch (in->cat) {
    case 0:
        in->opc = extract32(hi, 23, 4) | extract32(hi, 17, 1) << 4;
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
        if (in->opc) {
            in->src[0].half = half;
            break;
        }
        switch (extract32(hi, 21, 2)) {
        case 0:
            in->src[0] = decode_src16(lo & 0xfff, half, extract32(hi, 11, 1));
            break;
        case 1:
            in->src[0] = (A6xxSrc) {
                .kind = A6XX_SRC_CONST, .half = half,
                .repeat = extract32(hi, 11, 1), .num = extract32(lo, 0, 11),
            };
            break;
        default:
            in->src[0] = (A6xxSrc) {
                .kind = A6XX_SRC_IMMEDIATE, .half = half,
                .num = in->src_type == A6XX_F16 ?
                       float_bits(a6xx_half_to_float(lo)) : lo,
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
        in->opc = extract32(hi, 23, 4) | extract32(lo, 13, 1) << 4;
        half = !(cat3_full & BIT(in->opc));
        if ((in->opc >= SHRM && in->opc <= ANDG) || in->opc == WMM) {
            half = !extract32(hi, 10, 1);
            in->sat = false;
        }
        in->dst_half = half ^ extract32(hi, 14, 1);
        in->src[0] = decode_src13(lo, half, extract32(hi, 11, 1),
                                  extract32(lo, 14, 1));
        in->src[1] = (A6xxSrc) {
            .kind = A6XX_SRC_REG, .half = half,
            .repeat = extract32(lo, 15, 1), .neg = extract32(lo, 30, 1),
            .num = extract32(hi, 15, 8),
        };
        in->src[2] = decode_src13(lo >> 16, half, extract32(lo, 29, 1),
                                  extract32(lo, 31, 1));
        if (in->opc >= SHRM) {
            /* These have numbers in the place of constants */
            for (int i = 0; i < 3; i += 2) {
                if (in->src[i].kind == A6XX_SRC_CONST) {
                    in->src[i].kind = A6XX_SRC_IMMEDIATE;
                    in->src[i].num = extract32(lo, i * 8, 12);
                }
            }
        }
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
        in->src[0] = (A6xxSrc) {
            .kind = A6XX_SRC_REG, .half = half, .num = extract32(lo, 1, 8),
        };
        in->src[1] = (A6xxSrc) {
            .kind = A6XX_SRC_REG, .half = half, .num = extract32(lo, 9, 8),
        };
        if (in->flags & A6XX_TEX_INDIRECT) {
            in->desc_mode = extract32(lo, 29, 3);
            in->desc_base = extract32(hi, 15, 1) | extract32(lo, 19, 2) << 1;
            in->samp = extract32(lo, 21, 8);
        } else {
            in->samp = extract32(lo, 21, 4);
            in->tex = extract32(lo, 25, 7);
        }
        break;
    case 6:
        in->opc = extract32(hi, 22, 5);
        in->type = extract32(hi, 17, 3);
        in->dst_half = type_is_half(in->type);
        in->repeat = 0;
        in->sat = false;
        /* Loads and stores of memory have the same number as the new ones */
        in->opc = !in->opc && extract32(hi, 21, 1) ? extract32(lo, 14, 6)
                                                   : in->opc + OLD;
        if (in->opc == LDC) {
            in->dst_half = false;
        }
        break;
    }
}

/* Blocks with a condition end at the next instruction of their kind */
static void link_blocks(A6xxShader *sh)
{
    uint32_t end = sh->count;

    for (uint32_t i = sh->count; i-- > 0;) {
        A6xxInstr *in = &sh->instr[i];

        if (in->cat || in->opc < OPC_PREDT) {
            continue;
        }
        in->target = end - i;
        end = i;
    }
}

const A6xxShader *a6xx_shader_get(MsmA6xxGfx *g, unsigned stage, uint64_t addr,
                                  uint32_t count, bool merged)
{
    A6xxShader *sh = &g->shader[stage][addr / 128 % A6XX_NUM_SHADERS];
    uint32_t words = MIN(count, 8192) * 2;
    bool same = sh->code && sh->addr == addr && sh->words == words;
    g_autofree uint32_t *code = g_new(uint32_t, words + 1);

    a6xx_read_bytes(g, addr, code, words * 4);
    for (uint32_t i = 0; i < words; i++) {
        code[i] = le32_to_cpu(code[i]);
    }
    sh->merged = merged;
    if (same && !memcmp(code, sh->code, words * 4)) {
        return sh;
    }
    g_free(sh->code);
    g_free(sh->instr);
    sh->code = g_steal_pointer(&code);
    sh->addr = addr;
    sh->words = words;
    sh->count = words / 2;
    sh->instr = g_new(A6xxInstr, sh->count + 1);
    sh->kills = false;
    for (uint32_t i = 0; i < sh->count; i++) {
        decode(&sh->instr[i], sh->code[i * 2], sh->code[i * 2 + 1]);
        sh->kills |= !sh->instr[i].cat && sh->instr[i].opc == OPC_KILL;
    }
    /* Code that runs over its end stops there */
    sh->instr[sh->count] = (A6xxInstr) { .opc = OPC_END };
    link_blocks(sh);
    return sh;
}

void a6xx_shader_cleanup(MsmA6xxGfx *g)
{
    for (unsigned i = 0; i < A6XX_NUM_SHADERS; i++) {
        for (int n = 0; n < A6XX_STAGES; n++) {
            g_free(g->shader[n][i].code);
            g_free(g->shader[n][i].instr);
        }
    }
}

/*
 * The register that has a component: for a half one that with it in "shift"
 * and the 15 bits above. Special registers exist once for both precisions.
 */
static A6xxVec *reg(A6xxExec *x, unsigned num, bool half, unsigned *shift)
{
    num &= 0xff;
    *shift = 0;
    if (!half || num >= A6XX_REG_SHARED + 32) {
        return &x->reg[num];
    }
    *shift = num % 2 * 16;
    if (num >= A6XX_REG_SHARED) {
        return &x->reg[A6XX_REG_SHARED + (num - A6XX_REG_SHARED) / 2];
    }
    return x->merged ? &x->reg[num / 2] : &x->low[num / 2];
}

static bool is_special(unsigned num)
{
    return (num & 0xff) >= A6XX_REG_SHARED + 32;
}

const A6xxVec *a6xx_reg_get(A6xxExec *x, unsigned num, bool half, bool is_float,
                            A6xxVec *buf)
{
    unsigned shift;
    const A6xxVec *v = reg(x, num, half, &shift);

    if (!half || is_special(num)) {
        return v;
    }
    if (is_float) {
        FOR_VECS(j) {
            buf->vf[j] = a6xx_from_half(v->vu[j] >> shift & 0xffff);
        }
    } else {
        FOR_VECS(j) {
            buf->vu[j] = v->vu[j] >> shift & 0xffff;
        }
    }
    return buf;
}

void a6xx_reg_set(A6xxExec *x, unsigned num, bool half, bool is_float,
                  const A6xxVec *v)
{
    unsigned shift;
    A6xxVec *d = reg(x, num, half, &shift);
    A6xxU32 keep;

    if (!half || is_special(num)) {
        if (x->masked) {
            FOR_VECS(j) {
                d->vu[j] = SELECT(x->mask.vu[j], v->vu[j], d->vu[j]);
            }
        } else {
            memcpy(d, v, x->n * 4);
        }
        return;
    }
    keep = (A6xxU32) { } + (0xffff0000u >> shift);
    FOR_VECS(j) {
        A6xxU32 b = is_float ? a6xx_to_half(v->vf[j]) : v->vu[j] & 0xffff;

        b = b << shift | (d->vu[j] & keep);
        d->vu[j] = x->masked ? SELECT(x->mask.vu[j], b, d->vu[j]) : b;
    }
}

typedef enum Interp {
    AS_FLOAT, AS_INT, AS_BITS,
} Interp;

static const A6xxVec *fetch(A6xxExec *x, const A6xxSrc *s, unsigned rpt,
                            unsigned slot, Interp interp)
{
    A6xxVec *t = &x->src[slot];
    const A6xxVec *v = t;
    int32_t num = s->num + (s->repeat ? rpt : 0);
    uint32_t val;

    switch (s->kind) {
    case A6XX_SRC_REG:
        v = a6xx_reg_get(x, num, s->half, interp == AS_FLOAT, t);
        break;
    case A6XX_SRC_CONST:
    case A6XX_SRC_IMMEDIATE:
        val = s->kind == A6XX_SRC_CONST ?
              x->consts[num % A6XX_NUM_CONSTS] : s->num;
        /* Constants have 32 bits also where an instruction wants 16 */
        if (s->half && s->kind == A6XX_SRC_CONST && interp == AS_FLOAT) {
            A6xxF32 f = (A6xxF32)(A6xxU32) { val };

            val = ((A6xxU32)a6xx_from_half(a6xx_to_half(f)))[0];
        }
        FOR_VECS(j) {
            t->vu[j] = (A6xxU32) { val, val, val, val };
        }
        break;
    default:
        FOR_LANES(i) {
            int32_t at = num + (int16_t)x->reg[A6XX_REG_A0].i[i];
            unsigned shift;

            if (s->kind == A6XX_SRC_REL_CONST) {
                t->u[i] = x->consts[(uint32_t)at % A6XX_NUM_CONSTS];
                continue;
            }
            t->u[i] = reg(x, at, s->half, &shift)->u[i] >> shift;
            if (s->half) {
                t->u[i] &= 0xffff;
                if (interp == AS_FLOAT) {
                    t->f[i] = a6xx_half_to_float(t->u[i]);
                }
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

static void write_result(A6xxExec *x, const A6xxInstr *in, unsigned rpt,
                         const A6xxVec *v, bool is_float)
{
    if (!in->dst_rel) {
        a6xx_reg_set(x, in->dst + rpt, in->dst_half, is_float, v);
        return;
    }
    FOR_LANES(i) {
        if (!x->masked || x->mask.u[i]) {
            int32_t at = sextract32(in->dst, 0, 8) + rpt +
                         (int16_t)x->reg[A6XX_REG_A0].i[i];
            unsigned shift;
            A6xxVec *d = reg(x, at, in->dst_half, &shift);

            if (in->dst_half) {
                d->u[i] = deposit32(d->u[i], shift, 16,
                                    is_float ? a6xx_float_to_half(v->f[i])
                                             : v->u[i]);
            } else {
                d->u[i] = v->u[i];
            }
        }
    }
}

static void saturate(A6xxExec *x, A6xxVec *d)
{
    const A6xxF32 one = { 1, 1, 1, 1 };

    FOR_VECS(j) {
        A6xxU32 above = (A6xxU32)(d->vf[j] > one);

        /* Also turns "not a number" into zero */
        d->vu[j] &= (A6xxU32)(d->vf[j] > 0.0f);
        d->vu[j] = SELECT(above, (A6xxU32)one, d->vu[j]);
    }
}

static int64_t to_integer(float f, int64_t min, int64_t max)
{
    if (isnan(f)) {
        return 0;
    }
    return f <= min ? min : f >= max ? max : (int64_t)f;
}

/* Copies with several sources or destinations, all of them registers */
static void run_cat1_multi(A6xxExec *x, const A6xxInstr *in)
{
    unsigned kind = extract32(in->hi, 8, 2);
    unsigned from[4], to[4], n = 4;
    uint32_t lo = in->lo;

    if (in->opc != 2 || in->src_type != in->type) {
        qemu_log_mask(LOG_UNIMP, "%s: cat1 instruction %d, %d\n",
                      TYPE_MSM_A6XX, in->opc, kind);
        return;
    }
    for (int i = 0; i < 4; i++) {
        from[i] = extract32(lo, i * 8, 8);
        to[i] = in->dst + i;
    }
    if (kind == 0) {
        n = 2;
        to[1] = from[2];
    } else if (kind == 2) {
        for (int i = 1; i < 4; i++) {
            to[i] = from[i];
            from[i] = from[0] + i;
        }
    }
    for (unsigned i = 0; i < n; i++) {
        const A6xxVec *v = a6xx_reg_get(x, from[i], in->src[0].half, false,
                                        &x->tmp[i]);

        if (v != &x->tmp[i]) {
            memcpy(&x->tmp[i], v, x->n * 4);
        }
    }
    for (unsigned i = 0; i < n; i++) {
        a6xx_reg_set(x, to[i], in->dst_half, false, &x->tmp[i]);
    }
}

static void run_cat1(A6xxExec *x, const A6xxInstr *in)
{
    static const int64_t min[] = {
        [A6XX_U16] = 0, [A6XX_U32] = 0, [A6XX_S16] = INT16_MIN,
        [A6XX_S32] = INT32_MIN, [A6XX_U8] = 0, [A6XX_S8] = INT8_MIN,
    };
    static const int64_t max[] = {
        [A6XX_U16] = UINT16_MAX, [A6XX_U32] = UINT32_MAX,
        [A6XX_S16] = INT16_MAX, [A6XX_S32] = INT32_MAX,
        [A6XX_U8] = UINT8_MAX, [A6XX_S8] = INT8_MAX,
    };
    bool from_float = in->src_type == A6XX_F16 || in->src_type == A6XX_F32;
    bool to_float = in->type == A6XX_F16 || in->type == A6XX_F32;
    /* Without a conversion the bits go through, whatever they stand for */
    bool copy = in->src_type == in->type ||
                (!from_float && !to_float && in->src[0].half == in->dst_half &&
                 in->src_type != A6XX_U8 && in->src_type != A6XX_S8 &&
                 in->type != A6XX_U8 && in->type != A6XX_S8);

    if (in->opc) {
        run_cat1_multi(x, in);
        return;
    }
    for (unsigned r = 0; r <= in->repeat; r++) {
        const A6xxVec *a = fetch(x, &in->src[0], r, 0,
                                 from_float ? AS_FLOAT : AS_BITS);
        A6xxVec *d = &x->tmp[r];

        if (copy || (from_float && to_float)) {
            FOR_VECS(j) {
                d->vu[j] = a->vu[j];
            }
            continue;
        }
        FOR_LANES(i) {
            int64_t n;

            switch (in->src_type) {
            case A6XX_F16:
            case A6XX_F32:
                n = to_integer(a->f[i], min[in->type], max[in->type]);
                break;
            case A6XX_U16:
                n = (uint16_t)a->u[i];
                break;
            case A6XX_S16:
                n = (int16_t)a->u[i];
                break;
            case A6XX_U8:
                n = (uint8_t)a->u[i];
                break;
            case A6XX_S8:
                n = (int8_t)a->u[i];
                break;
            case A6XX_S32:
                n = a->i[i];
                break;
            default:
                n = a->u[i];
                break;
            }
            if (to_float) {
                d->f[i] = n;
            } else {
                d->u[i] = in->type == A6XX_U8 ? (uint8_t)n : n;
            }
        }
    }
    for (unsigned r = 0; r <= in->repeat; r++) {
        write_result(x, in, r, &x->tmp[r], to_float);
    }
}

#define COMPARE(field) do { \
        FOR_VECS(j) { \
            A6xxU32 m; \
            \
            switch (in->cond) { \
            case 0: \
                m = (A6xxU32)(a->field[j] < b->field[j]); \
                break; \
            case 1: \
                m = (A6xxU32)(a->field[j] <= b->field[j]); \
                break; \
            case 2: \
                m = (A6xxU32)(a->field[j] > b->field[j]); \
                break; \
            case 3: \
                m = (A6xxU32)(a->field[j] >= b->field[j]); \
                break; \
            case 4: \
                m = (A6xxU32)(a->field[j] == b->field[j]); \
                break; \
            default: \
                m = (A6xxU32)(a->field[j] != b->field[j]); \
                break; \
            } \
            d->vu[j] = m; \
        } \
    } while (0)

static Interp cat2_interp(unsigned opc)
{
    if (opc < ADD_U || opc == BARY_F ||
        (opc >= MUL_F_MUL2 && opc <= ADD_F_DIV2)) {
        return AS_FLOAT;
    }
    return (opc >= AND_B && opc <= XOR_B) ? AS_BITS : AS_INT;
}

/* Half registers may hold anything above their sixteen bits */
static const A6xxVec *narrow(A6xxExec *x, const A6xxInstr *in, unsigned slot,
                             const A6xxVec *v, bool is_signed)
{
    A6xxVec *t = &x->src[slot];

    if (!in->src[slot].half) {
        return v;
    }
    FOR_VECS(j) {
        t->vi[j] = is_signed ? (v->vi[j] << 16) >> 16 :
                               (A6xxS32)(v->vu[j] & 0xffff);
    }
    return t;
}

/* Integer results that do not fit become the nearest ones that do */
static void add_saturated(A6xxExec *x, const A6xxInstr *in, A6xxVec *d,
                          const A6xxVec *a, const A6xxVec *b)
{
    bool is_signed = in->opc == ADD_S || in->opc == SUB_S;
    unsigned bits = in->dst_half ? 16 : 32;
    int64_t max = MAKE_64BIT_MASK(0, bits - is_signed);
    int64_t min = is_signed ? -max - 1 : 0;

    FOR_LANES(i) {
        int64_t va = is_signed ? (int64_t)a->i[i] : a->u[i];
        int64_t vb = is_signed ? (int64_t)b->i[i] : b->u[i];
        int64_t v = in->opc >= SUB_U ? va - vb : va + vb;

        d->u[i] = MIN(MAX(v, min), max);
    }
}

static void run_cat2(A6xxExec *x, const A6xxInstr *in)
{
    Interp interp = cat2_interp(in->opc);
    bool is_float = interp == AS_FLOAT && in->opc != CMPS_F &&
                    in->opc != CMPV_F;

    for (unsigned r = 0; r <= in->repeat; r++) {
        const A6xxVec *a, *b;
        A6xxVec *d = &x->tmp[r];

        a = fetch(x, &in->src[0], r, 0, in->opc == BARY_F ? AS_INT : interp);
        b = fetch(x, &in->src[1], r, 1, interp);
        if (interp == AS_INT) {
            bool is_signed = in->opc == CMPS_S || in->opc == MIN_S ||
                             in->opc == MAX_S || in->opc == CMPV_S ||
                             in->opc == MUL_S || in->opc == ASHR_B ||
                             in->opc == CLZ_S || in->opc == ADD_S ||
                             in->opc == SUB_S || in->opc == ABSNEG_S;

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
        case MUL_F_MUL2:
        case MUL_F_DIV2:
            FOR_VECS(j) {
                d->vf[j] = a->vf[j] * b->vf[j] *
                           (in->opc == MUL_F_MUL2 ? 2.0f : 0.5f);
            }
            break;
        case ADD_F_MUL2:
        case ADD_F_DIV2:
            FOR_VECS(j) {
                d->vf[j] = (a->vf[j] + b->vf[j]) *
                           (in->opc == ADD_F_MUL2 ? 2.0f : 0.5f);
            }
            break;
        case MIN_F:
        case MAX_F:
            FOR_VECS(j) {
                A6xxU32 m = (A6xxU32)(in->opc == MIN_F ?
                                      a->vf[j] < b->vf[j] :
                                      a->vf[j] > b->vf[j]);

                /* The other one if one is not a number */
                m |= (A6xxU32)(b->vf[j] != b->vf[j]);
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
        case SUB_U:
        case SUB_S:
            if (in->sat) {
                add_saturated(x, in, d, a, b);
                break;
            }
            if (in->opc >= SUB_U) {
                FOR_VECS(j) {
                    d->vu[j] = a->vu[j] - b->vu[j];
                }
                break;
            }
            FOR_VECS(j) {
                d->vu[j] = a->vu[j] + b->vu[j];
            }
            break;
        case MIN_U:
        case MAX_U:
            FOR_VECS(j) {
                A6xxU32 m = (A6xxU32)(a->vu[j] < b->vu[j]);

                m = in->opc == MIN_U ? m : ~m;
                d->vu[j] = SELECT(m, a->vu[j], b->vu[j]);
            }
            break;
        case MIN_S:
        case MAX_S:
            FOR_VECS(j) {
                A6xxU32 m = (A6xxU32)(a->vi[j] < b->vi[j]);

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
            const A6xxSrc js = {
                .kind = A6XX_SRC_REG, .half = in->src[1].half,
                .num = in->src[1].num + 1,
            };
            const A6xxVec *vj;

            if (in->cond & 4) {         /* flat.b: always that of a vertex */
                is_float = false;
                FOR_LANES(i) {
                    memcpy(&d->u[i], &x->var[0][a->u[i] % A6XX_NUM_VARYINGS],
                           4);
                }
                if (in->dst_half) {
                    FOR_VECS(j) {
                        d->vu[j] = a6xx_to_half(d->vf[j]);
                    }
                }
                break;
            }
            vj = fetch(x, &js, 0, 2, AS_FLOAT);
            if (in->src[0].kind == A6XX_SRC_IMMEDIATE) {
                unsigned v = (in->src[0].num + (in->src[0].repeat ? r : 0)) %
                             A6XX_NUM_VARYINGS;

                FOR_VECS(j) {
                    d->vf[j] = x->var[0][v] + b->vf[j] * x->var[1][v] +
                               vj->vf[j] * x->var[2][v];
                }
            } else {
                FOR_LANES(i) {
                    unsigned v = a->u[i] % A6XX_NUM_VARYINGS;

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
                          TYPE_MSM_A6XX, in->opc);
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
            if (is_float && in->sat) {
                saturate(x, d);
            }
            break;
        }
    }
    for (unsigned r = 0; r <= in->repeat; r++) {
        write_result(x, in, r, &x->tmp[r], is_float);
    }
}

static void run_cat3(A6xxExec *x, const A6xxInstr *in)
{
    bool is_float = in->opc == MAD_F16 || in->opc == MAD_F32 ||
                    in->opc == SEL_F16 || in->opc == SEL_F32 ||
                    (in->opc >= MAD_F16_MUL2 && in->opc <= MAD_F32_DIV2);
    bool is_bits = in->opc == SEL_B16 || in->opc == SEL_B32;
    Interp interp = is_float ? AS_FLOAT : is_bits ? AS_BITS : AS_INT;

    for (unsigned r = 0; r <= in->repeat; r++) {
        const A6xxVec *a = fetch(x, &in->src[0], r, 0, interp);
        const A6xxVec *b = fetch(x, &in->src[1], r, 1, interp);
        const A6xxVec *c = fetch(x, &in->src[2], r, 2, interp);
        A6xxVec *d = &x->tmp[r];

        switch (in->opc) {
        case MAD_F16:
        case MAD_F32:
            FOR_VECS(j) {
                d->vf[j] = a->vf[j] * b->vf[j] + c->vf[j];
            }
            break;
        case MAD_F16_MUL2:
        case MAD_F32_MUL2:
        case MAD_F16_DIV2:
        case MAD_F32_DIV2:
            FOR_VECS(j) {
                d->vf[j] = (a->vf[j] * b->vf[j] + c->vf[j]) *
                           (in->opc <= MAD_F32_MUL2 ? 2.0f : 0.5f);
            }
            break;
        case SHRM:
        case SHRG:
        case SHLM:
        case SHLG:
        case ANDG:
            FOR_VECS(j) {
                A6xxU32 v = in->opc == ANDG ? b->vu[j] & a->vu[j] :
                            in->opc == SHRM || in->opc == SHRG ?
                            b->vu[j] >> (a->vu[j] & 31) :
                            b->vu[j] << (a->vu[j] & 31);

                d->vu[j] = in->opc == SHRM || in->opc == SHLM ? v & c->vu[j]
                                                              : v | c->vu[j];
            }
            break;
        case DPACC:
        case WMM:
            qemu_log_mask(LOG_UNIMP, "%s: cat3 instruction %d\n",
                          TYPE_MSM_A6XX, in->opc);
            return;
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
                A6xxU32 m = (A6xxU32)(b->vu[j] != 0);

                d->vu[j] = SELECT(m, a->vu[j], c->vu[j]);
            }
            break;
        case SEL_S16:
        case SEL_S32:
            FOR_VECS(j) {
                A6xxS32 v = in->src[1].half ? b->vi[j] << 16 : b->vi[j];
                A6xxU32 m = (A6xxU32)(v >= 0);

                d->vu[j] = SELECT(m, a->vu[j], c->vu[j]);
            }
            break;
        case SEL_F16:
        case SEL_F32:
            FOR_VECS(j) {
                A6xxU32 m = (A6xxU32)(b->vf[j] >= 0.0f);

                d->vu[j] = SELECT(m, a->vu[j], c->vu[j]);
            }
            break;
        default:
            FOR_LANES(i) {
                d->i[i] = ABS(a->i[i] - b->i[i]) + c->i[i];
            }
            break;
        }
        if (is_float && in->sat) {
            saturate(x, d);
        }
    }
    for (unsigned r = 0; r <= in->repeat; r++) {
        write_result(x, in, r, &x->tmp[r], is_float);
    }
}

static void run_cat4(A6xxExec *x, const A6xxInstr *in)
{
    for (unsigned r = 0; r <= in->repeat; r++) {
        const A6xxVec *a = fetch(x, &in->src[0], r, 0, AS_FLOAT);
        A6xxVec *d = &x->tmp[r];

        switch (in->opc) {
        case RCP:
            FOR_VECS(j) {
                d->vf[j] = 1.0f / a->vf[j];
            }
            break;
        case RSQ:
        case HRSQ:
            FOR_LANES(i) {
                d->f[i] = 1.0f / sqrtf(a->f[i]);
            }
            break;
        case LOG2:
        case HLOG2:
            FOR_LANES(i) {
                d->f[i] = log2f(a->f[i]);
            }
            break;
        case EXP2:
        case HEXP2:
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
                          TYPE_MSM_A6XX, in->opc);
            return;
        }
        if (in->sat) {
            saturate(x, d);
        }
    }
    for (unsigned r = 0; r <= in->repeat; r++) {
        write_result(x, in, r, &x->tmp[r], true);
    }
}

static void run_cat5(A6xxExec *x, const A6xxInstr *in)
{
    if (in->opc >= A6XX_TCINV) {
        return;
    }
    a6xx_texture_instr(x, in);
    for (unsigned c = 0; c < 4; c++) {
        if (in->wrmask & BIT(c)) {
            write_result(x, in, c, &x->tmp[c], in->type == A6XX_F16);
        }
    }
}

/* Address and size in bytes of a uniform buffer */
static uint64_t uniform_buffer(A6xxExec *x, const A6xxInstr *in, uint32_t num,
                               uint32_t *size)
{
    MsmA6xxGfx *g = x->gfx;
    uint32_t lo = 0, hi = 0;

    if (in->lo & BIT(8)) {
        unsigned base = extract32(in->lo, 1, 3) % A6XX_NUM_BINDLESS;
        uint64_t addr = a6xx_bindless_base(g, x->stage, base) +
                        num * 4ULL * A6XX_TEX_WORDS;

        lo = a6xx_read32(g, addr);
        hi = a6xx_read32(g, addr + 4);
    } else if (num < A6XX_NUM_UBOS) {
        lo = g->ubo[x->stage][num][0];
        hi = g->ubo[x->stage][num][1];
    }
    *size = extract32(hi, 17, 15) * 16;
    return (uint64_t)extract32(hi, 0, 17) << 32 | lo;
}

/* A source that is a register or a small number */
static uint32_t small_source(A6xxExec *x, unsigned num, bool immediate,
                             unsigned lane)
{
    return immediate ? num : x->reg[num].u[lane];
}

static unsigned first_lane(A6xxExec *x)
{
    unsigned lane = 0;

    while (x->masked && !x->mask.u[lane] && lane < x->n - 1) {
        lane++;
    }
    return lane;
}

static void run_ldc(A6xxExec *x, const A6xxInstr *in)
{
    unsigned offset = extract32(in->lo, 24, 8), num = extract32(in->hi, 9, 8);
    bool offset_imm = in->lo & BIT(23), num_imm = !extract32(in->lo, 6, 2);
    unsigned comps = extract32(in->lo, 12, 2) + 1;
    unsigned first = extract32(in->lo, 9, 2);
    unsigned lane = first_lane(x);
    uint64_t addr = 0;
    uint32_t last = UINT32_MAX, size = 0;

    if (extract32(in->hi, 20, 2) == 3) {    /* ldc.k: to the constants */
        uint32_t to = x->reg[A6XX_REG_A1].u[lane];
        uint32_t n = (extract32(in->hi, 0, 8) + 1) * 4;

        addr = uniform_buffer(x, in, small_source(x, num, num_imm, lane),
                              &size) +
               small_source(x, offset, offset_imm, lane) * 16ULL;
        for (uint32_t i = 0; i < n; i++) {
            x->consts[(to + i) % A6XX_NUM_CONSTS] =
                a6xx_read32(x->gfx, addr + i * 4);
        }
        return;
    }
    FOR_LANES(i) {
        uint32_t n = small_source(x, num, num_imm, i);
        uint64_t at = small_source(x, offset, offset_imm, i) * 16ULL +
                      first * 4;

        if (x->masked && !x->mask.u[i]) {
            continue;
        }
        if (n != last) {
            addr = uniform_buffer(x, in, n, &size);
            last = n;
        }
        for (unsigned c = 0; c < comps; c++, at += 4) {
            x->tmp[c].u[i] = at < size ? a6xx_read32(x->gfx, addr + at) : 0;
        }
    }
    for (unsigned c = 0; c < comps; c++) {
        write_result(x, in, c, &x->tmp[c], false);
    }
}

/* Addresses of memory take two registers */
static uint64_t global_address(A6xxExec *x, unsigned num, unsigned lane)
{
    return a6xx_addr(x->reg[num & 0xff].u[lane],
                     x->reg[(num + 1) & 0xff].u[lane]);
}

/* Constants that memory holds: in parts of 16 bytes, for all lanes */
static void run_ldg_k(A6xxExec *x, const A6xxInstr *in)
{
    unsigned lane = first_lane(x);
    uint64_t addr = global_address(x, extract32(in->lo, 14, 8), lane) +
                    sextract32(in->lo, 1, 13);
    uint32_t to = in->hi & BIT(8) ? x->reg[A6XX_REG_A1].u[lane]
                                  : extract32(in->hi, 0, 8);
    uint32_t n = (extract32(in->lo, 24, 8) + 1) * 4;

    for (uint32_t i = 0; i < n; i++) {
        x->consts[(to + i) % A6XX_NUM_CONSTS] =
            a6xx_read32(x->gfx, addr + i * 4);
    }
}

static void run_global(A6xxExec *x, const A6xxInstr *in)
{
    static const uint8_t type_shift[] = { 1, 2, 1, 2, 1, 2, 0, 0 };
    bool load = in->opc == LDG;
    unsigned comps = extract32(in->lo, 24, 3);
    unsigned shift = type_shift[in->type], size = 1u << shift;
    bool indexed = load ? in->lo & BIT(22) : in->hi & BIT(20);
    unsigned base = load ? extract32(in->lo, 14, 8) : extract32(in->hi, 9, 8);
    unsigned index = load ? extract32(in->lo, 1, 8) : extract32(in->hi, 0, 8);
    int32_t offset = load ? sextract32(in->lo, 1, 13)
                          : sextract32(in->lo, 9, 5) * 256 |
                            extract32(in->hi, 0, 8);

    if (load && in->hi & BIT(20)) {
        run_ldg_k(x, in);
        return;
    }
    comps = MIN(comps, 4);
    for (unsigned c = 0; c < comps; c++) {
        const A6xxVec *from = load ? NULL :
            a6xx_reg_get(x, extract32(in->lo, 1, 8) + c, in->dst_half, false,
                         &x->src[0]);

        FOR_LANES(i) {
            uint64_t addr;
            uint8_t buf[4] = { };

            if (x->masked && !x->mask.u[i]) {
                continue;
            }
            addr = global_address(x, base, i) + c * size;
            if (indexed) {
                addr += (((uint64_t)x->reg[index].u[i] <<
                          extract32(in->lo, 12, 2)) +
                         extract32(in->lo, 9, 2)) << shift;
            } else {
                addr += offset;
            }
            if (load) {
                a6xx_read_bytes(x->gfx, addr, buf, size);
                x->tmp[c].u[i] = ldl_le_p(buf);
            } else {
                stl_le_p(buf, from->u[i]);
                a6xx_write_bytes(x->gfx, addr, buf, size);
            }
        }
    }
    for (unsigned c = 0; load && c < comps; c++) {
        write_result(x, in, c, &x->tmp[c], false);
    }
}

static void run_cat6(A6xxExec *x, const A6xxInstr *in)
{
    unsigned lane, n;
    uint32_t to;

    switch (in->opc) {
    case LDC:
        run_ldc(x, in);
        break;
    case LDG:
    case STG:
        run_global(x, in);
        break;
    case LDLV:
        /* What the first vertex has, for varyings that are the same all over */
        n = MIN(extract32(in->lo, 24, 8), 4);
        for (unsigned c = 0; c < n; c++) {
            uint32_t val;

            memcpy(&val, &x->var[0][(extract32(in->lo, 1, 13) + c) %
                                    A6XX_NUM_VARYINGS], 4);
            FOR_LANES(i) {
                x->tmp[c].u[i] = val;
            }
            write_result(x, in, c, &x->tmp[c], false);
        }
        break;
    case STC:
        lane = first_lane(x);
        to = extract32(in->hi, 0, 8) +
             (in->hi & BIT(8) ? x->reg[A6XX_REG_A1].u[lane] : 0);
        for (unsigned c = 0; c < extract32(in->lo, 24, 3); c++) {
            const A6xxVec *v = a6xx_reg_get(x, extract32(in->lo, 1, 8) + c,
                                            in->dst_half,
                                            in->type == A6XX_F16, &x->src[0]);

            x->consts[(to + c) % A6XX_NUM_CONSTS] = v->u[lane];
        }
        break;
    case STSC:
        to = extract32(in->hi, 0, 8) | extract32(in->lo, 9, 5) << 8;
        for (unsigned c = 0; c < extract32(in->lo, 24, 8); c++) {
            x->consts[(to + c) % A6XX_NUM_CONSTS] = extract32(in->lo, 1, 8);
        }
        break;
    case GETSPID:
    case GETWID:
    case GETFIBERID:
        FOR_LANES(i) {
            x->tmp[0].u[i] = in->opc == GETFIBERID ? i : 0;
        }
        write_result(x, in, 0, &x->tmp[0], false);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "%s: cat6 instruction %d: %08x %08x\n",
                      TYPE_MSM_A6XX, in->opc, in->hi, in->lo);
        break;
    }
}

/* Whether the condition of a branch or kill holds in a lane */
static bool predicate(A6xxExec *x, const A6xxInstr *in, unsigned lane)
{
    bool a = !!x->reg[A6XX_REG_P0 + in->comp[0]].u[lane] ^ in->inv[0];
    bool b = !!x->reg[A6XX_REG_P0 + in->comp[1]].u[lane] ^ in->inv[1];

    if (in->opc == OPC_BR && in->cond == BR_OR) {
        return a || b;
    }
    if (in->opc == OPC_BR && in->cond == BR_AND) {
        return a && b;
    }
    return a;
}

/* What a jump does in each lane goes to "taken" */
static void run_jump(A6xxExec *x, const A6xxInstr *in, bool *taken)
{
    unsigned any = 0, all = 1;

    FOR_LANES(i) {
        bool active = !x->masked || x->mask.u[i];

        taken[i] = false;
        if (!active) {
            continue;
        }
        switch (in->opc) {
        case OPC_BR:
            taken[i] = predicate(x, in, i);
            break;
        case OPC_PREDT:
            taken[i] = !x->reg[A6XX_REG_P0].u[i];
            break;
        case OPC_PREDF:
            taken[i] = !!x->reg[A6XX_REG_P0].u[i];
            break;
        case OPC_GETONE:
        case OPC_GETLAST:
            taken[i] = i != first_lane(x);
            break;
        case OPC_SHPS:
            taken[i] = x->prepared;
            break;
        default:
            taken[i] = true;
            break;
        }
        any |= taken[i];
        all &= taken[i];
    }
    if (in->opc != OPC_BR || in->cond <= BR_AND) {
        return;
    }
    if (in->cond > BR_ALL) {
        qemu_log_mask(LOG_UNIMP, "%s: branch type %d\n", TYPE_MSM_A6XX,
                      in->cond);
        any = false;
    } else if (in->cond == BR_ALL) {
        any = all;
    } else if (in->cond == BR_CONST) {
        any = a6xx_branch_constants(x->gfx, x->stage) >>
              extract32(in->hi, 0, 5) & 1;
    }
    FOR_LANES(i) {
        taken[i] = any;
    }
}

/* Picks the lanes that are furthest behind; returns false at the end */
static bool schedule(A6xxExec *x, uint32_t *pc)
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

static void continue_at(A6xxExec *x, uint32_t pc)
{
    FOR_LANES(i) {
        if (!x->masked || x->mask.u[i]) {
            x->pc[i] = pc;
        }
    }
}

void a6xx_shader_run(A6xxExec *x, const A6xxShader *sh)
{
    uint32_t pc = 0;

    x->masked = false;
    x->merged = sh->merged;
    for (unsigned steps = 0; steps < MAX_STEPS; steps++) {
        const A6xxInstr *in = &sh->instr[MIN(pc, sh->count)];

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
            case OPC_SHPE:
                x->prepared = true;
                break;
            case OPC_JUMP:
            case OPC_BR:
            case OPC_BKT:
            case OPC_GETONE:
            case OPC_GETLAST:
            case OPC_SHPS:
            case OPC_PREDT:
            case OPC_PREDF: {
                unsigned taken = 0, active = 0;
                bool jumps[A6XX_LANES];

                if (in->opc == OPC_JUMP && !x->masked) {
                    pc += in->target;
                    continue;
                }
                run_jump(x, in, jumps);
                FOR_LANES(i) {
                    if (!x->masked || x->mask.u[i]) {
                        bool t = jumps[i];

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
            case OPC_CHMASK:
            case OPC_CHSH:
            case OPC_PREDE:
                break;
            default:
                qemu_log_mask(LOG_UNIMP, "%s: flow instruction %d\n",
                              TYPE_MSM_A6XX, in->opc);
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
        case 6:
            run_cat6(x, in);
            break;
        default:
            break;              /* Barriers; everything is in order here */
        }
        pc++;
        if (x->masked) {
            continue_at(x, pc);
            if (!schedule(x, &pc)) {
                return;
            }
        }
    }
    qemu_log_mask(LOG_GUEST_ERROR, "%s: shader does not end\n", TYPE_MSM_A6XX);
}

/* Runs only a shader's SHPS..SHPE preamble (1 lane) to populate consts[] */
void a6xx_shader_run_preamble(A6xxExec *x, const A6xxShader *sh)
{
    if (!sh || !sh->count || x->prepared ||
        sh->instr[0].cat != 0 || sh->instr[0].opc != OPC_SHPS) {
        return;
    }
    uint32_t pc = 1;
    x->n = 4;
    x->masked = false;
    x->merged = sh->merged;
    for (unsigned steps = 0; steps < MAX_STEPS && pc < sh->count; steps++) {
        const A6xxInstr *in = &sh->instr[pc];
        switch (in->cat) {
        case 0:
            if (in->opc == OPC_SHPE || in->opc == OPC_END) {
                x->prepared = true;
                return;
            }
            if (in->opc == OPC_JUMP) {
                pc += in->target;
                continue;
            }
            if (in->opc == OPC_BR || in->opc == OPC_PREDT ||
                in->opc == OPC_PREDF || in->opc == OPC_BKT ||
                in->opc == OPC_GETONE || in->opc == OPC_GETLAST) {
                bool jumps[A6XX_LANES];
                run_jump(x, in, jumps);
                pc += jumps[0] ? in->target : 1;
                continue;
            }
            break;
        case 1: run_cat1(x, in); break;
        case 2: run_cat2(x, in); break;
        case 3: run_cat3(x, in); break;
        case 4: run_cat4(x, in); break;
        case 5: run_cat5(x, in); break;
        case 6: run_cat6(x, in); break;
        default: break;
        }
        pc++;
    }
    x->prepared = true;
}

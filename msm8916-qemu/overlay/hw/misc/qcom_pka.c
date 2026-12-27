/*
 * Accelerator for public keys in Qualcomm chips: RSA and elliptic curves
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * It holds numbers of up to 4096 bits in four banks of registers, and runs a
 * program that software loads into it. Its instructions are not documented and
 * not interpreted here: the program starts with a table of entry points, and
 * what the function behind each one does is known from how TrustZone of the
 * Fairphone 4 calls it. This model does the same calculation on its own. A
 * different program would need another table; an unknown entry is logged and
 * ends with an error. A calculation takes no time for the guest.
 *
 * Registers, banks and functions were worked out from that TrustZone. The
 * codes for the two errors are the ones it tells apart, which of them is which
 * is a guess.
 */

#include "qemu/osdep.h"
#include "hw/misc/qcom_pka.h"
#include "migration/vmstate.h"
#include "qemu/bitops.h"
#include "qemu/cutils.h"
#include "qemu/host-utils.h"
#include "qemu/log.h"
#include "qemu/module.h"

#define PKA_CTRL            0x0000
#define CTRL_GO             BIT(31)
#define CTRL_WORDS(val)     extract32(val, 0, 8)    /* 0: all of the register */
#define CTRL_RADIX(val)     extract32(val, 8, 3)    /* Register is 8 << this */
#define PKA_ENTRY           0x0004
#define PKA_RETURN          0x0008
#define RETURN_REASON_SHIFT 16
#define REASON_NOT_INVERTIBLE 0x42
#define REASON_INFINITY     0x43
#define REASON_UNKNOWN      0x01
#define PKA_CONFIG          0x000c
/*
 * Bits 8 to 10: 4096 words of program. 14 and 15: curves up to 512 bits, 521
 * being a special case. 16 to 18: numbers up to 4096 bits. 30: kind.
 */
#define PKA_CONFIG_VALUE    (BIT(30) | 4 << 16 | 2 << 14 | 5 << 8)
#define PKA_STAT            0x0020
#define STAT_DONE           BIT(30)
#define PKA_FLAGS           0x0024
#define FLAGS_ZERO          BIT(0)
#define PKA_BANK(n)         (0x0400 + (n) * 0x400)
#define PKA_CLOCK           0x8004
#define PKA_CLOCK_STATUS    0x8008

enum { BANK_A, BANK_B, BANK_C, BANK_D };

/* Entry points */
#define ENTRY_MOD_MUL       0x0a
#define ENTRY_MOD_INVERSE   0x0e
#define ENTRY_REDUCE        0x0f
#define ENTRY_CALC_MP       0x10
#define ENTRY_CALC_R_INV    0x11
#define ENTRY_CALC_R_SQUARE 0x12
#define ENTRY_MOD_EXP       0x16
#define ENTRY_POINT_MUL     0x19
#define ENTRY_POINT_ADD     0x1c
#define ENTRY_POINT_CHECK   0x1e
#define ENTRY_POINT_MUL_2   0x23

#define NUM_LIMBS           64
typedef struct Num {
    uint64_t v[NUM_LIMBS];      /* Least significant first */
} Num;

/* Calculation modulo an odd number, in the form of Montgomery */
typedef struct Mod {
    Num m;
    Num r;                      /* 1 in that form */
    Num r2;                     /* Brings a number into it */
    uint64_t minus_inv;
    int n;                      /* Limbs in use */
} Mod;

/* y² = x³ + ax + b, with (x / z², y / z³) for a point; z is 0 at infinity */
typedef struct Point {
    Num x, y, z;
} Point;

static const Num num_one = { { 1 } };

static bool num_is_zero(const Num *a)
{
    return buffer_is_zero(a, sizeof(*a));
}

static bool num_equal(const Num *a, const Num *b)
{
    return !memcmp(a, b, sizeof(*a));
}

static int num_bits(const Num *a)
{
    for (int i = NUM_LIMBS - 1; i >= 0; i--) {
        if (a->v[i]) {
            return i * 64 + 64 - clz64(a->v[i]);
        }
    }
    return 0;
}

static bool num_bit(const Num *a, int bit)
{
    return a->v[bit / 64] >> (bit % 64) & 1;
}

static int num_cmp(const Num *a, const Num *b)
{
    for (int i = NUM_LIMBS - 1; i >= 0; i--) {
        if (a->v[i] != b->v[i]) {
            return a->v[i] < b->v[i] ? -1 : 1;
        }
    }
    return 0;
}

/* Returns the carry */
static bool num_add(Num *r, const Num *a, const Num *b)
{
    bool carry = false;

    for (int i = 0; i < NUM_LIMBS; i++) {
        r->v[i] = uadd64_carry(a->v[i], b->v[i], &carry);
    }
    return carry;
}

static bool num_sub(Num *r, const Num *a, const Num *b)
{
    bool borrow = false;

    for (int i = 0; i < NUM_LIMBS; i++) {
        r->v[i] = usub64_borrow(a->v[i], b->v[i], &borrow);
    }
    return borrow;
}

static void num_half(Num *a, bool top)
{
    for (int i = 0; i < NUM_LIMBS; i++) {
        uint64_t next = i + 1 < NUM_LIMBS ? a->v[i + 1] : top;

        a->v[i] = a->v[i] >> 1 | next << 63;
    }
}

static void mod_add(Num *r, const Num *a, const Num *b, const Num *m)
{
    bool carry = num_add(r, a, b);

    if (carry || num_cmp(r, m) >= 0) {
        num_sub(r, r, m);
    }
}

static void mod_sub(Num *r, const Num *a, const Num *b, const Num *m)
{
    if (num_sub(r, a, b)) {
        num_add(r, r, m);
    }
}

/* a * 2^shift modulo m, which is not 1 */
static void num_reduce(Num *r, const Num *a, int shift, const Num *m)
{
    Num val = { };

    for (int i = num_bits(a) - 1; i >= -shift; i--) {
        mod_add(&val, &val, &val, m);
        if (i >= 0 && num_bit(a, i)) {
            mod_add(&val, &val, &num_one, m);
        }
    }
    *r = val;
}

/* Inverse modulo an odd m; false if there is none */
static bool num_inverse(Num *r, const Num *a, const Num *m)
{
    Num u, v = *m, x = num_one, y = { };

    num_reduce(&u, a, 0, m);
    if (num_is_zero(&u)) {
        return false;
    }
    /* x * a = u and y * a = v */
    while (!num_equal(&u, &num_one) && !num_equal(&v, &num_one)) {
        while (!(u.v[0] & 1)) {
            bool carry = x.v[0] & 1 ? num_add(&x, &x, m) : false;

            num_half(&u, false);
            num_half(&x, carry);
        }
        while (!(v.v[0] & 1)) {
            bool carry = y.v[0] & 1 ? num_add(&y, &y, m) : false;

            num_half(&v, false);
            num_half(&y, carry);
        }
        if (num_cmp(&u, &v) >= 0) {
            num_sub(&u, &u, &v);
            mod_sub(&x, &x, &y, m);
        } else {
            num_sub(&v, &v, &u);
            mod_sub(&y, &y, &x, m);
        }
        if (num_is_zero(&u) || num_is_zero(&v)) {
            return false;
        }
    }
    *r = num_equal(&u, &num_one) ? x : y;
    return true;
}

static uint64_t minus_inverse64(uint64_t m)
{
    uint64_t inv = m;

    for (int i = 0; i < 5; i++) {
        inv *= 2 - m * inv;
    }
    return -inv;
}

static void mod_init(Mod *mod, const Num *m)
{
    mod->m = *m;
    mod->n = DIV_ROUND_UP(num_bits(m), 64);
    mod->minus_inv = minus_inverse64(m->v[0]);
    num_reduce(&mod->r, &num_one, mod->n * 64, m);
    num_reduce(&mod->r2, &num_one, mod->n * 128, m);
}

/* t += a * b, over n limbs and a last one; returns the carry out of that */
static uint64_t mul_add(uint64_t *t, const uint64_t *a, uint64_t b, int n)
{
    uint64_t carry = 0;

    for (int i = 0; i < n; i++) {
        uint64_t lo, hi;

        mulu64(&lo, &hi, a[i], b);
        hi += uadd64_overflow(lo, carry, &lo);
        hi += uadd64_overflow(lo, t[i], &t[i]);
        carry = hi;
    }
    return uadd64_overflow(t[n], carry, &t[n]);
}

static void mod_mul(const Mod *mod, Num *r, const Num *a, const Num *b)
{
    uint64_t t[NUM_LIMBS + 2] = { };
    int n = mod->n;

    for (int i = 0; i < n; i++) {
        t[n + 1] = mul_add(t, a->v, b->v[i], n);
        t[n + 1] += mul_add(t, mod->m.v, t[0] * mod->minus_inv, n);
        memmove(t, t + 1, (n + 1) * sizeof(t[0]));
    }
    memset(r, 0, sizeof(*r));
    memcpy(r->v, t, n * sizeof(t[0]));
    if (t[n] || num_cmp(r, &mod->m) >= 0) {
        num_sub(r, r, &mod->m);
        /* A borrow from t[n], where the number has fewer limbs than room */
        memset(r->v + n, 0, (NUM_LIMBS - n) * sizeof(t[0]));
    }
}

static void mod_enter(const Mod *mod, Num *r, const Num *a)
{
    Num val;

    num_reduce(&val, a, 0, &mod->m);
    mod_mul(mod, r, &val, &mod->r2);
}

static void mod_leave(const Mod *mod, Num *r, const Num *a)
{
    mod_mul(mod, r, a, &num_one);
}

static void mod_exp(const Mod *mod, Num *r, const Num *base, const Num *exp)
{
    Num val = mod->r;

    for (int i = num_bits(exp) - 1; i >= 0; i--) {
        mod_mul(mod, &val, &val, &val);
        if (num_bit(exp, i)) {
            mod_mul(mod, &val, &val, base);
        }
    }
    *r = val;
}

static void point_double(const Mod *mod, const Num *a, Point *r, const Point *p)
{
    const Num *m = &mod->m;
    Num yy, s, t, slope;
    Point res;

    if (num_is_zero(&p->z) || num_is_zero(&p->y)) {
        memset(r, 0, sizeof(*r));
        return;
    }
    mod_mul(mod, &yy, &p->y, &p->y);
    mod_mul(mod, &s, &p->x, &yy);
    mod_add(&s, &s, &s, m);
    mod_add(&s, &s, &s, m);
    /* slope = 3 * x² + a * z⁴ */
    mod_mul(mod, &t, &p->x, &p->x);
    mod_add(&slope, &t, &t, m);
    mod_add(&slope, &slope, &t, m);
    mod_mul(mod, &t, &p->z, &p->z);
    mod_mul(mod, &t, &t, &t);
    mod_mul(mod, &t, &t, a);
    mod_add(&slope, &slope, &t, m);

    mod_mul(mod, &res.x, &slope, &slope);
    mod_sub(&res.x, &res.x, &s, m);
    mod_sub(&res.x, &res.x, &s, m);
    mod_mul(mod, &res.z, &p->y, &p->z);
    mod_add(&res.z, &res.z, &res.z, m);
    /* y = slope * (s - x) - 8 * y⁴ */
    mod_sub(&t, &s, &res.x, m);
    mod_mul(mod, &res.y, &slope, &t);
    mod_mul(mod, &t, &yy, &yy);
    for (int i = 0; i < 3; i++) {
        mod_add(&t, &t, &t, m);
    }
    mod_sub(&res.y, &res.y, &t, m);
    *r = res;
}

static void point_add(const Mod *mod, const Num *a, Point *r, const Point *p,
                      const Point *q)
{
    const Num *m = &mod->m;
    Num pzz, qzz, u, h, s, slope, hh, hhh, t;
    Point res;

    if (num_is_zero(&p->z)) {
        *r = *q;
        return;
    }
    if (num_is_zero(&q->z)) {
        *r = *p;
        return;
    }
    mod_mul(mod, &pzz, &p->z, &p->z);
    mod_mul(mod, &qzz, &q->z, &q->z);
    mod_mul(mod, &u, &p->x, &qzz);
    mod_mul(mod, &h, &q->x, &pzz);
    mod_sub(&h, &h, &u, m);
    mod_mul(mod, &s, &p->y, &qzz);
    mod_mul(mod, &s, &s, &q->z);
    mod_mul(mod, &slope, &q->y, &pzz);
    mod_mul(mod, &slope, &slope, &p->z);
    mod_sub(&slope, &slope, &s, m);
    if (num_is_zero(&h)) {
        if (num_is_zero(&slope)) {
            point_double(mod, a, r, p);
        } else {
            memset(r, 0, sizeof(*r));
        }
        return;
    }
    mod_mul(mod, &hh, &h, &h);
    mod_mul(mod, &hhh, &hh, &h);
    mod_mul(mod, &u, &u, &hh);
    mod_mul(mod, &res.x, &slope, &slope);
    mod_sub(&res.x, &res.x, &hhh, m);
    mod_sub(&res.x, &res.x, &u, m);
    mod_sub(&res.x, &res.x, &u, m);
    mod_sub(&t, &u, &res.x, m);
    mod_mul(mod, &res.y, &slope, &t);
    mod_mul(mod, &t, &s, &hhh);
    mod_sub(&res.y, &res.y, &t, m);
    mod_mul(mod, &res.z, &p->z, &q->z);
    mod_mul(mod, &res.z, &res.z, &h);
    *r = res;
}

/* k * p + l * q; q may be missing */
static void point_mul(const Mod *mod, const Num *a, Point *r, const Num *k,
                      const Point *p, const Num *l, const Point *q)
{
    Point val = { }, both;
    int bits = num_bits(k);

    if (q) {
        point_add(mod, a, &both, p, q);
        bits = MAX(bits, num_bits(l));
    }
    for (int i = bits - 1; i >= 0; i--) {
        bool with_p = num_bit(k, i), with_q = q && num_bit(l, i);

        point_double(mod, a, &val, &val);
        if (with_p || with_q) {
            point_add(mod, a, &val, &val,
                      with_p && with_q ? &both : with_p ? p : q);
        }
    }
    *r = val;
}

static uint32_t *pka_reg(QcomPkaState *s, int bank, int index, unsigned size)
{
    return &s->regs[(PKA_BANK(bank) + index * size) / 4];
}

static void pka_get(QcomPkaState *s, Num *r, int bank, int index)
{
    unsigned size = 8 << CTRL_RADIX(s->regs[PKA_CTRL / 4]);
    const uint32_t *reg = pka_reg(s, bank, index, size);

    memset(r, 0, sizeof(*r));
    for (int i = 0; i < size / 8; i++) {
        r->v[i] = reg[i * 2] | (uint64_t)reg[i * 2 + 1] << 32;
    }
}

static void pka_put(QcomPkaState *s, const Num *a, int bank, int index)
{
    unsigned size = 8 << CTRL_RADIX(s->regs[PKA_CTRL / 4]);
    uint32_t *reg = pka_reg(s, bank, index, size);

    for (int i = 0; i < size / 8; i++) {
        reg[i * 2] = a->v[i];
        reg[i * 2 + 1] = a->v[i] >> 32;
    }
}

static void pka_get_point(QcomPkaState *s, const Mod *mod, Point *p, int index)
{
    Num val;

    pka_get(s, &val, BANK_A, index);
    mod_enter(mod, &p->x, &val);
    pka_get(s, &val, BANK_B, index);
    mod_enter(mod, &p->y, &val);
    p->z = mod->r;
}

static int pka_put_point(QcomPkaState *s, const Mod *mod, const Point *p,
                         int index)
{
    Num val, inv, power;

    mod_leave(mod, &val, &p->z);
    if (!num_inverse(&val, &val, &mod->m)) {
        return REASON_INFINITY;
    }
    mod_enter(mod, &inv, &val);
    mod_mul(mod, &power, &inv, &inv);
    mod_mul(mod, &val, &p->x, &power);
    mod_leave(mod, &val, &val);
    pka_put(s, &val, BANK_A, index);
    mod_mul(mod, &power, &power, &inv);
    mod_mul(mod, &val, &p->y, &power);
    mod_leave(mod, &val, &val);
    pka_put(s, &val, BANK_B, index);
    return 0;
}

/* The Montgomery constants software asks for depend on the size it works in */
static int pka_operand_bits(QcomPkaState *s)
{
    uint32_t ctrl = s->regs[PKA_CTRL / 4];

    return CTRL_WORDS(ctrl) ? CTRL_WORDS(ctrl) * 32 : 64 << CTRL_RADIX(ctrl);
}

static int pka_calc(QcomPkaState *s, uint32_t entry)
{
    g_autofree Mod *mod = g_new0(Mod, 1);
    Num m, a, b, val;
    Point p, q;

    pka_get(s, &m, BANK_D, 0);
    if (!(m.v[0] & 1) || num_equal(&m, &num_one)) {
        qemu_log_mask(LOG_UNIMP, "%s: function 0x%x with an even modulus\n",
                      TYPE_QCOM_PKA, entry);
        return REASON_UNKNOWN;
    }
    switch (entry) {
    case ENTRY_MOD_INVERSE:
        pka_get(s, &a, BANK_A, 0);
        if (!num_inverse(&val, &a, &m)) {
            return REASON_NOT_INVERTIBLE;
        }
        pka_put(s, &val, BANK_C, 0);
        return 0;
    case ENTRY_REDUCE:
        pka_get(s, &a, BANK_C, 0);
        num_reduce(&val, &a, 0, &m);
        pka_put(s, &val, BANK_A, 0);
        return 0;
    case ENTRY_CALC_R_INV:
        num_reduce(&a, &num_one, pka_operand_bits(s), &m);
        num_inverse(&val, &a, &m);
        pka_put(s, &val, BANK_C, 0);
        return 0;
    case ENTRY_CALC_MP: {
        /* -1 / m modulo 2^bits: twice as many right bits in each round */
        int bits = pka_operand_bits(s);

        val = (Num) { { minus_inverse64(m.v[0]) } };
        for (int have = 64; have < bits; have *= 2) {
            uint64_t t[NUM_LIMBS + 1] = { 1 }, more[NUM_LIMBS + 1] = { };
            int n = DIV_ROUND_UP(MIN(have * 2, bits), 64);

            /* t = 1 + m * val, then val += val * t */
            for (int i = 0; i < n; i++) {
                mul_add(t + i, m.v, val.v[i], n - i);
            }
            memcpy(more, val.v, n * 8);
            for (int i = 0; i < n; i++) {
                mul_add(more + i, val.v, t[i], n - i);
            }
            memcpy(val.v, more, n * 8);
        }
        pka_put(s, &val, BANK_D, 1);
        return 0;
    }
    case ENTRY_CALC_R_SQUARE:
        num_reduce(&val, &num_one, 2 * pka_operand_bits(s), &m);
        pka_put(s, &val, BANK_D, 3);
        return 0;
    }

    mod_init(mod, &m);
    switch (entry) {
    case ENTRY_MOD_MUL:
        pka_get(s, &a, BANK_A, 0);
        pka_get(s, &b, BANK_B, 0);
        mod_enter(mod, &a, &a);
        num_reduce(&b, &b, 0, &m);
        mod_mul(mod, &val, &a, &b);
        pka_put(s, &val, BANK_A, 0);
        return 0;
    case ENTRY_MOD_EXP:
        pka_get(s, &a, BANK_A, 0);
        pka_get(s, &b, BANK_D, 2);
        mod_enter(mod, &a, &a);
        mod_exp(mod, &val, &a, &b);
        mod_leave(mod, &val, &val);
        pka_put(s, &val, BANK_A, 0);
        return 0;
    }

    pka_get(s, &a, BANK_A, 6);
    mod_enter(mod, &a, &a);
    pka_get_point(s, mod, &p, 2);
    switch (entry) {
    case ENTRY_POINT_CHECK:
        pka_get(s, &b, BANK_A, 7);
        mod_enter(mod, &b, &b);
        /* (x² + a) * x + b */
        mod_mul(mod, &val, &p.x, &p.x);
        mod_add(&val, &val, &a, &m);
        mod_mul(mod, &val, &val, &p.x);
        mod_add(&val, &val, &b, &m);
        mod_mul(mod, &p.y, &p.y, &p.y);
        s->regs[PKA_FLAGS / 4] = deposit32(s->regs[PKA_FLAGS / 4], 0, 1,
                                           num_equal(&val, &p.y));
        return 0;
    case ENTRY_POINT_ADD:
        pka_get_point(s, mod, &q, 3);
        point_add(mod, &a, &p, &p, &q);
        return pka_put_point(s, mod, &p, 2);
    case ENTRY_POINT_MUL:
        pka_get(s, &b, BANK_D, 7);
        point_mul(mod, &a, &p, &b, &p, NULL, NULL);
        return pka_put_point(s, mod, &p, 2);
    case ENTRY_POINT_MUL_2:
        pka_get_point(s, mod, &q, 3);
        pka_get(s, &b, BANK_A, 7);
        pka_get(s, &val, BANK_D, 7);
        point_mul(mod, &a, &p, &b, &p, &val, &q);
        return pka_put_point(s, mod, &p, 3);
    }
    qemu_log_mask(LOG_UNIMP, "%s: function 0x%x\n", TYPE_QCOM_PKA, entry);
    return REASON_UNKNOWN;
}

static uint64_t pka_read(void *opaque, hwaddr addr, unsigned size)
{
    QcomPkaState *s = opaque;

    switch (addr) {
    case PKA_CONFIG:
        return PKA_CONFIG_VALUE;
    case PKA_CLOCK_STATUS:
        return s->regs[PKA_CLOCK / 4] & 1;
    }
    return s->regs[addr / 4];
}

static void pka_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    QcomPkaState *s = opaque;

    switch (addr) {
    case PKA_RETURN:
    case PKA_CONFIG:
    case PKA_CLOCK_STATUS:
        return;
    case PKA_STAT:
        s->regs[addr / 4] &= ~value;
        return;
    }
    s->regs[addr / 4] = value;
    if (addr == PKA_CTRL && (value & CTRL_GO)) {
        s->regs[PKA_CTRL / 4] &= ~CTRL_GO;
        if (CTRL_RADIX(value) > 6) {
            qemu_log_mask(LOG_GUEST_ERROR, "%s: numbers too large\n",
                          TYPE_QCOM_PKA);
            return;
        }
        s->regs[PKA_RETURN / 4] = pka_calc(s, s->regs[PKA_ENTRY / 4]) <<
                                  RETURN_REASON_SHIFT;
        s->regs[PKA_STAT / 4] |= STAT_DONE;
    }
}

static const MemoryRegionOps pka_ops = {
    .read = pka_read,
    .write = pka_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static void pka_reset_hold(Object *obj, ResetType type)
{
    QcomPkaState *s = QCOM_PKA(obj);

    memset(s->regs, 0, sizeof(s->regs));
}

static void pka_init(Object *obj)
{
    QcomPkaState *s = QCOM_PKA(obj);

    memory_region_init_io(&s->iomem, obj, &pka_ops, s, TYPE_QCOM_PKA,
                          QCOM_PKA_MMIO_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
}

static const VMStateDescription vmstate_pka = {
    .name = TYPE_QCOM_PKA,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, QcomPkaState, QCOM_PKA_MMIO_SIZE / 4),
        VMSTATE_END_OF_LIST()
    }
};

static void pka_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->desc = "Qualcomm accelerator for public keys";
    dc->vmsd = &vmstate_pka;
    rc->phases.hold = pka_reset_hold;
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
}

static const TypeInfo pka_types[] = {
    {
        .name = TYPE_QCOM_PKA,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(QcomPkaState),
        .instance_init = pka_init,
        .class_init = pka_class_init,
    }
};

DEFINE_TYPES(pka_types)

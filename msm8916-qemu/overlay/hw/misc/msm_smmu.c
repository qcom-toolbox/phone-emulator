/*
 * Qualcomm SMMU (Arm SMMU architecture version 2)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Translates the addresses of devices with ARMv7 short-descriptor tables,
 * which is what kernels for the MSM8916 use, and on later chips with AArch64
 * tables of 4 KiB pages, also those of a hypervisor (stage 2, alone or after
 * the first). ARMv7 long descriptors and access permissions are not modelled,
 * and the tables of stage 1 are read without going through stage 2. Nothing is
 * cached, so invalidations have nothing to do.
 *
 * Registers: Arm IHI 0062 (SMMU architecture specification).
 */

#include "qemu/osdep.h"
#include "hw/misc/msm_smmu.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "qemu/bitops.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qemu/module.h"
#include "system/address-spaces.h"

#define BANK_SIZE               0x1000

/* Global registers */
#define SMMU_CR0                0x000
#define CR0_CLIENTPD            BIT(0)
#define SMMU_IDR0               0x020
#define IDR0_VALUE              (BIT(30) | BIT(28) | BIT(27) | NUM_MAPPINGS)
#define IDR0_LATER              (BIT(29) | 15 << 9)
#define SMMU_IDR1               0x024
#define IDR1_BANK_PAGES_SHIFT   28
#define SMMU_IDR2               0x028
/* 48-bit input, 40-bit output, AArch64 tables with pages of 4 KiB */
#define IDR2_AARCH64            (5 << 8 | 2 << 4 | 2 | BIT(12))
#define SMMU_TLBGSTATUS         0x074
#define SMMU_SMR(n)             (0x800 + (n) * 4)
#define SMR_VALID               BIT(31)
#define SMR_MASK(v)             extract32(v, 16, 15)
#define SMR_ID(v)               extract32(v, 0, 15)
#define SMMU_S2CR(n)            (0xc00 + (n) * 4)
#define S2CR_TYPE(v)            extract32(v, 16, 2)
#define S2CR_TYPE_TRANSLATE     0
#define S2CR_TYPE_BYPASS        1
#define S2CR_BANK(v)            extract32(v, 0, 8)
/* On the second page: which stages a bank translates */
#define SMMU_CBAR(n)            (BANK_SIZE + (n) * 4)
#define CBAR_TYPE(v)            extract32(v, 16, 2)
#define CBAR_TYPE_STAGE2        0
#define CBAR_TYPE_NESTED        3
#define CBAR_STAGE2_BANK(v)     extract32(v, 8, 8)
/* And whether it uses AArch64 tables */
#define SMMU_CBA2R(n)           (BANK_SIZE + 0x800 + (n) * 4)
#define CBA2R_VA64              BIT(0)
/* As many as the Redmi 2's TrustZone looks at */
#define NUM_MAPPINGS            128

/* Registers of a context bank */
#define CB_SCTLR                0x000
#define SCTLR_M                 BIT(0)
#define SCTLR_CFIE              BIT(6)
#define CB_TTBR0                0x020
#define CB_TTBR1                0x028
#define CB_TTBCR                0x030
#define TTBCR_EAE               BIT(31)
#define TTBCR_N(v)              extract32(v, 0, 3)
#define TCR_T0SZ(v)             extract32(v, 0, 6)
#define TCR_EPD0                BIT(7)
#define TCR_SL0(v)              extract32(v, 6, 2)  /* Only in stage 2 */
#define TCR_TG0(v)              extract32(v, 14, 2)
#define CB_PAR                  0x050
#define PAR_FAULT               BIT(0)
#define CB_FSR                  0x058
#define FSR_TRANSLATION         BIT(1)
#define FSR_FAULTS              0x400001fe
#define CB_FAR                  0x060
#define CB_FSYNR0               0x068
#define CB_TLBSTATUS            0x7f4
#define CB_ATS1PR               0x800
#define CB_ATSR                 0x8f0

struct MsmSmmuStream {
    IOMMUMemoryRegion iommu;

    MsmSmmuState *smmu;
    uint32_t id;
};

static uint32_t *smmu_bank_reg(MsmSmmuState *s, unsigned bank, uint32_t offset)
{
    return &s->regs[(s->bank_offset + bank * BANK_SIZE + offset) / 4];
}

static void smmu_update_irq(MsmSmmuState *s)
{
    bool any = false;

    for (unsigned i = 0; i < s->num_banks; i++) {
        bool level = (*smmu_bank_reg(s, i, CB_FSR) & FSR_FAULTS) &&
                     (*smmu_bank_reg(s, i, CB_SCTLR) & SCTLR_CFIE);

        qemu_set_irq(s->bank_irq[i], level);
        any |= level;
    }
    qemu_set_irq(s->context_irq, any);
}

static uint32_t smmu_read_desc(uint32_t addr)
{
    return address_space_ldl_le(&address_space_memory, addr,
                                MEMTXATTRS_UNSPECIFIED, NULL);
}

static bool smmu_is_va64(MsmSmmuState *s, unsigned bank)
{
    return s->aarch64 && (s->regs[SMMU_CBA2R(bank) / 4] & CBA2R_VA64);
}

static bool smmu_is_stage2(MsmSmmuState *s, unsigned bank)
{
    return s->aarch64 &&
           CBAR_TYPE(s->regs[SMMU_CBAR(bank) / 4]) == CBAR_TYPE_STAGE2;
}

/* AArch64 tables with pages of 4 KiB; only the lower half of addresses */
static bool smmu_walk64(MsmSmmuState *s, unsigned bank, hwaddr addr,
                        hwaddr *out, uint32_t *mask)
{
    bool stage2 = smmu_is_stage2(s, bank);
    uint32_t tcr = *smmu_bank_reg(s, bank, CB_TTBCR);
    int bits = 64 - TCR_T0SZ(tcr);
    int level = 4 - DIV_ROUND_UP(bits - 12, 9);
    bool first = true;
    hwaddr table = ((uint64_t)*smmu_bank_reg(s, bank, CB_TTBR0 + 4) << 32 |
                    *smmu_bank_reg(s, bank, CB_TTBR0)) &
                   MAKE_64BIT_MASK(0, 48) & ~1ULL;

    if (TCR_TG0(tcr) || bits > 48 || bits < 25) {
        qemu_log_mask(LOG_UNIMP, "%s: tables of TCR 0x%x\n", TYPE_MSM_SMMU,
                      tcr);
        return false;
    }
    if ((!stage2 && (tcr & TCR_EPD0)) || addr >> bits) {
        return false;
    }
    if (stage2) {
        /* It may start a level later, with several tables in a row */
        level = 2 - TCR_SL0(tcr);
        if (level < 0 || bits - (12 + 9 * (3 - level)) > 13) {
            return false;
        }
    }
    for (; level <= 3; level++) {
        int shift = 12 + 9 * (3 - level);
        uint64_t desc = address_space_ldq_le(
            &address_space_memory,
            table + extract64(addr, shift, first ? 13 : 9) * 8,
            MEMTXATTRS_UNSPECIFIED, NULL);
        hwaddr next = desc & MAKE_64BIT_MASK(12, 36);

        if (!(desc & 1) || (level == 3 && !(desc & 2)) ||
            (level == 0 && !(desc & 2))) {
            return false;
        }
        if (level == 3 || !(desc & 2)) {
            *mask = MAKE_64BIT_MASK(0, shift);
            *out = (next & ~(hwaddr)*mask) | (addr & *mask);
            return true;
        }
        table = next;
        first = false;
    }
    return false;
}

/* Walk the tables of a bank. *mask is set to the size of the page, minus 1 */
static bool smmu_walk(MsmSmmuState *s, unsigned bank, hwaddr addr,
                      hwaddr *out, uint32_t *mask)
{
    uint32_t ttbcr = *smmu_bank_reg(s, bank, CB_TTBCR);
    unsigned n = TTBCR_N(ttbcr);
    uint32_t table, desc;

    if (smmu_is_va64(s, bank)) {
        return smmu_walk64(s, bank, addr, out, mask);
    }
    if (addr >> 32) {
        return false;
    }
    if (ttbcr & TTBCR_EAE) {
        qemu_log_mask(LOG_UNIMP, "%s: long descriptors\n", TYPE_MSM_SMMU);
        return false;
    }
    if (n && addr >> (32 - n)) {
        table = *smmu_bank_reg(s, bank, CB_TTBR1) & 0xffffc000;
        desc = smmu_read_desc(table + (addr >> 20) * 4);
    } else {
        table = *smmu_bank_reg(s, bank, CB_TTBR0) &
                MAKE_64BIT_MASK(14 - n, 18 + n);
        desc = smmu_read_desc(table + (addr >> 20) * 4);
    }
    switch (desc & 3) {
    case 1:
        desc = smmu_read_desc((desc & 0xfffffc00) +
                              extract32(addr, 12, 8) * 4);
        switch (desc & 3) {
        case 0:
            return false;
        case 1:
            *mask = 0xffff;
            break;
        default:
            *mask = 0xfff;
            break;
        }
        break;
    case 2:
        *mask = desc & BIT(18) ? 0xffffff : 0xfffff;
        break;
    default:
        return false;
    }
    *out = (desc & ~*mask) | (addr & *mask);
    return true;
}

/* What software gets when it asks for a translation */
static void smmu_look_up(MsmSmmuState *s, unsigned bank, hwaddr addr)
{
    uint32_t mask;
    hwaddr out;

    if (smmu_walk(s, bank, addr & ~0xfffULL, &out, &mask)) {
        *smmu_bank_reg(s, bank, CB_PAR) = out & ~0xfff;
        *smmu_bank_reg(s, bank, CB_PAR + 4) = out >> 32;
    } else {
        *smmu_bank_reg(s, bank, CB_PAR) = PAR_FAULT;
        *smmu_bank_reg(s, bank, CB_PAR + 4) = 0;
    }
}

static IOMMUTLBEntry smmu_translate(IOMMUMemoryRegion *iommu, hwaddr addr,
                                    IOMMUAccessFlags flag, int iommu_idx)
{
    MsmSmmuStream *stream = MSM_SMMU_STREAM(iommu);
    MsmSmmuState *s = stream->smmu;
    IOMMUTLBEntry entry = {
        .target_as = &address_space_memory,
        .iova = addr & ~0xfffULL,
        .translated_addr = addr & ~0xfffULL,
        .addr_mask = 0xfff,
        .perm = IOMMU_RW,
    };
    uint32_t mask;
    hwaddr out;
    unsigned bank;
    uint32_t cbar;
    bool ok;
    int i;

    if (s->regs[SMMU_CR0 / 4] & CR0_CLIENTPD) {
        return entry;
    }
    for (i = 0; i < NUM_MAPPINGS; i++) {
        uint32_t smr = s->regs[SMMU_SMR(i) / 4];

        if ((smr & SMR_VALID) &&
            !((SMR_ID(smr) ^ stream->id) & ~SMR_MASK(smr) & 0x7fff)) {
            break;
        }
    }
    /* A stream nobody has configured passes, as before any set-up */
    if (i == NUM_MAPPINGS) {
        return entry;
    }
    if (S2CR_TYPE(s->regs[SMMU_S2CR(i) / 4]) == S2CR_TYPE_BYPASS) {
        return entry;
    }
    bank = S2CR_BANK(s->regs[SMMU_S2CR(i) / 4]);
    if (S2CR_TYPE(s->regs[SMMU_S2CR(i) / 4]) != S2CR_TYPE_TRANSLATE ||
        bank >= s->num_banks) {
        entry.perm = IOMMU_NONE;
        return entry;
    }
    /* With both stages, the second translates what the first gives */
    if (!(*smmu_bank_reg(s, bank, CB_SCTLR) & SCTLR_M)) {
        out = addr;
        ok = true;
    } else {
        ok = smmu_walk(s, bank, addr, &out, &mask);
    }
    cbar = s->regs[SMMU_CBAR(bank) / 4];
    if (ok && s->aarch64 && CBAR_TYPE(cbar) == CBAR_TYPE_NESTED &&
        CBAR_STAGE2_BANK(cbar) < s->num_banks &&
        (*smmu_bank_reg(s, CBAR_STAGE2_BANK(cbar), CB_SCTLR) & SCTLR_M)) {
        bank = CBAR_STAGE2_BANK(cbar);
        addr = out;
        ok = smmu_walk(s, bank, addr, &out, &mask);
    }
    if (!ok) {
        /* The display and the GPU come here without the big lock */
        BQL_LOCK_GUARD();

        entry.perm = IOMMU_NONE;
        if (flag != IOMMU_NONE &&
            !(*smmu_bank_reg(s, bank, CB_FSR) & FSR_FAULTS)) {
            *smmu_bank_reg(s, bank, CB_FSR) |= FSR_TRANSLATION;
            *smmu_bank_reg(s, bank, CB_FAR) = addr;
            if (s->aarch64) {
                *smmu_bank_reg(s, bank, CB_FAR + 4) = addr >> 32;
            }
            *smmu_bank_reg(s, bank, CB_FSYNR0) = 0;
            smmu_update_irq(s);
        }
        qemu_log_mask(LOG_GUEST_ERROR, "%s: stream 0x%x: no translation for "
                      "0x%" HWADDR_PRIx "\n", TYPE_MSM_SMMU, stream->id, addr);
        return entry;
    }
    entry.translated_addr = out & ~0xfffULL;
    return entry;
}

static uint64_t smmu_read(void *opaque, hwaddr addr, unsigned size)
{
    MsmSmmuState *s = opaque;

    if (addr >= s->bank_offset) {
        switch (addr % BANK_SIZE) {
        case CB_TLBSTATUS:
        case CB_ATSR:
            return 0;                   /* Never busy */
        }
        return s->regs[addr / 4];
    }
    switch (addr & 0x3ff) {             /* Secure and non-secure alias */
    case SMMU_TLBGSTATUS:
        if (addr < 0x800) {
            return 0;
        }
        break;
    case SMMU_IDR0:
        if (addr == SMMU_IDR0) {
            /* Later chips: stage 2, and how many bits a stream number has */
            return IDR0_VALUE | (s->aarch64 ? IDR0_LATER : 0);
        }
        break;
    case SMMU_IDR2:
        if (addr == SMMU_IDR2 && s->aarch64) {
            return IDR2_AARCH64;
        }
        break;
    case SMMU_IDR1:
        if (addr == SMMU_IDR1) {
            return (ctz32(s->bank_offset / BANK_SIZE) - 1) <<
                   IDR1_BANK_PAGES_SHIFT | s->num_banks;
        }
        break;
    }
    return s->regs[addr / 4];
}

static void smmu_write(void *opaque, hwaddr addr, uint64_t value,
                       unsigned size)
{
    MsmSmmuState *s = opaque;
    unsigned bank = (addr - s->bank_offset) / BANK_SIZE;

    if (addr >= s->bank_offset) {
        switch (addr % BANK_SIZE) {
        case CB_FSR:
            s->regs[addr / 4] &= ~value;
            smmu_update_irq(s);
            return;
        case CB_ATS1PR:
            s->regs[addr / 4] = value;
            /* A 64-bit address arrives in two halves */
            if (!smmu_is_va64(s, bank)) {
                smmu_look_up(s, bank, value);
            }
            return;
        case CB_ATS1PR + 4:
            if (smmu_is_va64(s, bank)) {
                smmu_look_up(s, bank, value << 32 | s->regs[addr / 4 - 1]);
            }
            return;
        }
    }
    s->regs[addr / 4] = value;
    if (addr >= s->bank_offset && addr % BANK_SIZE == CB_SCTLR) {
        smmu_update_irq(s);
    }
}

static const MemoryRegionOps smmu_ops = {
    .read = smmu_read,
    .write = smmu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 8,
    },
    .impl = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

MemoryRegion *msm_smmu_add_stream(MsmSmmuState *s, const char *name,
                                  uint32_t stream_id)
{
    MsmSmmuStream *stream = g_new0(MsmSmmuStream, 1);

    assert(s->num_streams < MSM_SMMU_MAX_STREAMS);
    memory_region_init_iommu(stream, sizeof(*stream), TYPE_MSM_SMMU_STREAM,
                             OBJECT(s), name,
                             s->aarch64 ? 1ULL << 48 : 4ULL << 30);
    stream->smmu = s;
    stream->id = stream_id;
    s->stream[s->num_streams++] = stream;
    return MEMORY_REGION(stream);
}

static void smmu_reset_hold(Object *obj, ResetType type)
{
    MsmSmmuState *s = MSM_SMMU(obj);

    memset(s->regs, 0, memory_region_size(&s->iomem));
    s->regs[SMMU_CR0 / 4] = CR0_CLIENTPD;
    smmu_update_irq(s);
}

static void smmu_realize(DeviceState *dev, Error **errp)
{
    MsmSmmuState *s = MSM_SMMU(dev);
    uint64_t size = s->bank_offset + s->num_banks * BANK_SIZE;

    if (!is_power_of_2(s->bank_offset) || s->bank_offset < 2 * BANK_SIZE ||
        !s->num_banks || s->num_banks > MSM_SMMU_MAX_BANKS) {
        error_setg(errp, "%s: impossible layout", TYPE_MSM_SMMU);
        return;
    }
    s->regs = g_malloc0(size);
    s->num_regs = size / 4;
    memory_region_init_io(&s->iomem, OBJECT(dev), &smmu_ops, s, TYPE_MSM_SMMU,
                          size);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->iomem);
}

static void smmu_init(Object *obj)
{
    MsmSmmuState *s = MSM_SMMU(obj);

    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->context_irq);
    qdev_init_gpio_out_named(DEVICE(obj), s->bank_irq, "bank",
                             MSM_SMMU_MAX_BANKS);
}

static void smmu_finalize(Object *obj)
{
    g_free(MSM_SMMU(obj)->regs);
}

static const Property smmu_properties[] = {
    DEFINE_PROP_UINT32("bank-offset", MsmSmmuState, bank_offset, 0x20000),
    DEFINE_PROP_UINT32("num-banks", MsmSmmuState, num_banks, 32),
    DEFINE_PROP_BOOL("aarch64", MsmSmmuState, aarch64, false),
};

static const VMStateDescription vmstate_smmu = {
    .name = TYPE_MSM_SMMU,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_EQUAL(num_regs, MsmSmmuState),
        VMSTATE_VARRAY_UINT32(regs, MsmSmmuState, num_regs, 1,
                              vmstate_info_uint32, uint32_t),
        VMSTATE_END_OF_LIST()
    }
};

static void smmu_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->desc = "Qualcomm SMMU";
    dc->realize = smmu_realize;
    dc->vmsd = &vmstate_smmu;
    device_class_set_props(dc, smmu_properties);
    rc->phases.hold = smmu_reset_hold;
}

static void smmu_stream_class_init(ObjectClass *klass, const void *data)
{
    IOMMU_MEMORY_REGION_CLASS(klass)->translate = smmu_translate;
}

static const TypeInfo smmu_types[] = {
    {
        .name = TYPE_MSM_SMMU,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(MsmSmmuState),
        .instance_init = smmu_init,
        .instance_finalize = smmu_finalize,
        .class_init = smmu_class_init,
    },
    {
        .name = TYPE_MSM_SMMU_STREAM,
        .parent = TYPE_IOMMU_MEMORY_REGION,
        .class_init = smmu_stream_class_init,
    },
};

DEFINE_TYPES(smmu_types)

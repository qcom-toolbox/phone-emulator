/*
 * Global clock controller of the Qualcomm SM6350 and SM7225
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Software switches clocks, PLLs and power domains and waits until they
 * report that they follow. They do so at once here. No clock drives anything:
 * devices work whether theirs runs or not, and resets have no effect.
 *
 * Register offsets and PLL rates: drivers/clk/qcom/gcc-sm6350.c in Linux.
 */

#include "qemu/osdep.h"
#include "hw/misc/sm6350_gcc.h"
#include "migration/vmstate.h"
#include "qemu/bitops.h"
#include "qemu/module.h"

/* PLLs. Each processor or program that starts them has a register to vote */
#define PLL_MODE            0x00
#define PLL_MODE_OUTPUT     BIT(0)
/* Votes switch the PLL. Assumed to be set up if there is no bootloader */
#define PLL_MODE_VOTED      BIT(20)
#define PLL_MODE_ACTIVE     BIT(30)
#define PLL_MODE_LOCKED     BIT(31)
#define PLL_L_VAL           0x04
#define PLL_USER_CTL        0x0c
#define PLL_FRAC            0x38

static const uint32_t gcc_pll_votes[] = { 0x52010, 0x57010, 0x5c010 };

#define CBCR_ENABLE         BIT(0)
#define CBCR_CLK_OFF        BIT(31)
#define GDSCR_COLLAPSE      BIT(0)
#define GDSCR_POWER_ON      BIT(31)
#define RCGR_UPDATE         BIT(0)
#define STARTED_ENABLE      BIT(0)
#define STARTED_RUNS        BIT(31)

static const struct {
    uint32_t base;
    uint32_t vote;
    uint32_t l_val;             /* Multiples of 19.2 MHz */
    uint32_t frac;              /* and 65536ths of that */
    uint32_t user_ctl;          /* Dividers of the even and odd outputs */
} gcc_plls[] = {
    { 0x0000, BIT(0), 31, 0x4000, 0x3100 },     /* 600 MHz */
    /* Only used by XBL, which sets them up */
    { 0x1000, BIT(1) }, { 0x2000, BIT(2) }, { 0x3000, BIT(3) },
    { 0x4000, BIT(4) }, { 0x5000, BIT(5) }, { 0x8000, BIT(8) },
    { 0x6000, BIT(6), 40, 0, 0x100 },           /* 768 MHz */
    { 0x7000, BIT(7), 42, 0, 0 },               /* 806.4 MHz */
};

/* Dividers for what the 600 MHz give to the GPU and to the NPU: 1 means half */
static const uint32_t gcc_half[] = { 0x4514c, 0x4ce00 };

static const uint32_t gcc_gdscs[] = {
    0x1a004, 0x3a004, 0xb7040, 0xb7044,
    0x40004,                    /* Used by XBL; its purpose is not known */
};

/*
 * Started by bit 0, and running once bit 31 is set. The always-on processor
 * uses these; what they are is not known.
 */
static const uint32_t gcc_started[] = { 0xb9060 };

/*
 * Clock gates with their own switch. The others follow votes in shared
 * registers, or are not waited for, and always report that they run.
 */
static const uint32_t gcc_branches[] = {
    0x1101c, 0x17004, 0x17008, 0x1700c, 0x17014, 0x17018, 0x1701c, 0x17020,
    0x17028, 0x1702c, 0x17030, 0x17034, 0x17070, 0x1a00c, 0x1a014, 0x1a018,
    0x1a050, 0x1a054, 0x20004, 0x20008, 0x23004, 0x23008, 0x2300c, 0x30008,
    0x37000, 0x38000, 0x39000, 0x3a00c, 0x3a034, 0x3a09c, 0x3a0a4, 0x3a0ac,
    0x3e010, 0x3e014, 0x45004, 0x45014, 0x4b004, 0x4b008, 0x4b03c, 0x4c004,
    0x4d008, 0x4d00c, 0x8c000, 0x8c010,
};

/* Clock sources, which take over a new setting on command. Some only in XBL */
static const uint32_t gcc_sources[] = {
    0x10008, 0x1014c, 0x10288, 0x11034, 0x11160, 0x14010, 0x1a01c, 0x1a034,
    0x1a060, 0x2000c, 0x21148, 0x21278, 0x213a8, 0x214d8, 0x21608, 0x21738,
    0x22018, 0x22148, 0x22278, 0x223a8, 0x224d8, 0x22608, 0x23010, 0x29030,
    0x2b010, 0x2d03c, 0x2d168, 0x2d2a4, 0x2d3d0, 0x30014, 0x3015c, 0x37004,
    0x38004, 0x39004, 0x3a01c, 0x3a048, 0x3a060, 0x3a0b0, 0x3e02c, 0x41010,
    0x4114c, 0x42010, 0x4501c, 0x4b00c, 0x4b024,
};

static bool gcc_find(const uint32_t *list, size_t len, uint32_t addr)
{
    for (size_t i = 0; i < len; i++) {
        if (list[i] == addr) {
            return true;
        }
    }
    return false;
}

static bool gcc_pll_on(Sm6350GccState *s, int i)
{
    uint32_t mode = s->regs[(gcc_plls[i].base + PLL_MODE) / 4];

    if (!(mode & PLL_MODE_VOTED)) {
        return mode & PLL_MODE_OUTPUT;
    }
    for (int j = 0; j < ARRAY_SIZE(gcc_pll_votes); j++) {
        if (s->regs[gcc_pll_votes[j] / 4] & gcc_plls[i].vote) {
            return true;
        }
    }
    return false;
}

static uint64_t gcc_read(void *opaque, hwaddr addr, unsigned size)
{
    Sm6350GccState *s = opaque;
    uint32_t val = s->regs[addr / 4];

    for (int i = 0; i < ARRAY_SIZE(gcc_plls); i++) {
        if (addr == gcc_plls[i].base + PLL_MODE && gcc_pll_on(s, i)) {
            return val | PLL_MODE_ACTIVE | PLL_MODE_LOCKED;
        }
    }
    if (gcc_find(gcc_gdscs, ARRAY_SIZE(gcc_gdscs), addr)) {
        return val & GDSCR_COLLAPSE ? val : val | GDSCR_POWER_ON;
    }
    if (gcc_find(gcc_started, ARRAY_SIZE(gcc_started), addr)) {
        return val & STARTED_ENABLE ? val | STARTED_RUNS : val;
    }
    if (gcc_find(gcc_branches, ARRAY_SIZE(gcc_branches), addr)) {
        return val & CBCR_ENABLE ? val : val | CBCR_CLK_OFF;
    }
    return val;
}

static void gcc_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    Sm6350GccState *s = opaque;

    if (gcc_find(gcc_gdscs, ARRAY_SIZE(gcc_gdscs), addr)) {
        val &= ~GDSCR_POWER_ON;
    } else if (gcc_find(gcc_branches, ARRAY_SIZE(gcc_branches), addr)) {
        val &= ~CBCR_CLK_OFF;
    } else if (gcc_find(gcc_sources, ARRAY_SIZE(gcc_sources), addr)) {
        val &= ~RCGR_UPDATE;
    }
    s->regs[addr / 4] = val;
}

static const MemoryRegionOps gcc_ops = {
    .read = gcc_read,
    .write = gcc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void gcc_reset_hold(Object *obj, ResetType type)
{
    Sm6350GccState *s = SM6350_GCC(obj);

    memset(s->regs, 0, sizeof(s->regs));
    for (int i = 0; i < ARRAY_SIZE(gcc_plls); i++) {
        s->regs[(gcc_plls[i].base + PLL_MODE) / 4] = PLL_MODE_VOTED;
        s->regs[(gcc_plls[i].base + PLL_L_VAL) / 4] = gcc_plls[i].l_val;
        s->regs[(gcc_plls[i].base + PLL_FRAC) / 4] = gcc_plls[i].frac;
        s->regs[(gcc_plls[i].base + PLL_USER_CTL) / 4] = gcc_plls[i].user_ctl;
    }
    for (int i = 0; i < ARRAY_SIZE(gcc_half); i++) {
        s->regs[gcc_half[i] / 4] = 1;
    }
    for (int i = 0; i < ARRAY_SIZE(gcc_gdscs); i++) {
        s->regs[gcc_gdscs[i] / 4] = GDSCR_COLLAPSE;
    }
}

static void gcc_init(Object *obj)
{
    Sm6350GccState *s = SM6350_GCC(obj);

    memory_region_init_io(&s->iomem, obj, &gcc_ops, s, TYPE_SM6350_GCC,
                          SM6350_GCC_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
}

static const VMStateDescription gcc_vmstate = {
    .name = TYPE_SM6350_GCC,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, Sm6350GccState, SM6350_GCC_SIZE / 4),
        VMSTATE_END_OF_LIST()
    },
};

static void gcc_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "SM6350 global clock controller";
    dc->vmsd = &gcc_vmstate;
    RESETTABLE_CLASS(klass)->phases.hold = gcc_reset_hold;
}

static const TypeInfo gcc_types[] = {
    {
        .name = TYPE_SM6350_GCC,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Sm6350GccState),
        .instance_init = gcc_init,
        .class_init = gcc_class_init,
    },
};

DEFINE_TYPES(gcc_types)

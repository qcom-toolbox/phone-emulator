/*
 * Qualcomm MSM8916 Global Clock Controller (GCC)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Models the handshakes that software polls: PLL lock, branch clock status,
 * clock generator updates and power domain status. Clock rates are not
 * modelled, and devices keep working when their clock is off.
 *
 * Register offsets come from the mainline Linux driver
 * (drivers/clk/qcom/gcc-msm8916.c).
 */

#include "qemu/osdep.h"
#include "hw/misc/msm8916_gcc.h"
#include "hw/core/irq.h"
#include "migration/vmstate.h"
#include "qemu/bitops.h"
#include "qemu/module.h"

#define GPLL_ENA_VOTE           0x45000
/* The boot loader and the RPM vote for PLLs here */
#define RPM_GPLL_ENA_VOTE       0x36000
#define BRANCH_ENA_VOTE         0x45004
#define BLSP1_UART2_APPS_CBCR   0x0302c
/* TrustZone and the RPM have their own copies, with the same layout */
#define TZ_BRANCH_ENA_VOTE      0x13014
#define RPM_BRANCH_ENA_VOTE     0x36004
/* The RPM's copy of the votes at 0x4500c */
#define RPM_SMMU_ENA_VOTE       0x3600c
/* The Redmi 2's SBL1 requests a memory frequency change here */
#define BIMC_MISC               0x31018
/*
 * Frequency counter for a selected clock. The clocks it is used for, those of
 * the wireless subsystem, never run here: it always counts zero.
 */
#define FRQ_MEASURE_CTL         0x74004
#define   FRQ_MEASURE_START         BIT(20)
#define FRQ_MEASURE_STATUS      0x74008
#define   FRQ_MEASURE_DONE          BIT(25)
#define BIMC_MISC_SWITCH        BIT(9)

/* PLL mode register: bypass off and reset released */
#define PLL_MODE_ON             0x6
#define PLL_STATUS_ACTIVE       BIT(17)
#define PLL_STATUS_LOCKED       BIT(16)

#define CMD_RCGR_UPDATE         BIT(0)
#define CBCR_ENABLE             BIT(0)
#define CBCR_CLK_OFF            BIT(31)
#define GDSCR_SW_COLLAPSE       BIT(0)
#define OXILI_GX_GDSCR          0x5901c
#define GDSCR_PWR_ON            BIT(31)

static const struct {
    uint32_t mode;
    uint32_t status;
    uint32_t vote;
} gcc_plls[] = {
    { 0x21000, 0x2101c, BIT(0) },   /* gpll0 */
    { 0x20000, 0x2001c, BIT(1) },   /* gpll1 */
    { 0x4a000, 0x4a01c, BIT(2) },   /* gpll2 */
    { 0x23000, 0x2301c, BIT(3) },   /* bimc_pll */
};

/* Clock generator command registers */
static const uint32_t gcc_rcgs[] = {
    0x0200c, 0x02024, 0x02044, 0x03000, 0x03014, 0x03034, 0x04000,
    0x04024, 0x05000, 0x05024, 0x06000, 0x06024, 0x07000, 0x07024,
    0x08004, 0x09004, 0x0a004, 0x1207c, 0x16004, 0x1c010, 0x1c034,
    0x1c054, 0x1c06c, 0x1c084, 0x1c09c, 0x26004, 0x27000, 0x2900c,
    0x2902c, 0x29048, 0x29064, 0x2d010, 0x2e004, 0x30018, 0x31004, 0x31028,
    0x3300c,
    0x32004, 0x41010, 0x42004, 0x43004, 0x44010, 0x46000, 0x4c000,
    0x4d000, 0x4d014, 0x4d02c, 0x4d044, 0x4d05c, 0x4e000, 0x4e020,
    0x4f000, 0x4f020, 0x51000, 0x52000, 0x53000, 0x54000, 0x55000,
    0x57000, 0x58000, 0x58018, 0x59000, 0x5a000,
};

/* Branch clocks switched on by bit 0 of their own register */
static const uint32_t gcc_branches[] = {
    0x02004, 0x02008, 0x0203c, 0x0300c, 0x03010, 0x0302c, 0x0401c,
    0x04020, 0x0501c, 0x05020, 0x0601c, 0x06020, 0x0701c, 0x07020,
    0x08000, 0x09000, 0x0a000, 0x1c000, 0x1c004, 0x1c024, 0x1c028,
    0x1c04c, 0x1c050, 0x1c068, 0x1c080, 0x1c098, 0x1c0b0, 0x31024,
    0x31040, 0x41004, 0x41008, 0x4102c, 0x42018, 0x4201c, 0x43018,
    0x4301c, 0x44004, 0x4400c, 0x49000, 0x49004, 0x4c01c, 0x4c020,
    0x4c024, 0x4d07c, 0x4d080, 0x4d084, 0x4d088, 0x4d090, 0x4d094,
    0x4d098, 0x4e01c, 0x4e03c, 0x4e040, 0x4e048, 0x4e050, 0x4e058,
    0x4f01c, 0x4f03c, 0x4f040, 0x4f048, 0x4f050, 0x4f058, 0x50004,
    0x51018, 0x5101c, 0x52018, 0x53018, 0x54018, 0x55018, 0x56004,
    0x5600c, 0x57020, 0x57024, 0x57028, 0x58038, 0x5803c, 0x58040,
    0x58044, 0x58048, 0x58050, 0x59020, 0x59024, 0x59028, 0x5a014,
};

/* Branch clocks that can also be switched on through a shared vote register */
static const struct {
    uint32_t cbcr;
    uint32_t vote_reg;
    uint32_t vote;
} gcc_voted_branches[] = {
    { 0x01004, BRANCH_ENA_VOTE, BIT(9) },
    { 0x01008, BRANCH_ENA_VOTE, BIT(10) },
    { 0x12014, 0x4500c, BIT(5) },
    { 0x12018, 0x4500c, BIT(1) },
    { 0x1201c, 0x4500c, BIT(4) },
    { 0x12020, 0x4500c, BIT(2) },
    { 0x12034, 0x4500c, BIT(10) },
    { 0x12038, 0x4500c, BIT(12) },
    { 0x1203c, 0x4500c, BIT(9) },
    { 0x12044, 0x4500c, BIT(13) },
    { 0x13004, BRANCH_ENA_VOTE, BIT(8) },
    { 0x1300c, BRANCH_ENA_VOTE, BIT(7) },
    { 0x1601c, BRANCH_ENA_VOTE, BIT(2) },
    { 0x16020, BRANCH_ENA_VOTE, BIT(1) },
    { 0x16024, BRANCH_ENA_VOTE, BIT(0) },
};

/* Power domains */
static const uint32_t gcc_gdscs[] = {
    0x4c018, 0x4d078, 0x5701c, 0x58034, 0x5901c,
};

static bool reg_in(const uint32_t *list, size_t n, uint32_t addr)
{
    for (size_t i = 0; i < n; i++) {
        if (list[i] == addr) {
            return true;
        }
    }
    return false;
}

static uint64_t gcc_read(void *opaque, hwaddr addr, unsigned size)
{
    Msm8916GccState *s = opaque;
    uint32_t val = s->regs[addr / 4];

    for (int i = 0; i < ARRAY_SIZE(gcc_plls); i++) {
        if (addr == gcc_plls[i].status) {
            uint32_t votes = s->regs[GPLL_ENA_VOTE / 4] |
                             s->regs[RPM_GPLL_ENA_VOTE / 4];
            bool on = (votes & gcc_plls[i].vote) ||
                      (s->regs[gcc_plls[i].mode / 4] & PLL_MODE_ON) ==
                      PLL_MODE_ON;

            val &= ~(PLL_STATUS_ACTIVE | PLL_STATUS_LOCKED);
            return on ? val | PLL_STATUS_ACTIVE | PLL_STATUS_LOCKED : val;
        }
    }
    for (int i = 0; i < ARRAY_SIZE(gcc_voted_branches); i++) {
        if (addr == gcc_voted_branches[i].cbcr) {
            uint32_t votes = s->regs[gcc_voted_branches[i].vote_reg / 4];
            bool on;

            if (gcc_voted_branches[i].vote_reg == BRANCH_ENA_VOTE) {
                votes |= s->regs[TZ_BRANCH_ENA_VOTE / 4] |
                         s->regs[RPM_BRANCH_ENA_VOTE / 4];
            } else {
                votes |= s->regs[RPM_SMMU_ENA_VOTE / 4];
            }
            on = (val & CBCR_ENABLE) || (votes & gcc_voted_branches[i].vote);
            return on ? val & ~CBCR_CLK_OFF : val | CBCR_CLK_OFF;
        }
    }
    if (addr == FRQ_MEASURE_STATUS) {
        return s->regs[FRQ_MEASURE_CTL / 4] & FRQ_MEASURE_START
               ? FRQ_MEASURE_DONE : 0;
    }
    if (reg_in(gcc_branches, ARRAY_SIZE(gcc_branches), addr)) {
        return val & CBCR_ENABLE ? val & ~CBCR_CLK_OFF : val | CBCR_CLK_OFF;
    }
    if (reg_in(gcc_gdscs, ARRAY_SIZE(gcc_gdscs), addr)) {
        return val & GDSCR_SW_COLLAPSE ? val & ~GDSCR_PWR_ON
                                       : val | GDSCR_PWR_ON;
    }
    return val;
}

static void gcc_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    Msm8916GccState *s = opaque;

    if (reg_in(gcc_rcgs, ARRAY_SIZE(gcc_rcgs), addr)) {
        /* The new configuration takes effect at once */
        value &= ~CMD_RCGR_UPDATE;
    } else if (addr == BIMC_MISC) {
        value &= ~BIMC_MISC_SWITCH;
    }
    if (addr == BLSP1_UART2_APPS_CBCR && !(value & CBCR_ENABLE) &&
        (s->regs[addr / 4] & CBCR_ENABLE)) {
        /* SBL1 switches off its console last: used to start the RPM */
        qemu_irq_pulse(s->sbl_done);
    }
    if (addr == OXILI_GX_GDSCR && (value & GDSCR_SW_COLLAPSE)) {
        qemu_irq_pulse(s->gpu_off);
    }
    s->regs[addr / 4] = value;
}

static const MemoryRegionOps gcc_ops = {
    .read = gcc_read,
    .write = gcc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static void gcc_reset_hold(Object *obj, ResetType type)
{
    Msm8916GccState *s = MSM8916_GCC(obj);

    /*
     * Everything starts switched off. On hardware the boot ROM and SBL have
     * already enabled some clocks by the time aboot runs.
     */
    memset(s->regs, 0, sizeof(s->regs));
    for (int i = 0; i < ARRAY_SIZE(gcc_gdscs); i++) {
        s->regs[gcc_gdscs[i] / 4] = GDSCR_SW_COLLAPSE;
    }
}

static void gcc_init(Object *obj)
{
    Msm8916GccState *s = MSM8916_GCC(obj);

    memory_region_init_io(&s->iomem, obj, &gcc_ops, s, TYPE_MSM8916_GCC,
                          MSM8916_GCC_MMIO_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    qdev_init_gpio_out(DEVICE(obj), &s->sbl_done, 1);
    qdev_init_gpio_out_named(DEVICE(obj), &s->gpu_off, MSM8916_GCC_GPU_OFF, 1);
}

static const VMStateDescription vmstate_gcc = {
    .name = TYPE_MSM8916_GCC,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, Msm8916GccState, MSM8916_GCC_MMIO_SIZE / 4),
        VMSTATE_END_OF_LIST()
    }
};

static void gcc_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->desc = "Qualcomm MSM8916 global clock controller";
    dc->vmsd = &vmstate_gcc;
    rc->phases.hold = gcc_reset_hold;
}

static const TypeInfo gcc_types[] = {
    {
        .name = TYPE_MSM8916_GCC,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Msm8916GccState),
        .instance_init = gcc_init,
        .class_init = gcc_class_init,
    },
};

DEFINE_TYPES(gcc_types)

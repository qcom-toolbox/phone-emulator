/*
 * MSM8916 configuration blocks without a behavioural model
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The boot firmware programs memory controllers, protection units, PLLs and
 * bus arbiters whose effect is invisible to software. Their registers just
 * keep what is written. The few that software waits for, or that identify
 * the chip, are listed in msm8916_fixed[].
 */

#include "qemu/osdep.h"
#include "hw/core/irq.h"
#include "hw/misc/msm8916_regs.h"
#include "hw/misc/live_property.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "qemu/bitops.h"
#include "qemu/guest-random.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "system/address-spaces.h"
#include "target/arm/arm-powerctl.h"
#include "target/arm/cpu.h"

#define PRNG_BASE           0x00022000
#define PRNG_DATA           (PRNG_BASE + 0x0)
#define PRNG_STATUS         (PRNG_BASE + 0x4)

#define TSENS_BASE          0x004a8000
#define TSENS_NUM_SENSORS   6
#define TSENS_INT_CTRL      (TSENS_BASE + 0x1000)
#define   TSENS_INT_ENABLE      BIT(0)
#define TSENS_LIMITS(n)     (TSENS_BASE + 0x1004 + 4 * (n))
#define   TSENS_LOWER_MASKED    BIT(20)
#define   TSENS_UPPER_MASKED    BIT(21)
#define TSENS_STATUS(n)     (TSENS_BASE + 0x1030 + 4 * (n))
#define   TSENS_BELOW_LOWER     BIT(11)
#define   TSENS_ABOVE_UPPER     BIT(12)
#define TSENS_TRDY          (TSENS_BASE + 0x105c)

/*
 * Memory controller. Commands to the memory chips go through one register
 * whose command bits clear when done; the top bits select the rank.
 */
#define BIMC_CONFIG_INFO_0  0x00401020
#define BIMC_CONFIG(addr_width, data_width, slaves, masters) \
    ((addr_width) << 24 | (data_width) << 16 | (slaves) << 8 | (masters))
#define DDR_INIT_STATUS     0x00448450
#define DDR_DPE_STATUS      0x0044c08c
#define DDR_COMMAND         0x0044d020
#define DDR_COMMAND_RANKS   0xf0000000
#define DDR_COMMAND_SLEEP   BIT(15)
#define DDR_COMMAND_WAKE    BIT(13)
#define DDR_STATUS          0x0044d074
#define DDR_STATUS_ASLEEP   BIT(1)

/* One command/address lane, then four data lanes */
#define DDR_PHY_BASE        0x00480000
#define DDR_PHY_DONE1(n)    (DDR_PHY_BASE + 0x070 + (n) * 0x800)
#define DDR_PHY_DONE2(n)    (DDR_PHY_BASE + 0x0d0 + (n) * 0x800)
#define DDR_PHY_IO_STATUS   (DDR_PHY_BASE + 0x0f4)

/* Clock source of the application cores */
#define A53_RCG_CMD         0x0b011050

/* PLL of the application cores */
#define A53PLL_MODE         0x0b016000
#define A53PLL_MODE_ON      0x6
#define A53PLL_STATUS       0x0b01601c
#define A53PLL_LOCKED       BIT(16)

/* Signals to the other processors */
#define APCS_IPC            0x0b011008

/* Where the application cores start instead of in the boot ROM */
#define APCS_BOOT_REMAP     0x0b010004
#define BOOT_REMAP_ENABLE   BIT(0)
#define BOOT_ROM_BASE       0x00100000

/* Power and reset of application core n */
/* From the "cpu-sleep-status" node of the phone's device tree */
#define CPU_PWR_STATUS(n)   (0x0b088008 + (n) * 0x10000)
#define   CPU_PWR_ASLEEP        BIT(18)
#define CPU_PWR_CTL(n)      (0x0b088004 + (n) * 0x10000)
#define   CPU_PWR_CLAMP     BIT(0)
#define   CPU_PWR_RESETS    (BIT(4) | BIT(5))
#define   CPU_PWR_UP        BIT(7)
/* Version of the blocks that sequence the power of the cores and L2 (SAW2) */
#define SAW2_VERSION(n)     (0x0b089fd0 + (n) * 0x10000)
#define SAW2_L2_VERSION     0x0b012fd0
#define SAW2_VERSION_3_0    0x30000000
/*
 * Sequence for a core that waits for an interrupt. The mode bit is only set
 * by kernels for the sequences that switch the core off (observed).
 */
#define SAW2_SPM_CTL(n)     (0x0b089030 + (n) * 0x10000)
#define   SPM_CTL_EN            BIT(0)
#define   SPM_CTL_POWER_DOWN    BIT(16)
#define WAKE_POLL_NS        (50 * SCALE_US)
/*
 * How much of the block exists: 32 words of sequence, as kernels that do not
 * read this register assume, 3 PMIC data registers (a guess), and the
 * connection to the PMIC, without which the Redmi 2's kernel cannot set the
 * voltage of the cores
 */
#define SAW2_ID(n)          (0x0b089004 + (n) * 0x10000)
#define SAW2_L2_ID          0x0b012004
#define SAW2_ID_VALUE       0x20000034
/* A new voltage arrives at once; it has no effect */
#define SAW2_L2_PMIC_STATUS 0x0b012014
#define SAW2_L2_VOLTAGE     0x0b01201c
#define   SAW2_VOLTAGE_MASK     0x700ff

/* TrustZone waits here for its request before the L2 cache loses power */
#define APCS_L2_REQUEST     0x0b01122c
#define APCS_L2_ACK         0x0b011230

/*
 * Power switch and clock gates of the wireless subsystem, which TrustZone
 * waits for. They look like those of the clock controller.
 */
#define WCNSS_GDSCR         0x0a21b024
#define WCNSS_CBCR1         0x0a21b030
#define WCNSS_RESET_CMD     0x0a21b120
#define WCNSS_CBCR2         0x0a21b034
#define   GDSCR_COLLAPSE        BIT(0)
#define   GDSCR_POWERED         BIT(31)
#define   CBCR_ENABLE           BIT(0)
#define   CBCR_OFF              BIT(31)

#define CPU_POWER_BASE      0x0b080000

/* The order of the blocks is part of the saved state */
enum { BLOCK_APCS, BLOCK_CPU_POWER, BLOCK_TSENS = 8 };

static const struct {
    const char *name;
    uint32_t base;
    uint32_t size;
} msm8916_blocks[] = {
    [BLOCK_APCS] = { "apcs",       0x0b010000, 0x10000 },
    [BLOCK_CPU_POWER] = { "cpu-power",  CPU_POWER_BASE, 0x40000 },
    { "apcs-idle",  0x0b008000, 0x1000 },
    { "prng",       PRNG_BASE,  0x1000 },
    { "sec-ctrl",   0x00058000, 0x8000 },
    { "bimc",       0x00400000, 0x62000 },
    { "noc",        0x00500000, 0x20000 },
    { "ddr-phy",    DDR_PHY_BASE, 0x20000 },
    [BLOCK_TSENS] = { "tsens",      TSENS_BASE, 0x2000 },
    { "spmi-cfg",   0x02000000, 0xf000 },
    { "tcsr",       0x01900000, 0x80000 },
    { "wcnss",      0x0a200000, 0x20000 },
    /*
     * Protection units (XPU) and VMID mapping tables (VMIDMT) that are not
     * inside a block above. They never refuse an access.
     */
    { "prot-cfg",   0x0002d000, 0xb000 },
    { "prot-imem",  0x00053000, 0x1000 },
    { "prot-rom",   0x001ff000, 0x1000 },
    { "prot-rpm",   0x00287000, 0x2000 },
    { "prot-mpm",   0x004a7000, 0x1000 },
    { "prot-dehr",  0x004b0000, 0x2000 },
    { "prot-ce",    0x00700000, 0x4000 },
    { "prot-tlmm",  0x01300000, 0x1000 },
    { "prot-gcc",   0x01880000, 0x2000 },
    { "prot-venus", 0x01df0000, 0x1000 },
    { "prot-mss",   0x04000000, 0x1000 },
    { "prot-blsp",  0x07880000, 0x4000 },
};

/* A read returns (stored value & ~clear) | set */
static const struct {
    uint32_t addr;
    uint32_t set;
    uint32_t clear;
} msm8916_fixed[] = {
    { PRNG_STATUS, 1, 0 },          /* Data available */
    { TSENS_TRDY, 1, 0 },           /* First measurement done */
    { A53_RCG_CMD, 0, 1 },          /* Clock update done */
    { WCNSS_RESET_CMD, 0, 1 },      /* Taken as a command that is done */
    /*
     * All bits must be set before TrustZone switches a core off, and it sets
     * the register before two of them. Taken as "idle" acknowledgements.
     */
    { 0x0b008054, 0x7fff, 0 },
    { 0x0b011204, 0xffff, 0 },
    { 0x0b01a010, 0xffff, 0 },
    { 0x0b01a020, 0x7fff, 0 },
    { DDR_PHY_IO_STATUS, BIT(18), 0 },
    { SAW2_VERSION(0), SAW2_VERSION_3_0, 0 },
    { SAW2_VERSION(1), SAW2_VERSION_3_0, 0 },
    { SAW2_VERSION(2), SAW2_VERSION_3_0, 0 },
    { SAW2_VERSION(3), SAW2_VERSION_3_0, 0 },
    { SAW2_L2_VERSION, SAW2_VERSION_3_0, 0 },
    { SAW2_ID(0), SAW2_ID_VALUE, 0 },
    { SAW2_ID(1), SAW2_ID_VALUE, 0 },
    { SAW2_ID(2), SAW2_ID_VALUE, 0 },
    { SAW2_ID(3), SAW2_ID_VALUE, 0 },
    { SAW2_L2_ID, SAW2_ID_VALUE, 0 },
    /*
     * Chip version 1.0. The Redmi 2's TrustZone only accepts family 2;
     * device 0 of that family is an inference.
     */
    { 0x0194d000, 0x20000100, 0 },
    /* Number of entries of the VMID mapping tables */
    { 0x00288020, 1, 0 },
    { 0x004b1020, 1, 0 },
    { 0x00700020, 9, 0 },
    { 0x07880020, 17, 0 },
    /* The data width is a guess */
    { BIMC_CONFIG_INFO_0, BIMC_CONFIG(32, 64, 3, 7), 0 },
    { DDR_INIT_STATUS, 0x30, 0 },
    { DDR_DPE_STATUS, 0x300000, 0 },
    /* The Redmi 2's SBL1 waits for these after starting calibration */
    { DDR_PHY_DONE1(0), 5, 0 },
    { DDR_PHY_DONE1(1), 5, 0 },
    { DDR_PHY_DONE1(2), 5, 0 },
    { DDR_PHY_DONE1(3), 5, 0 },
    { DDR_PHY_DONE1(4), 5, 0 },
    { DDR_PHY_DONE2(1), 5, 0 },
    { DDR_PHY_DONE2(2), 5, 0 },
    { DDR_PHY_DONE2(3), 5, 0 },
    { DDR_PHY_DONE2(4), 5, 0 },
};

/*
 * Protection units. Resource units (APU) protect fixed pages, memory units
 * (MPU) protect address ranges. The entry counts are the lowest that the
 * Redmi 2's TrustZone accepts.
 */
#define XPU_SIZE            0x1000

#define XPU_IDR0            0x74
#define   XPU_IDR0_LSB      16
#define   XPU_IDR0_MSB      24
#define   XPU_IDR0_TYPE     12
#define   XPU_IDR0_MULTI_VMID   (BIT(10) | BIT(11))
#define XPU_IDR1            0x78
/* The unit can also block 1 MiB pages */
#define   XPU_IDR1_BLOCKS   BIT(30)
#define   XPU_IDR1_VMIDS    32
#define XPU_IDR2            0x7c
#define   XPU_IDR2_VERSION  0x20000000

/*
 * A new range for a memory unit is prepared in one of two sets of staging
 * registers, by security domain, and takes effect with a write of 1 to the
 * entry's update register.
 */
#define XPU_STAGING(secure) ((secure) ? 0x80 : 0x00)
#define   XPU_STAGING_READ      0x08
#define   XPU_STAGING_WRITE     0x0c
#define   XPU_STAGING_START     0x10
#define   XPU_STAGING_END       0x18
#define XPU_ENTRIES         0x200
#define XPU_ENTRY_SIZE      0x80
#define   XPU_ENTRY_READ        0x00
#define   XPU_ENTRY_WRITE       0x20
#define   XPU_ENTRY_START       0x40
#define   XPU_ENTRY_END         0x48
#define   XPU_ENTRY_CONTROL     0x50
#define     XPU_ENTRY_DOMAIN    0x3
#define   XPU_ENTRY_UPDATE      0x5c

#define XPU_DDR_BASE        0x0044a000

enum { XPU_APU = 1, XPU_MPU = 2 };

static const struct {
    uint32_t base;
    uint8_t type;
    uint8_t entries;
} msm8916_xpus[] = {
    { 0x0002d000, XPU_MPU, 3 },     /* System NoC configuration */
    { 0x0002e000, XPU_MPU, 4 },     /* Peripheral NoC configuration */
    { 0x0002f000, XPU_APU, 1 },     /* Random number generator */
    { 0x00033000, XPU_MPU, 2 },     /* RPM configuration */
    { 0x00034000, XPU_MPU, 9 },     /* IOMMU */
    { 0x00035000, XPU_APU, 1 },     /* DIME */
    { 0x00036000, XPU_APU, 1 },     /* GPS */
    { 0x00037000, XPU_MPU, 9 },     /* QDSP */
    { 0x00053000, XPU_MPU, 3 },     /* Internal memory */
    { 0x0005f000, XPU_APU, 10 },    /* Security control */
    { 0x001ff000, XPU_MPU, 3 },     /* Boot ROM */
    { 0x00287000, XPU_APU, 2 },     /* RPM */
    { XPU_DDR_BASE, XPU_MPU, 25 },  /* DDR */
    { 0x004a7000, XPU_APU, 11 },    /* MPM */
    { 0x004b0000, XPU_APU, 2 },     /* DEHR */
    { 0x00702000, XPU_APU, 13 },    /* Crypto DMA */
    { 0x01300000, XPU_MPU, 8 },     /* TLMM */
    { 0x01880000, XPU_APU, 32 },    /* GCC */
    { 0x01936000, XPU_APU, 16 },    /* TCSR */
    { 0x01df0000, XPU_APU, 3 },     /* Video */
    { 0x0200e000, XPU_MPU, 16 },    /* PMIC arbiter */
    { 0x04000000, XPU_APU, 5 },     /* Modem */
    { 0x07882000, XPU_APU, 15 },    /* BLSP DMA */
    { 0x0a21f000, XPU_APU, 2 },     /* Wireless */
};

static bool xpu_id_read(uint32_t addr, uint32_t *val)
{
    for (int i = 0; i < ARRAY_SIZE(msm8916_xpus); i++) {
        if (msm8916_xpus[i].base != (addr & ~(XPU_SIZE - 1))) {
            continue;
        }
        switch (addr & (XPU_SIZE - 1)) {
        case XPU_IDR0:
            *val = (msm8916_xpus[i].entries - 1) |
                   msm8916_xpus[i].type << XPU_IDR0_TYPE |
                   XPU_IDR0_MULTI_VMID |
                   12 << XPU_IDR0_LSB | 31 << XPU_IDR0_MSB;
            return true;
        case XPU_IDR1:
            *val = XPU_IDR1_VMIDS - 1;
            if (msm8916_xpus[i].base == XPU_DDR_BASE) {
                *val |= XPU_IDR1_BLOCKS;
            }
            return true;
        case XPU_IDR2:
            *val = XPU_IDR2_VERSION;
            return true;
        }
        break;
    }
    return false;
}

/* @regs are the registers of the page with @addr */
static bool xpu_update(uint32_t addr, uint32_t value, uint32_t *regs)
{
    uint32_t offset = addr & (XPU_SIZE - 1);

    if (value != 1 || offset < XPU_ENTRIES ||
        offset % XPU_ENTRY_SIZE != XPU_ENTRY_UPDATE) {
        return false;
    }
    for (int i = 0; i < ARRAY_SIZE(msm8916_xpus); i++) {
        if (msm8916_xpus[i].base == (addr & ~(XPU_SIZE - 1)) &&
            msm8916_xpus[i].type == XPU_MPU) {
            uint32_t *entry = &regs[(offset - XPU_ENTRY_UPDATE) / 4];
            uint32_t *staging = &regs[XPU_STAGING(entry[XPU_ENTRY_CONTROL / 4] &
                                                  XPU_ENTRY_DOMAIN) / 4];

            entry[XPU_ENTRY_READ / 4] = staging[XPU_STAGING_READ / 4];
            entry[XPU_ENTRY_WRITE / 4] = staging[XPU_STAGING_WRITE / 4];
            entry[XPU_ENTRY_START / 4] = staging[XPU_STAGING_START / 4];
            entry[XPU_ENTRY_END / 4] = staging[XPU_STAGING_END / 4];
            return true;
        }
    }
    return false;
}

/* The sequencer of the core will remove the power when the core waits */
static bool core_sleep_armed(Msm8916RegsState *s, int core)
{
    uint32_t spm = s->block[BLOCK_CPU_POWER].regs[(SAW2_SPM_CTL(core) -
                                                   CPU_POWER_BASE) / 4];

    return (spm & SPM_CTL_EN) && (spm & SPM_CTL_POWER_DOWN);
}

static bool core_asleep(Msm8916RegsState *s, CPUState *cs)
{
    return cs->halted && core_sleep_armed(s, cs->cpu_index) &&
           arm_is_secure(&ARM_CPU(cs)->env);
}

static const LiveProperty msm8916_regs_live[] = {
    { "temperature", "Temperature of the processors in degrees Celsius",
      offsetof(Msm8916RegsState, temperature), -30, 120, 40 },
};

/* Status of a temperature sensor, with its measurement in the lowest bits */
static uint32_t tsens_status(Msm8916RegsState *s, int sensor)
{
    uint32_t limits = s->block[BLOCK_TSENS].regs[(TSENS_LIMITS(sensor) -
                                                  TSENS_BASE) / 4];
    /*
     * The fuses hold no calibration. Software then assumes that a sensor
     * shows 500 at 30 degrees, and 3.2 more with each degree.
     */
    uint32_t code = (s->temperature * 32 + 4040 + 5) / 10;

    /* Sensors that nobody has set limits for stay quiet */
    if (!limits) {
        return code;
    }
    return code | (code <= extract32(limits, 0, 10) ? TSENS_BELOW_LOWER : 0) |
           (code >= extract32(limits, 10, 10) ? TSENS_ABOVE_UPPER : 0);
}

static void tsens_update(Msm8916RegsState *s)
{
    uint32_t *regs = s->block[BLOCK_TSENS].regs;
    bool raised = false;

    for (int i = 0; i < TSENS_NUM_SENSORS; i++) {
        uint32_t limits = regs[(TSENS_LIMITS(i) - TSENS_BASE) / 4];
        uint32_t status = tsens_status(s, i);

        raised |= ((status & TSENS_BELOW_LOWER) &&
                   !(limits & TSENS_LOWER_MASKED)) ||
                  ((status & TSENS_ABOVE_UPPER) &&
                   !(limits & TSENS_UPPER_MASKED));
    }
    qemu_set_irq(s->tsens_irq, raised &&
                 (regs[(TSENS_INT_CTRL - TSENS_BASE) / 4] & TSENS_INT_ENABLE));
}

static void msm8916_regs_changed(Object *obj, const LiveProperty *prop)
{
    tsens_update(MSM8916_REGS(obj));
}

static uint64_t msm8916_regs_read(void *opaque, hwaddr offset, unsigned size)
{
    Msm8916RegsBlock *b = opaque;
    uint32_t addr = msm8916_blocks[b->index].base + offset;
    uint32_t val = b->regs[offset / 4];

    if (addr == PRNG_DATA) {
        qemu_guest_getrandom_nofail(&val, sizeof(val));
        return val;
    }
    for (int i = 0; i < ARRAY_SIZE(msm8916_fixed); i++) {
        if (msm8916_fixed[i].addr == (addr & ~3)) {
            val = (val & ~msm8916_fixed[i].clear) | msm8916_fixed[i].set;
        }
    }
    if (xpu_id_read(addr & ~3, &val)) {
        return val >> (offset % 4 * 8);
    }
    if (addr == A53PLL_STATUS && (b->regs[(A53PLL_MODE - 0x0b010000) / 4] &
                                  A53PLL_MODE_ON) == A53PLL_MODE_ON) {
        val |= A53PLL_LOCKED;
    }
    if (addr >= TSENS_STATUS(0) && addr < TSENS_STATUS(TSENS_NUM_SENSORS)) {
        val = tsens_status(b->parent, (addr - TSENS_STATUS(0)) / 4);
    }
    if (addr == SAW2_L2_PMIC_STATUS) {
        val = b->regs[(SAW2_L2_VOLTAGE - 0x0b010000) / 4] & SAW2_VOLTAGE_MASK;
    }
    if (addr == WCNSS_GDSCR) {
        val = (val & ~GDSCR_POWERED) |
              (val & GDSCR_COLLAPSE ? 0 : GDSCR_POWERED);
    }
    if (addr == WCNSS_CBCR1 || addr == WCNSS_CBCR2) {
        val = (val & ~CBCR_OFF) | (val & CBCR_ENABLE ? 0 : CBCR_OFF);
    }
    if (addr == APCS_L2_ACK) {
        val |= b->regs[(APCS_L2_REQUEST - 0x0b010000) / 4];
    }
    for (int i = 0; i < MSM8916_REGS_NUM_CORES; i++) {
        CPUState *cs = arm_get_cpu_by_id(i);

        if (addr == CPU_PWR_STATUS(i) && cs &&
            (core_asleep(b->parent, cs) ||
             extract32(b->parent->slept, i, 1))) {
            val |= CPU_PWR_ASLEEP;
            b->parent->slept &= ~BIT(i);
        }
    }
    qemu_log_mask(LOG_UNIMP, "%s: read  0x%08x = 0x%08x\n",
                  msm8916_blocks[b->index].name, addr, val);
    return val >> (offset % 4 * 8);
}

static void core_start(Msm8916RegsState *s, int core)
{
    uint32_t remap = s->block[BLOCK_APCS].regs[(APCS_BOOT_REMAP -
                                                0x0b010000) / 4];
    uint32_t entry = remap & BOOT_REMAP_ENABLE ? remap & ~0xfff
                                               : BOOT_ROM_BASE;
    CPUState *cs = arm_get_cpu_by_id(core);

    arm_set_cpu_on(core, entry, 0, 3,
                   arm_feature(&ARM_CPU(cs)->env, ARM_FEATURE_AARCH64));
}

/*
 * TrustZone switches a core off by arming its power sequencer and waiting for
 * an interrupt. The core then loses its state and starts again from reset.
 * That it was off can only be seen now that it wakes up, so that is when the
 * state is thrown away. Runs on the core itself.
 *
 * Switching a real core off and on takes some time, here it takes none if an
 * interrupt is already waiting. Linux looks for the sleep of a core that it
 * unplugs every 100 microseconds, without a limit, so keep it to be seen once.
 */
static void core_wake(CPUState *cs, run_on_cpu_data data)
{
    Msm8916RegsState *s = data.host_ptr;
    ARMCPU *cpu = ARM_CPU(cs);

    /* The interrupt may have gone away since this was queued */
    if (cpu->power_state == PSCI_ON && extract32(s->wake, cs->cpu_index, 1) &&
        core_asleep(s, cs)) {
        s->slept |= BIT(cs->cpu_index);
        cpu->power_state = PSCI_OFF;
        core_start(s, cs->cpu_index);
    }
}

/* A core may be told to wake up when it is about to wait: keep looking */
static void core_wake_check(void *opaque)
{
    Msm8916RegsState *s = opaque;
    bool again = false;

    for (int core = 0; core < MSM8916_REGS_NUM_CORES; core++) {
        CPUState *cs = arm_get_cpu_by_id(core);

        if (cs && extract32(s->wake, core, 1) && core_sleep_armed(s, core)) {
            async_run_on_cpu(cs, core_wake, RUN_ON_CPU_HOST_PTR(s));
            again = true;
        }
    }
    if (again) {
        timer_mod(s->wake_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                                 WAKE_POLL_NS);
    }
}

static void msm8916_regs_wake(void *opaque, int n, int level)
{
    Msm8916RegsState *s = opaque;

    s->wake = deposit32(s->wake, n, 1, !!level);
    if (level && !timer_pending(s->wake_timer)) {
        core_wake_check(s);
    }
}

/* A secondary core leaves reset once it is powered and no longer isolated */
static void core_power_update(Msm8916RegsState *s, int core, uint32_t ctl)
{
    if (core && arm_get_cpu_by_id(core) && (ctl & CPU_PWR_UP) &&
        !(ctl & (CPU_PWR_CLAMP | CPU_PWR_RESETS))) {
        core_start(s, core);
    }
}

static void msm8916_regs_write(void *opaque, hwaddr offset, uint64_t value,
                               unsigned size)
{
    Msm8916RegsBlock *b = opaque;

    qemu_log_mask(LOG_UNIMP, "%s: write 0x%08x = 0x%08x\n",
                  msm8916_blocks[b->index].name,
                  (uint32_t)(msm8916_blocks[b->index].base + offset),
                  (uint32_t)value);
    if (xpu_update(msm8916_blocks[b->index].base + offset, value,
                   &b->regs[(offset & ~(XPU_SIZE - 1)) / 4])) {
        return;
    }
    switch (msm8916_blocks[b->index].base + offset) {
    case CPU_PWR_CTL(0):
    case CPU_PWR_CTL(1):
    case CPU_PWR_CTL(2):
    case CPU_PWR_CTL(3):
        core_power_update(b->parent, (offset >> 16), value);
        break;
    case SAW2_SPM_CTL(0):
    case SAW2_SPM_CTL(1):
    case SAW2_SPM_CTL(2):
    case SAW2_SPM_CTL(3): {
        int core = (offset >> 16) & 3;

        /* What follows is not the last sleep any more */
        b->parent->slept &= ~BIT(core);
        /*
         * TrustZone does not even wait if an interrupt is pending for the
         * core. Linux masks interrupts while it unplugs a core, tries again
         * for ever, and another core waits just as long to see it sleep. On
         * the phone the interrupt has only microseconds to come before the
         * first sleep instead of after it; count the attempt as that sleep.
         */
        if ((value & SPM_CTL_EN) && (value & SPM_CTL_POWER_DOWN) &&
            extract32(b->parent->wake, core, 1)) {
            b->parent->slept |= BIT(core);
        }
        break;
    }
    case APCS_IPC:
        for (int i = 0; i < MSM8916_REGS_NUM_IPCS; i++) {
            if (value & BIT(i)) {
                qemu_irq_pulse(b->parent->ipc[i]);
            }
        }
        return;
    case DDR_COMMAND: {
        uint32_t *status = &b->regs[(DDR_STATUS - 0x00400000) / 4];

        if (value & DDR_COMMAND_SLEEP) {
            *status |= DDR_STATUS_ASLEEP;
        } else if (value & DDR_COMMAND_WAKE) {
            *status &= ~DDR_STATUS_ASLEEP;
        }
        value &= DDR_COMMAND_RANKS;
        break;
    }
    }
    b->regs[offset / 4] = value;
    if (b->index == BLOCK_TSENS) {
        tsens_update(b->parent);
    }
}

static const MemoryRegionOps msm8916_regs_ops = {
    .read = msm8916_regs_read,
    .write = msm8916_regs_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 8,
    },
    /* Fuses are also read as pairs */
    .impl.max_access_size = 4,
};

static void msm8916_regs_reset_hold(Object *obj, ResetType type)
{
    Msm8916RegsState *s = MSM8916_REGS(obj);

    for (int i = 0; i < ARRAY_SIZE(msm8916_blocks); i++) {
        memset(s->block[i].regs, 0, msm8916_blocks[i].size);
    }
    s->slept = 0;
}

static void msm8916_regs_reset_exit(Object *obj, ResetType type)
{
    tsens_update(MSM8916_REGS(obj));
}

static void msm8916_regs_realize(DeviceState *dev, Error **errp)
{
    Msm8916RegsState *s = MSM8916_REGS(dev);

    QEMU_BUILD_BUG_ON(ARRAY_SIZE(msm8916_blocks) > MSM8916_REGS_BLOCKS);
    for (int i = 0; i < ARRAY_SIZE(msm8916_blocks); i++) {
        memory_region_add_subregion_overlap(get_system_memory(),
                                            msm8916_blocks[i].base,
                                            &s->block[i].iomem, -500);
    }
}

static void msm8916_regs_init(Object *obj)
{
    Msm8916RegsState *s = MSM8916_REGS(obj);

    live_properties_init(obj, msm8916_regs_live,
                         ARRAY_SIZE(msm8916_regs_live));
    qdev_init_gpio_out(DEVICE(obj), s->ipc, MSM8916_REGS_NUM_IPCS);
    qdev_init_gpio_out_named(DEVICE(obj), &s->tsens_irq, MSM8916_REGS_TSENS,
                             1);
    qdev_init_gpio_in_named(DEVICE(obj), msm8916_regs_wake, MSM8916_REGS_WAKE,
                            MSM8916_REGS_NUM_CORES);
    s->wake_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, core_wake_check, s);
    for (int i = 0; i < ARRAY_SIZE(msm8916_blocks); i++) {
        Msm8916RegsBlock *b = &s->block[i];

        b->parent = s;
        b->index = i;
        b->regs = g_malloc0(msm8916_blocks[i].size);
        b->words = msm8916_blocks[i].size / 4;
        memory_region_init_io(&b->iomem, obj, &msm8916_regs_ops, b,
                              msm8916_blocks[i].name, msm8916_blocks[i].size);
    }
}

static void msm8916_regs_finalize(Object *obj)
{
    Msm8916RegsState *s = MSM8916_REGS(obj);

    for (int i = 0; i < ARRAY_SIZE(msm8916_blocks); i++) {
        g_free(s->block[i].regs);
    }
    timer_free(s->wake_timer);
}

static const VMStateDescription vmstate_msm8916_regs_block = {
    .name = TYPE_MSM8916_REGS "/block",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_EQUAL(words, Msm8916RegsBlock),
        VMSTATE_VARRAY_UINT32(regs, Msm8916RegsBlock, words, 1,
                              vmstate_info_uint32, uint32_t),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_msm8916_regs = {
    .name = TYPE_MSM8916_REGS,
    .version_id = 3,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(block, Msm8916RegsState, MSM8916_REGS_BLOCKS, 1,
                             vmstate_msm8916_regs_block, Msm8916RegsBlock),
        VMSTATE_UINT32(wake, Msm8916RegsState),
        VMSTATE_TIMER_PTR(wake_timer, Msm8916RegsState),
        VMSTATE_UINT32_V(slept, Msm8916RegsState, 2),
        VMSTATE_INT32_V(temperature, Msm8916RegsState, 3),
        VMSTATE_END_OF_LIST()
    }
};

static void msm8916_regs_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->desc = "Qualcomm MSM8916 configuration registers";
    dc->realize = msm8916_regs_realize;
    dc->vmsd = &vmstate_msm8916_regs;
    /* Reason: maps itself into system memory */
    dc->user_creatable = false;
    rc->phases.hold = msm8916_regs_reset_hold;
    rc->phases.exit = msm8916_regs_reset_exit;
    live_properties_add(klass, msm8916_regs_live,
                        ARRAY_SIZE(msm8916_regs_live), msm8916_regs_changed);
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
}

static const TypeInfo msm8916_regs_types[] = {
    {
        .name = TYPE_MSM8916_REGS,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Msm8916RegsState),
        .instance_init = msm8916_regs_init,
        .instance_finalize = msm8916_regs_finalize,
        .class_init = msm8916_regs_class_init,
    },
};

DEFINE_TYPES(msm8916_regs_types)

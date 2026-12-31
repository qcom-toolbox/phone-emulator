/*
 * Runs 64-bit EL1 and EL0 code of a TCG CPU on the Mac's own processor
 *
 * TCG stays in charge: devices, interrupts, EL2 and EL3 are its own. Before
 * each block of EL1 or EL0 code it calls m4_run(), which copies the registers
 * to a CPU of Apple's hypervisor and lets that run until it cannot go on. Then
 * TCG executes the one instruction that was in the way.
 *
 * A small helper in the hypervisor's EL2 gives us the traps that Apple's
 * interface does not have. It hands every exception to us with an SMC.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/main-loop.h"
#include "qemu/timer.h"
#include "qemu/host-utils.h"
#include "qemu/units.h"
#include "cpu.h"
#include "internals.h"
#include "cpregs.h"
#include "hw/core/cpu.h"
#include "system/reset.h"
#include "exec/cputlb.h"
#include "exec/hwaddr.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "accel/tcg/cpu-ops.h"
#include "accel/tcg/cpu-hw.h"
#include <libfdt.h>
#include <setjmp.h>
#include <Hypervisor/Hypervisor.h>
#include <mach/mach_time.h>

#define MAX_CPUS        16
#define HELPER_BASE     0xf00000000ULL  /* Nothing of the phone is there */
#define HELPER_FLUSH    0x800
#define HELPER_FLUSH1   0x820
#define HELPER_COUNT    0x840
#define PAGE            0x1000

/* Flushes of EL1's and EL0's translations, and of the phone's hypervisor's */
#define STAGE1      (ARMMMUIdxBit_E10_0 | ARMMMUIdxBit_E10_1 | \
                     ARMMMUIdxBit_E10_1_PAN)
#define STAGE2      (ARMMMUIdxBit_Stage2 | ARMMMUIdxBit_Stage2_S)

#define HCR_TRAPS   (HCR_TIDCP | HCR_TSC | HCR_TID3 | HCR_TID1 | HCR_TACR | \
                     HCR_TWI | HCR_TTLB | HCR_RW)
/* What the phone's hypervisor sets and the hardware may do for it */
#define HCR_KEPT    (HCR_VM | HCR_SWIO | HCR_PTW | HCR_FB | HCR_BSU_MASK | \
                     HCR_DC | HCR_TVM | HCR_TRVM | HCR_TTLB | HCR_TSW | \
                     HCR_TPCP | HCR_TPU | HCR_TDZ | HCR_CD | HCR_ID)

/*
 * TLBI instructions of EL1: the helper executes them, and counts that. TCG
 * forgets its translations if the count is another one when it goes on. If it
 * already does for some CPU, the instruction ends when that CPU knows the count.
 */
#define HELPER_TLBI     0x900
#define HELPER_DATA     0x4000
#define MAX_HELPER      0x600

typedef struct QEMU_ALIGNED(256) {
    uint64_t x[4];              /* X0-X3 while the helper is at work */
    uint64_t total;             /* TLBI of this CPU */
    uint64_t in_tcg;            /* Address of m4_shared.in_tcg, for the helper */
    /* The same for one group of ASIDs each, and first those for all ASIDs */
    uint64_t count[1 + 128];
} HelperCPU;

typedef struct {
    HelperCPU cpu[MAX_CPUS];
    /* 0, or 0x80 | the group of the ASID that TCG has translations for */
    uint8_t in_tcg[MAX_CPUS] QEMU_ALIGNED(256);
} HelperData;

QEMU_BUILD_BUG_ON(sizeof(HelperData) > 0x8000);
QEMU_BUILD_BUG_ON(offsetof(HelperCPU, total) != 32);
QEMU_BUILD_BUG_ON(offsetof(HelperCPU, count) != 48);

static HelperData *shared;

extern const char m4_helper_start[], m4_helper_end[];
__asm__(
    ".text\n"
    ".p2align 3\n"
    "_m4_helper_start:\n"
    "    stp x0, x1, [sp]\n"
    "    stp x2, x3, [sp, #16]\n"
    "    mrs x0, esr_el2\n"
    "    lsr x1, x0, #26\n"
    "    cmp x1, #0x18\n"
    "    b.ne 9f\n"
    /* op0 = 1, op1 = 0, CRn = 8 */
    "    ubfx x1, x0, #10, #12\n"
    "    and x1, x1, #0xfffffffffffffc7f\n"
    "    cmp x1, #0x408\n"
    "    b.ne 9f\n"
    /* CRm = 3 for all CPUs, 7 for this one */
    "    ubfx x2, x0, #1, #4\n"
    "    and x1, x2, #0xfffffffffffffffb\n"
    "    cmp x1, #3\n"
    "    b.ne 9f\n"
    "    ubfx x3, x0, #17, #3\n"
    "    and x2, x2, #4\n"
    "    add x3, x3, x2, lsl #1\n"
    "    ubfx x1, x0, #5, #5\n"
    "    adr x2, 1f\n"
    "    add x2, x2, x1, lsl #3\n"
    "    br x2\n"
    "1:\n"
    "    ldr x1, [sp, #0]\n    b 2f\n"
    "    ldr x1, [sp, #8]\n    b 2f\n"
    "    ldr x1, [sp, #16]\n    b 2f\n"
    "    ldr x1, [sp, #24]\n    b 2f\n"
    "    mov x1, x4\n    b 2f\n"
    "    mov x1, x5\n    b 2f\n"
    "    mov x1, x6\n    b 2f\n"
    "    mov x1, x7\n    b 2f\n"
    "    mov x1, x8\n    b 2f\n"
    "    mov x1, x9\n    b 2f\n"
    "    mov x1, x10\n    b 2f\n"
    "    mov x1, x11\n    b 2f\n"
    "    mov x1, x12\n    b 2f\n"
    "    mov x1, x13\n    b 2f\n"
    "    mov x1, x14\n    b 2f\n"
    "    mov x1, x15\n    b 2f\n"
    "    mov x1, x16\n    b 2f\n"
    "    mov x1, x17\n    b 2f\n"
    "    mov x1, x18\n    b 2f\n"
    "    mov x1, x19\n    b 2f\n"
    "    mov x1, x20\n    b 2f\n"
    "    mov x1, x21\n    b 2f\n"
    "    mov x1, x22\n    b 2f\n"
    "    mov x1, x23\n    b 2f\n"
    "    mov x1, x24\n    b 2f\n"
    "    mov x1, x25\n    b 2f\n"
    "    mov x1, x26\n    b 2f\n"
    "    mov x1, x27\n    b 2f\n"
    "    mov x1, x28\n    b 2f\n"
    "    mov x1, x29\n    b 2f\n"
    "    mov x1, x30\n    b 2f\n"
    "    mov x1, xzr\n    b 2f\n"
    "2:  adr x2, 4f\n"
    "    add x2, x2, x3, lsl #3\n"
    "    br x2\n"
    "4:\n"
    "    tlbi vmalle1is\n    b 3f\n"
    "    tlbi vae1is, x1\n    b 3f\n"
    "    tlbi aside1is, x1\n    b 3f\n"
    "    tlbi vaae1is, x1\n    b 3f\n"
    "    b 9f\n    nop\n"
    "    tlbi vale1is, x1\n    b 3f\n"
    "    b 9f\n    nop\n"
    "    tlbi vaale1is, x1\n    b 3f\n"
    "    tlbi vmalle1\n    b 3f\n"
    "    tlbi vae1, x1\n    b 3f\n"
    "    tlbi aside1, x1\n    b 3f\n"
    "    tlbi vaae1, x1\n    b 3f\n"
    "    b 9f\n    nop\n"
    "    tlbi vale1, x1\n    b 3f\n"
    "    b 9f\n    nop\n"
    "    tlbi vaale1, x1\n    b 3f\n"
    "3:  dsb ish\n"
    /* The group: 0 for operations without an ASID */
    "    and x0, x3, #7\n"
    "    mov x2, #0x26\n"
    "    lsr x2, x2, x0\n"
    "    ubfx x1, x1, #48, #7\n"
    "    add x1, x1, #1\n"
    "    tst x2, #1\n"
    "    csel x1, xzr, x1, eq\n"
    "    add x2, sp, #48\n"
    "    ldr x0, [x2, x1, lsl #3]\n"
    "    add x0, x0, #1\n"
    "    str x0, [x2, x1, lsl #3]\n"
    "    ldr x0, [sp, #32]\n"
    "    add x0, x0, #1\n"
    "    str x0, [sp, #32]\n"
    "    dsb sy\n"
    "    ldr x2, [sp, #40]\n"
    "    ldp x2, x3, [x2]\n"
    "    cbz x1, 5f\n"
    /* Is one of these bytes our group? */
    "    sub x1, x1, #1\n"
    "    orr x1, x1, #0x80\n"
    "    mov x0, #0x0101010101010101\n"
    "    mul x1, x1, x0\n"
    "    eor x2, x2, x1\n"
    "    eor x3, x3, x1\n"
    "    sub x1, x2, x0\n"
    "    bic x1, x1, x2\n"
    "    tst x1, #0x8080808080808080\n"
    "    b.ne 9f\n"
    "    sub x1, x3, x0\n"
    "    bic x1, x1, x3\n"
    "    tst x1, #0x8080808080808080\n"
    "    b.ne 9f\n"
    "    b 6f\n"
    "5:  orr x0, x2, x3\n"
    "    cbnz x0, 9f\n"
    "6:\n"
    "    mrs x1, elr_el2\n"
    "    add x1, x1, #4\n"
    "    msr elr_el2, x1\n"
    "    ldp x2, x3, [sp, #16]\n"
    "    ldp x0, x1, [sp]\n"
    "    eret\n"
    "9:  ldp x2, x3, [sp, #16]\n"
    "    ldp x0, x1, [sp]\n"
    "    .inst 0xd40000e3\n"           /* smc #7: LTO knows no EL3 */
    "_m4_helper_end:\n"
);

typedef struct {
    /* TCG's translations are from after these: of all, and of their group */
    uint64_t tlbi_seen, tlbi_count;
    unsigned tlbi_group;
    bool tcg_long;
    bool ready;
    hv_vcpu_t fd;
    hv_vcpu_exit_t *exit;
    bool irq, fiq, timer_masked;
    bool entry;                 /* Linux has not read a 32-bit state yet */
    bool software;              /* Until Linux has started a 32-bit program */
    uint64_t hcr;
    uint64_t runs, by_class[64], direct[64], canceled, timer, flushes, flushes1,
             tcg_flushes, programs32, given_up, tlbis;
} M4CPU;

static M4CPU m4_cpus[MAX_CPUS];
static uint32_t *helper;
/* For tests: print numbers; run also what is not Linux */
static bool stats, everything;
static int64_t stats_at;

#define CHECK(x) do { hv_return_t r_ = (x); if (r_ != HV_SUCCESS) {         \
        error_report("m4: %s: 0x%x", #x, r_); abort(); } } while (0)

static const struct {
    hv_sys_reg_t reg;
    size_t offset;
} m4_regs[] = {
#define R(name, field) { HV_SYS_REG_##name, offsetof(CPUARMState, field) }
    R(SCTLR_EL1, cp15.sctlr_el[1]),
    R(CPACR_EL1, cp15.cpacr_el1),
    R(TTBR0_EL1, cp15.ttbr0_el[1]),
    R(TTBR1_EL1, cp15.ttbr1_el[1]),
    R(TCR_EL1, cp15.tcr_el[1]),
    R(MAIR_EL1, cp15.mair_el[1]),
    R(ESR_EL1, cp15.esr_el[1]),
    R(FAR_EL1, cp15.far_el[1]),
    R(VBAR_EL1, cp15.vbar_el[1]),
    R(CONTEXTIDR_EL1, cp15.contextidr_el[1]),
    R(TPIDR_EL0, cp15.tpidr_el[0]),
    R(TPIDRRO_EL0, cp15.tpidrro_el[0]),
    R(TPIDR_EL1, cp15.tpidr_el[1]),
    R(PAR_EL1, cp15.par_el[1]),
    R(CNTKCTL_EL1, cp15.c14_cntkctl),
    R(ELR_EL1, elr_el[1]),
    R(SP_EL0, sp_el[0]),
    R(SP_EL1, sp_el[1]),
#undef R
};

static uint64_t get_sys(M4CPU *m, hv_sys_reg_t reg)
{
    uint64_t val;

    CHECK(hv_vcpu_get_sys_reg(m->fd, reg, &val));
    return val;
}

static void set_sys(M4CPU *m, hv_sys_reg_t reg, uint64_t val)
{
    CHECK(hv_vcpu_set_sys_reg(m->fd, reg, val));
}

static void m4_region(MemoryRegionSection *section, bool add)
{
    MemoryRegion *mr = section->mr;
    uint64_t start = section->offset_within_address_space;
    uint64_t size = int128_get64(section->size);
    uint64_t skip = -start & (PAGE - 1);
    hv_return_t ret;

    if (!memory_region_is_ram(mr) || size < skip + PAGE ||
        start + size > HELPER_BASE) {
        return;
    }
    start += skip;
    size = (size - skip) & ~(uint64_t)(PAGE - 1);
    if (add) {
        void *host = memory_region_get_ram_ptr(mr) +
                     section->offset_within_region + skip;

        ret = hv_vm_map(host, start, size, HV_MEMORY_READ | HV_MEMORY_EXEC |
                        (section->readonly || mr->rom_device ? 0 :
                         HV_MEMORY_WRITE));
    } else {
        ret = hv_vm_unmap(start, size);
    }
    if (ret) {
        /* TCG does these accesses then */
        warn_report("m4: %s 0x%" PRIx64 " + 0x%" PRIx64 ": 0x%x",
                    add ? "map" : "unmap", start, size, ret);
    }
}

static void m4_region_add(MemoryListener *l, MemoryRegionSection *section)
{
    m4_region(section, true);
}

static void m4_region_del(MemoryListener *l, MemoryRegionSection *section)
{
    m4_region(section, false);
}

static MemoryListener m4_listener = {
    .name = "m4",
    .region_add = m4_region_add,
    .region_del = m4_region_del,
    .priority = MEMORY_LISTENER_PRIORITY_ACCEL,
};

/* Runs code of the helper, at EL2 with its translation off */
static void m4_help(M4CPU *m, uint64_t offset)
{
    CHECK(hv_vcpu_set_reg(m->fd, HV_REG_PC, HELPER_BASE + offset));
    CHECK(hv_vcpu_set_reg(m->fd, HV_REG_CPSR, 0x3c9));
    do {
        CHECK(hv_vcpu_run(m->fd));
    } while (m->exit->reason != HV_EXIT_REASON_EXCEPTION);
    if (m->exit->exception.syndrome >> 26 != 0x17) {
        error_report("m4: helper: 0x%" PRIx64, m->exit->exception.syndrome);
        abort();
    }
}

static void m4_create(CPUState *cs, M4CPU *m)
{
    CPUARMState *env = cpu_env(cs);
    sigset_t set;

    sigemptyset(&set);
    sigaddset(&set, SIGTRAP);
    pthread_sigmask(SIG_UNBLOCK, &set, NULL);
    CHECK(hv_vcpu_create(&m->fd, &m->exit, NULL));
    set_sys(m, HV_SYS_REG_VBAR_EL2, HELPER_BASE);
    set_sys(m, HV_SYS_REG_SP_EL2, HELPER_BASE + HELPER_DATA +
            offsetof(HelperData, cpu[cs->cpu_index]));
    shared->cpu[cs->cpu_index].in_tcg = HELPER_BASE + HELPER_DATA +
                                        offsetof(HelperData, in_tcg);
    set_sys(m, HV_SYS_REG_SCTLR_EL2, 0x30c50830);
    set_sys(m, HV_SYS_REG_CPTR_EL2, 0x33ff);
    set_sys(m, HV_SYS_REG_MDCR_EL2, 0xe60);
    set_sys(m, HV_SYS_REG_CNTHCTL_EL2, 0);
    set_sys(m, HV_SYS_REG_VPIDR_EL2, env->cp15.vpidr_el2);
    set_sys(m, HV_SYS_REG_VMPIDR_EL2, env->cp15.vmpidr_el2);
    m->hcr = -1;
    cpu_hw_flush[cs->cpu_index] = -1;
    qatomic_store_release(&m->ready, true);
}

/*
 * How far the phone's counter is behind the Mac's: the same for all CPUs, or
 * Linux sees time go backwards. It changes only when the VM was stopped.
 */
static uint64_t m4_counter_offset(void)
{
    static uint64_t shared;
    uint64_t offset = qatomic_read(&shared), before, count, found;

    do {
        before = mach_absolute_time();
        count = muldiv64(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), 24, 1000);
        found = before - count;
        if (found - offset + 240 <= 480) {
            return offset;
        }
    } while (mach_absolute_time() - before > 48);
    qatomic_set(&shared, found);
    return found;
}

static uint64_t m4_counter(void)
{
    uint64_t offset = m4_counter_offset();

    return mach_absolute_time() - offset;
}

static void m4_put(CPUState *cs, M4CPU *m, uint32_t pending)
{
    CPUARMState *env = cpu_env(cs);
    ARMGenericTimer *gt = &env->cp15.c14_timer[GTIMER_VIRT];
    uint64_t hcr = (env->cp15.hcr_el2 & HCR_KEPT) | HCR_TRAPS;
    MMUIdxMap flush;
    bool irq, fiq, mask;

    if (hcr != m->hcr) {
        set_sys(m, HV_SYS_REG_HCR_EL2, hcr);
        m->hcr = hcr;
    }
    set_sys(m, HV_SYS_REG_VTTBR_EL2, env->cp15.vttbr_el2);
    set_sys(m, HV_SYS_REG_VTCR_EL2, env->cp15.vtcr_el2);
    set_sys(m, HV_SYS_REG_CNTVOFF_EL2, env->cp15.cntvoff_el2);

    flush = cpu_hw_flush[cs->cpu_index];
    if (flush) {
        cpu_hw_flush[cs->cpu_index] = 0;
        if (flush & STAGE2) {
            /* Apple's framework builds its tables anew after this */
            m->flushes++;
            m4_help(m, HELPER_FLUSH);
        } else if (flush & STAGE1) {
            m->flushes1++;
            m4_help(m, HELPER_FLUSH1);
        }
    }

    aarch64_save_sp(env, arm_current_el(env));
    for (int i = 0; i < 31; i++) {
        CHECK(hv_vcpu_set_reg(m->fd, HV_REG_X0 + i, env->xregs[i]));
    }
    CHECK(hv_vcpu_set_reg(m->fd, HV_REG_PC, env->pc));
    CHECK(hv_vcpu_set_reg(m->fd, HV_REG_CPSR, pstate_read(env)));
    CHECK(hv_vcpu_set_reg(m->fd, HV_REG_FPCR, vfp_get_fpcr(env)));
    CHECK(hv_vcpu_set_reg(m->fd, HV_REG_FPSR, vfp_get_fpsr(env)));
    for (int i = 0; i < 32; i++) {
        hv_simd_fp_uchar16_t v;

        memcpy(&v, aa64_vfp_qreg(env, i), 16);
        CHECK(hv_vcpu_set_simd_fp_reg(m->fd, HV_SIMD_FP_REG_Q0 + i, v));
    }
    for (int i = 0; i < ARRAY_SIZE(m4_regs); i++) {
        set_sys(m, m4_regs[i].reg,
                *(uint64_t *)((char *)env + m4_regs[i].offset));
    }
    set_sys(m, HV_SYS_REG_SPSR_EL1,
            env->banked_spsr[aarch64_banked_spsr_index(1)]);

    CHECK(hv_vcpu_set_vtimer_offset(m->fd, m4_counter_offset()));
    set_sys(m, HV_SYS_REG_CNTV_CVAL_EL0, gt->cval);
    set_sys(m, HV_SYS_REG_CNTV_CTL_EL0, gt->ctl & 3);
    /* The model of the interrupt controller has it already */
    mask = (gt->ctl & 7) == 5;
    if (mask != m->timer_masked) {
        CHECK(hv_vcpu_set_vtimer_mask(m->fd, mask));
        m->timer_masked = mask;
    }

    irq = pending & CPU_INTERRUPT_HARD;
    fiq = pending & CPU_INTERRUPT_FIQ;
    if (irq || irq != m->irq) {
        CHECK(hv_vcpu_set_pending_interrupt(m->fd, HV_INTERRUPT_TYPE_IRQ, irq));
        m->irq = irq;
    }
    if (fiq || fiq != m->fiq) {
        CHECK(hv_vcpu_set_pending_interrupt(m->fd, HV_INTERRUPT_TYPE_FIQ, fiq));
        m->fiq = fiq;
    }
}

static void m4_get(CPUState *cs, M4CPU *m, bool at_el2)
{
    CPUARMState *env = cpu_env(cs);
    ARMGenericTimer *gt = &env->cp15.c14_timer[GTIMER_VIRT];
    uint64_t val, cval;
    uint64_t tables[] = {
        env->cp15.ttbr0_el[1], env->cp15.ttbr1_el[1], env->cp15.tcr_el[1],
        env->cp15.mair_el[1], env->cp15.sctlr_el[1],
    };

    for (int i = 0; i < 31; i++) {
        CHECK(hv_vcpu_get_reg(m->fd, HV_REG_X0 + i, &env->xregs[i]));
    }
    if (at_el2) {
        uint64_t pc;

        CHECK(hv_vcpu_get_reg(m->fd, HV_REG_PC, &pc));
        pc -= HELPER_BASE + HELPER_TLBI;
        if (pc >= 8 && pc < MAX_HELPER) {
            memcpy(env->xregs, shared->cpu[cs->cpu_index].x, 32);
        }
        env->pc = get_sys(m, HV_SYS_REG_ELR_EL2);
        val = get_sys(m, HV_SYS_REG_SPSR_EL2);
    } else {
        CHECK(hv_vcpu_get_reg(m->fd, HV_REG_PC, &env->pc));
        CHECK(hv_vcpu_get_reg(m->fd, HV_REG_CPSR, &val));
    }
    pstate_write(env, val);
    CHECK(hv_vcpu_get_reg(m->fd, HV_REG_FPCR, &val));
    vfp_set_fpcr(env, val);
    CHECK(hv_vcpu_get_reg(m->fd, HV_REG_FPSR, &val));
    vfp_set_fpsr(env, val);
    for (int i = 0; i < 32; i++) {
        hv_simd_fp_uchar16_t v;

        CHECK(hv_vcpu_get_simd_fp_reg(m->fd, HV_SIMD_FP_REG_Q0 + i, &v));
        memcpy(aa64_vfp_qreg(env, i), &v, 16);
    }
    for (int i = 0; i < ARRAY_SIZE(m4_regs); i++) {
        *(uint64_t *)((char *)env + m4_regs[i].offset) =
            get_sys(m, m4_regs[i].reg);
    }
    env->banked_spsr[aarch64_banked_spsr_index(1)] =
        get_sys(m, HV_SYS_REG_SPSR_EL1);
    aarch64_restore_sp(env, arm_current_el(env));
    env->exclusive_addr = -1;

    val = get_sys(m, HV_SYS_REG_CNTV_CTL_EL0) & 3;
    cval = get_sys(m, HV_SYS_REG_CNTV_CVAL_EL0);
    if (val != (gt->ctl & 3) || cval != gt->cval ||
        m->exit->reason == HV_EXIT_REASON_VTIMER_ACTIVATED) {
        bql_lock();
        gt->ctl = (gt->ctl & ~3) | val;
        gt->cval = cval;
        arm_gt_recalc_virt(env_archcpu(env));
        bql_unlock();
    }

    arm_rebuild_hflags(env);
    /* TCG's translations have no ASID, so it has to know about other tables */
    if (tables[0] != env->cp15.ttbr0_el[1] ||
        tables[1] != env->cp15.ttbr1_el[1] ||
        tables[2] != env->cp15.tcr_el[1] || tables[3] != env->cp15.mair_el[1] ||
        tables[4] != env->cp15.sctlr_el[1]) {
        tlb_flush(cs);
        cpu_hw_flush[cs->cpu_index] = 0;
        m->tcg_flushes++;
    }
}

/*
 * Apple's framework (macOS 27.2) ends the program when EL1 uses the performance
 * counters while the VM has an EL2; no trap comes first. So these instructions
 * of Linux are replaced by an HVC with a number of ours. PMUSERENR stays, as
 * cores set it before TCG lets the hardware run them.
 */
#define HVC_FIRST       0x5000
#define HVC_MAX         0x400

static uint32_t replaced[HVC_MAX];
static unsigned num_replaced;
static bool replaced_done;

static bool m4_is_counter(uint32_t insn)
{
    unsigned op1 = extract32(insn, 16, 3), crn = extract32(insn, 12, 4);
    unsigned crm = extract32(insn, 8, 4), op2 = extract32(insn, 5, 3);

    if (extract32(insn, 22, 10) != 0x354 || extract32(insn, 19, 2) != 3) {
        return false;                           /* Not MRS or MSR, op0 = 3 */
    }
    if (crn == 9 && op1 == 3 && crm == 14 && op2 == 0) {
        return false;                           /* PMUSERENR_EL0 */
    }
    if (op1 == 0 && crn == 5 && crm >= 3 && crm <= 5) {
        return true;            /* Error records (RAS), which the M4 lacks */
    }
    return (crn == 9 && crm >= 12 && crm <= 14) ||
           (crn == 14 && op1 == 3 && crm >= 8);
}

/*
 * The processor has no 32-bit EL0. Linux tests whether it is about to return to
 * a 32-bit program, for the workaround of an erratum that this phone does not
 * have:
 *     tst x22, #PSR_MODE32_BIT; b.eq 1f; nop; 1:
 * There TCG takes over.
 */
#define INSN_NOP        0xd503201f

static bool m4_is_return32(const uint32_t *insn)
{
    return insn[0] == 0xf27c02df && insn[1] == 0x54000040 &&
           insn[2] == INSN_NOP;
}

static void m4_replace_counters(CPUState *cs)
{
    CPUARMState *env = cpu_env(cs);
    AddressSpace *as = &address_space_memory;
    vaddr va = env->cp15.vbar_el[1];
    TranslateForDebugResult result;
    hwaddr base;
    uint64_t size;
    uint32_t last[3] = {};
    int returns = 0;

    if (everything ||
        !cpu_translate_for_debug(cs, va & ~(uint64_t)(PAGE - 1), &result)) {
        return;
    }
    base = result.physaddr & ~(hwaddr)(PAGE - 1);
    for (int i = 0; ; i++, base -= PAGE) {
        if (i == 0x4000) {
            warn_report("m4: no header of Linux before its vectors");
            return;
        }
        if (address_space_ldl_le(as, base + 56, MEMTXATTRS_UNSPECIFIED,
                                 NULL) == 0x644d5241) {     /* "ARMd" */
            break;
        }
    }
    size = address_space_ldq_le(as, base + 16, MEMTXATTRS_UNSPECIFIED, NULL);
    for (hwaddr a = base; a < base + MIN(size, 64 * MiB); a += 4) {
        uint32_t insn = address_space_ldl_le(as, a, MEMTXATTRS_UNSPECIFIED,
                                             NULL);

        last[0] = last[1];
        last[1] = last[2];
        last[2] = insn;
        if (m4_is_return32(last)) {
            returns++;
        }
        if ((m4_is_counter(insn) || m4_is_return32(last)) &&
            num_replaced < HVC_MAX) {
            replaced[num_replaced] = insn;
            address_space_stl_le(as, a, 0xd4000002 |
                                 (HVC_FIRST + num_replaced++) << 5,
                                 MEMTXATTRS_UNSPECIFIED, NULL);
        }
    }
    info_report("m4: Linux at 0x%" HWADDR_PRIx ", %u instructions replaced",
                base, num_replaced);
    if (returns != 1) {
        warn_report("m4: %d returns to 32-bit programs found, not 1", returns);
    }
}

/*
 * The device tree has the speed of the phone's counter, and Linux believes that
 * rather than the register. It starts with the tree's address in X21, which it
 * still has when it has set its vectors.
 */
static void m4_correct_tree(CPUState *cs, hwaddr addr)
{
    AddressSpace *as = &address_space_memory;
    uint32_t speed = env_archcpu(cpu_env(cs))->gt_cntfrq_hz;
    g_autofree void *tree = NULL;
    struct fdt_header header;
    uint32_t size;
    int done = 0;

    if (everything) {
        return;
    }
    address_space_read(as, addr, MEMTXATTRS_UNSPECIFIED, &header,
                       sizeof(header));
    size = fdt_totalsize(&header);
    if (fdt_magic(&header) == FDT_MAGIC && size <= 2 * MiB) {
        static const char *const timers[] = {
            "arm,armv8-timer", "arm,armv7-timer-mem",
        };

        tree = g_malloc(size);
        address_space_read(as, addr, MEMTXATTRS_UNSPECIFIED, tree, size);
        for (int i = 0; i < ARRAY_SIZE(timers); i++) {
            int node = fdt_node_offset_by_compatible(tree, -1, timers[i]);

            if (node >= 0 && !fdt_setprop_inplace_u32(tree, node,
                                                      "clock-frequency",
                                                      speed)) {
                done++;
            }
        }
    }
    if (done) {
        address_space_write(as, addr, MEMTXATTRS_UNSPECIFIED, tree, size);
        info_report("m4: %d timers have %u Hz", done, speed);
    } else {
        warn_report("m4: no timer in the device tree, so the phone's clock "
                    "may be wrong");
    }
}

/* Returns whether the HVC was ours. The program counter is after it. */
static bool m4_do_counter(CPUState *cs, uint64_t syndrome)
{
    CPUARMState *env = cpu_env(cs);
    unsigned n = (syndrome & 0xffff) - HVC_FIRST, rt;
    const ARMCPRegInfo *ri;
    uint32_t insn;

    if (syndrome >> 26 != 0x16 || n >= num_replaced) {
        return false;
    }
    insn = replaced[n];
    if (insn == INSN_NOP) {
        M4CPU *m = &m4_cpus[cs->cpu_index];

        m->software = true;
        m->programs32++;
        return true;
    }
    rt = extract32(insn, 0, 5);
    ri = get_arm_cp_reginfo(env_archcpu(env)->cp_regs,
                            ENCODE_AA64_CP_REG(3, extract32(insn, 16, 3),
                                               extract32(insn, 12, 4),
                                               extract32(insn, 8, 4),
                                               extract32(insn, 5, 3)));
    bql_lock();
    if (extract32(insn, 21, 1)) {
        uint64_t val = 0;

        if (ri && ri->type & ARM_CP_CONST) {
            val = ri->resetvalue;
        } else if (ri && ri->readfn) {
            val = ri->readfn(env, ri);
        } else if (ri && ri->fieldoffset) {
            val = raw_read(env, ri);
        }
        if (rt != 31) {
            env->xregs[rt] = val;
        }
    } else if (ri && !(ri->type & (ARM_CP_CONST | ARM_CP_SPECIAL_MASK))) {
        uint64_t val = rt == 31 ? 0 : env->xregs[rt];

        if (ri->writefn) {
            ri->writefn(env, ri, val);
        } else if (ri->fieldoffset) {
            raw_write(env, ri, val);
        }
    }
    bql_unlock();
    return true;
}

static void m4_print_stats(void)
{
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_HOST);

    if (!stats || now < stats_at) {
        return;
    }
    stats_at = now + 5000;
    for (int i = 0; i < MAX_CPUS; i++) {
        M4CPU *m = &m4_cpus[i];

        if (!m->ready) {
            continue;
        }
        fprintf(stderr, "m4 cpu %d: runs %" PRIu64 " canceled %" PRIu64
                " timer %" PRIu64 " flushes %" PRIu64 "+%" PRIu64 " tcg-flushes %" PRIu64
                " to-32 %" PRIu64 " given-up %" PRIu64 " tlbi %" PRIu64 "/%" PRIu64
                " traps", i, m->runs,
                m->canceled, m->timer, m->flushes, m->flushes1, m->tcg_flushes,
                m->programs32, m->given_up, m->tlbis,
                shared->cpu[i].total);
        for (int j = 0; j < 64; j++) {
            if (m->by_class[j]) {
                fprintf(stderr, " %02x:%" PRIu64, j, m->by_class[j]);
            }
        }
        fprintf(stderr, " direct");
        for (int j = 0; j < 64; j++) {
            if (m->direct[j]) {
                fprintf(stderr, " %02x:%" PRIu64, j, m->direct[j]);
            }
        }
        fprintf(stderr, "\n");
    }
}

/* The last runs of each core, printed at SIGUSR2 */
static struct { uint64_t in, out, syndrome, x0, time; uint32_t why; }
    trace[MAX_CPUS][16];

static void m4_dump(int sig)
{
    for (int c = 0; c < MAX_CPUS; c++) {
        M4CPU *m = &m4_cpus[c];

        for (int i = 0; m->ready && i < 16; i++) {
            typeof(trace[0][0]) *t = &trace[c][(m->runs + i) % 16];

            fprintf(stderr, "m4 last %d: %.6f 0x%" PRIx64 " -> 0x%" PRIx64
                    " exit %d syndrome 0x%" PRIx64 " x0 0x%" PRIx64 "\n", c,
                    t->time / 24e6, t->in, t->out, t->why, t->syndrome, t->x0);
        }
    }
}

/*
 * Programs and modules have such instructions too. The CPU is still before the
 * instruction then: leave the framework there, and TCG executes it.
 */
static __thread jmp_buf rescue;
static __thread volatile bool may_rescue;

/* Returns false if Apple's framework gave up */
static bool __attribute__((noinline)) m4_enter(M4CPU *m)
{
    if (_setjmp(rescue)) {
        return false;
    }
    may_rescue = true;
    CHECK(hv_vcpu_run(m->fd));
    may_rescue = false;
    return true;
}

/* The number of TLBI instructions that the helper has executed */
static uint64_t m4_total(void)
{
    uint64_t total = 0;

    for (int i = 0; i < MAX_CPUS; i++) {
        total += qatomic_read(&shared->cpu[i].total);
    }
    return total;
}

/* TCG goes on for this CPU: 1 for one instruction, 2 for longer */
static void m4_use_tcg(CPUState *cs, M4CPU *m, int how)
{
    CPUARMState *env = cpu_env(cs);
    uint64_t asids = env->cp15.tcr_el[1] & (1 << 22) ? env->cp15.ttbr1_el[1] :
                                                   env->cp15.ttbr0_el[1];
    unsigned group = extract64(asids, 48, 7);
    uint64_t total, count = 0;

    m->tcg_long = how == 2;
    if (qatomic_read(&shared->in_tcg[cs->cpu_index]) != (0x80 | group)) {
        qatomic_set(&shared->in_tcg[cs->cpu_index], 0x80 | group);
        smp_mb();
    }
    total = m4_total();
    smp_rmb();
    for (int i = 0; i < MAX_CPUS; i++) {
        count += qatomic_read(&shared->cpu[i].count[0]) +
                 qatomic_read(&shared->cpu[i].count[1 + group]);
    }
    if (count != m->tlbi_count || group != m->tlbi_group) {
        MMUIdxMap hw_flush = cpu_hw_flush[cs->cpu_index];

        m->tlbi_count = count;
        m->tlbi_group = group;
        m->tcg_flushes++;
        tlb_flush(cs);
        cpu_hw_flush[cs->cpu_index] = hw_flush;
    }
    qatomic_store_release(&m->tlbi_seen, total);
}

/*
 * The helper has executed a TLBI: wait until no CPU uses old translations.
 * Returns false if this CPU is asked for something meanwhile: the other one may
 * wait for that.
 */
static bool m4_wait_for_tcg(CPUState *self, uint64_t syndrome)
{
    uint64_t total = m4_total(), val = 0;
    unsigned rt = extract32(syndrome, 5, 5);
    bool all = !(0x26 >> extract32(syndrome, 17, 3) & 1);
    uint8_t group;
    CPUState *cs;

    if (rt != 31) {
        CHECK(hv_vcpu_get_reg(m4_cpus[self->cpu_index].fd, HV_REG_X0 + rt,
                              &val));
    }
    group = 0x80 | extract64(val, 48, 7);
    CPU_FOREACH(cs) {
        M4CPU *m = &m4_cpus[cs->cpu_index];
        int64_t start = 0;

        if (cs == self || cs->cpu_index >= MAX_CPUS) {
            continue;
        }
        for (int n = 0; ; n++) {
            uint8_t other = qatomic_load_acquire(&shared->in_tcg[cs->cpu_index]);

            if (!other || (!all && other != group) ||
                qatomic_load_acquire(&m->tlbi_seen) >= total) {
                break;
            }
            if (qatomic_read(&self->neg.icount_decr.u16.high)) {
                return false;
            }
            if (n % 1024 == 0) {
                if (qatomic_read(&m->tcg_long)) {
                    /* Look for requests, and so at cpu_hw_run(), soon */
                    qatomic_store_release(&cs->neg.icount_decr.u16.high, -1);
                }
                if (!start) {
                    start = get_clock();
                } else if (get_clock() - start > NANOSECONDS_PER_SECOND) {
                    warn_report_once("m4: CPU %d does not answer CPU %d",
                                     cs->cpu_index, self->cpu_index);
                    break;
                }
            }
            __asm__("yield");
        }
    }
    return true;
}

static void m4_leave(CPUState *cs)
{
    if (cs->cpu_index < MAX_CPUS) {
        qatomic_store_release(&shared->in_tcg[cs->cpu_index], 0);
    }
}

static CPUHwResult m4_run_code(CPUState *cs)
{
    CPUARMState *env = cpu_env(cs);
    M4CPU *m = &m4_cpus[cs->cpu_index];
    typeof(trace[0][0]) *t;
    uint64_t cpsr;
    uint32_t pending, reason;
    bool at_el2, given_up;

    if (arm_is_secure(env)) {
        return CPU_HW_NOT_POSSIBLE;             /* TrustZone and its programs */
    }
    if (arm_current_el(env) == 0 && !is_a64(env)) {
        m->software = false;
        return CPU_HW_NOT_POSSIBLE;
    }
    if (arm_current_el(env) == 1 && is_a64(env)) {
        uint32_t spsr = env->banked_spsr[aarch64_banked_spsr_index(1)];
        uint64_t vector = env->pc - env->cp15.vbar_el[1];

        if (vector >= 0x600 && vector < 0x800 && !(vector & 0x7f)) {
            /*
             * An exception of a 32-bit program, maybe before its first
             * instruction. The processor's SPSR_EL1 cannot hold all of a 32-bit
             * state, such as the T bit. So TCG goes on until Linux has read it,
             * to X23 after ELR_EL1 to X22. No 32-bit program can see these two.
             */
            m->software = false;
            m->entry = true;
            env->xregs[22] = env->xregs[23] = 0;
        }
        if (m->entry) {
            if (env->xregs[22] != env->elr_el[1] || env->xregs[23] != spsr) {
                return CPU_HW_ONE_BLOCK;
            }
            m->entry = false;
        }
    }
    if (m->software) {
        return CPU_HW_NOT_POSSIBLE;
    }
    if (!is_a64(env) || arm_current_el(env) > 1 ||
        env->pstate & (PSTATE_SS | PSTATE_IL) ||
        /*
         * The bootloader counts on its processor: it uses floating point right
         * after it allowed that, without an ISB. Linux has its vectors in the
         * upper half of the addresses.
         */
        (!everything && env->cp15.vbar_el[1] >> 48 != 0xffff)) {
        return CPU_HW_NOT_POSSIBLE;
    }
    if (!m->ready) {
        m4_create(cs, m);
    }
    if (!replaced_done) {
        /* Only one core runs then */
        replaced_done = true;
        m4_replace_counters(cs);
        m4_correct_tree(cs, env->xregs[21]);
    }
    /*
     * What TCG could take now has come after its last look. It may be for EL2
     * or EL3; only one that EL1 has masked is for the hardware to deliver.
     */
    pending = qatomic_read(&cs->interrupt_request);
    if (pending && !cs->cc->tcg_ops->interrupts_masked(cs, pending)) {
        return CPU_HW_AGAIN;
    }
    m4_put(cs, m, pending);
    /* A kick from now on, or after the check, ends the run at once */
    if (qatomic_read(&cs->neg.icount_decr.u16.high)) {
        return CPU_HW_AGAIN;
    }
    t = &trace[cs->cpu_index][m->runs % 16];
    t->in = env->pc;
    m4_leave(cs);
    while (true) {
        uint64_t val, syndrome;

        given_up = !m4_enter(m);
        reason = m->exit->reason;
        m->runs++;
        CHECK(hv_vcpu_get_reg(m->fd, HV_REG_CPSR, &cpsr));
        if (given_up || reason != HV_EXIT_REASON_EXCEPTION ||
            (cpsr & 0xc) != 8) {
            break;
        }
        syndrome = get_sys(m, HV_SYS_REG_ESR_EL2);
        if ((syndrome & 0xfc303c10) != 0x60102000) {
            break;
        }
        m->tlbis++;
        /* If not all have answered, it is executed again */
        val = get_sys(m, HV_SYS_REG_ELR_EL2);
        val += m4_wait_for_tcg(cs, syndrome) ? 4 : 0;
        CHECK(hv_vcpu_set_reg(m->fd, HV_REG_PC, val));
        val = get_sys(m, HV_SYS_REG_SPSR_EL2);
        CHECK(hv_vcpu_set_reg(m->fd, HV_REG_CPSR, val));
        if (qatomic_read(&cs->neg.icount_decr.u16.high)) {
            reason = HV_EXIT_REASON_CANCELED;
            cpsr = val;
            break;
        }
    }
    /* A kick can also come just when the helper was about to call us */
    at_el2 = (cpsr & 0xc) == 8;
    m4_get(cs, m, at_el2);
    m4_print_stats();
    t->out = env->pc;
    t->x0 = env->xregs[0];
    t->time = gt_get_countervalue(env);
    t->why = reason;
    t->syndrome = at_el2 ? get_sys(m, HV_SYS_REG_ESR_EL2) :
                           m->exit->exception.syndrome;

    if (at_el2 && reason != HV_EXIT_REASON_EXCEPTION &&
        t->syndrome >> 26 == 0x18) {
        /* In the helper, maybe after its work: look again */
        m->canceled++;
        return CPU_HW_AGAIN;
    }
    if (given_up) {
        m->given_up++;
        return CPU_HW_ONE_INSTRUCTION;
    }
    if (reason == HV_EXIT_REASON_VTIMER_ACTIVATED) {
        m->timer_masked = true;         /* The hypervisor does that */
    }
    switch (at_el2 ? HV_EXIT_REASON_EXCEPTION : reason) {
    case HV_EXIT_REASON_CANCELED:
        m->canceled++;
        return CPU_HW_AGAIN;
    case HV_EXIT_REASON_VTIMER_ACTIVATED:
        m->timer++;
        return CPU_HW_AGAIN;
    case HV_EXIT_REASON_EXCEPTION:
        if (at_el2) {
            uint64_t syndrome = get_sys(m, HV_SYS_REG_ESR_EL2);

            m->by_class[syndrome >> 26 & 63]++;
            if (m4_do_counter(cs, syndrome)) {
                return CPU_HW_AGAIN;
            }
        } else {
            m->direct[m->exit->exception.syndrome >> 26 & 63]++;
        }
        return CPU_HW_ONE_INSTRUCTION;
    default:
        error_report("m4: unknown exit %d", m->exit->reason);
        abort();
    }
}

static CPUHwResult m4_run(CPUState *cs)
{
    M4CPU *m = &m4_cpus[cs->cpu_index];
    CPUHwResult result = CPU_HW_NOT_POSSIBLE;

    if (cs->cpu_index < MAX_CPUS &&
        arm_feature(cpu_env(cs), ARM_FEATURE_AARCH64)) {
        result = m4_run_code(cs);
        if (result != CPU_HW_AGAIN) {
            m4_use_tcg(cs, m, result == CPU_HW_ONE_INSTRUCTION ? 1 : 2);
        }
    }
    return result;
}

/* Programs only. TCG executes little else, and that one by one: see first_insn */
static bool m4_check_code(CPUState *cs, int mmu_idx)
{
    return cs->cpu_index < MAX_CPUS && m4_cpus[cs->cpu_index].ready &&
           regime_is_user(core_to_aa64_mmu_idx(mmu_idx));
}

static void m4_kick(CPUState *cs)
{
    M4CPU *m = &m4_cpus[cs->cpu_index];

    if (qatomic_load_acquire(&m->ready)) {
        hv_vcpus_exit(&m->fd, 1);
    }
}

/*
 * Apple's framework ends the program at a register that it does not know. The
 * syndrome is somewhere on its stack.
 */
static void m4_trap(int sig, siginfo_t *info, void *context)
{
    ucontext_t *uc = context;
    uint64_t *sp = (uint64_t *)uc->uc_mcontext->__ss.__sp, last = 0;
    static int said;

    if (!stats && may_rescue) {
        may_rescue = false;
        _longjmp(rescue, 1);
    }
    for (int i = 0; i < 400; i++) {
        uint64_t v = sp[i];

        if (v >> 25 == 0x31 && v != last && said < 20) {
            said++;
            fprintf(stderr, "m4: register op0 %d op1 %d crn %d crm %d op2 %d "
                    "%s x%d (syndrome 0x%" PRIx64 ")\n", (int)(v >> 20 & 3),
                    (int)(v >> 14 & 7), (int)(v >> 10 & 15),
                    (int)(v >> 1 & 15), (int)(v >> 17 & 7),
                    v & 1 ? "read to" : "written from", (int)(v >> 5 & 31), v);
            last = v;
        }
    }
    if (may_rescue) {
        may_rescue = false;
        _longjmp(rescue, 1);
    }
    _exit(1);
}

static void m4_dump(int sig);

/* Another Linux will be loaded */
static void m4_reset(void *opaque)
{
    replaced_done = false;
    num_replaced = 0;
    for (int i = 0; i < MAX_CPUS; i++) {
        m4_cpus[i].software = m4_cpus[i].entry = false;
    }
}

static void m4_init(void)
{
    hv_vm_config_t config = hv_vm_config_create();
    uint32_t bits;
    int n = 0;

    CHECK(hv_vm_config_get_max_ipa_size(&bits));
    CHECK(hv_vm_config_set_ipa_size(config, bits));
    CHECK(hv_vm_config_set_ipa_granule(config, HV_IPA_GRANULE_4KB));
    CHECK(hv_vm_config_set_el2_enabled(config, true));
    CHECK(hv_vm_create(config));
    helper = mmap(NULL, 0x4000, PROT_READ | PROT_WRITE,
                  MAP_ANON | MAP_PRIVATE, -1, 0);
    for (n = 0; n < 0x800 / 4; n += 0x80 / 4) {
        helper[n] = 0xd40000e3;                     /* smc #7 */
    }
    n = HELPER_FLUSH / 4;
    helper[n++] = 0xd50c839f;                       /* tlbi alle1is */
    helper[n++] = 0xd5033b9f;                       /* dsb ish */
    helper[n++] = 0xd508711f;                       /* ic ialluis */
    helper[n++] = 0xd5033b9f;                       /* dsb ish */
    helper[n++] = 0xd5033fdf;                       /* isb */
    helper[n++] = 0xd4000023;                       /* smc #1 */
    n = HELPER_FLUSH1 / 4;
    helper[n++] = 0xd508831f;                       /* tlbi vmalle1is */
    helper[n++] = 0xd5033b9f;                       /* dsb ish */
    helper[n++] = 0xd508711f;                       /* ic ialluis */
    helper[n++] = 0xd5033b9f;                       /* dsb ish */
    helper[n++] = 0xd5033fdf;                       /* isb */
    helper[n++] = 0xd4000023;                       /* smc #1 */
    helper[0x400 / 4] = 0x14000000 | (HELPER_TLBI - 0x400) / 4;     /* b */
    g_assert(m4_helper_end - m4_helper_start < MAX_HELPER);
    memcpy((char *)helper + HELPER_TLBI, m4_helper_start,
           m4_helper_end - m4_helper_start);
    CHECK(hv_vm_map(helper, HELPER_BASE, 0x4000,
                    HV_MEMORY_READ | HV_MEMORY_EXEC));
    shared = mmap(NULL, 0x8000, PROT_READ | PROT_WRITE,
                  MAP_ANON | MAP_PRIVATE, -1, 0);
    CHECK(hv_vm_map(shared, HELPER_BASE + HELPER_DATA, 0x8000,
                    HV_MEMORY_READ | HV_MEMORY_WRITE));
    memory_listener_register(&m4_listener, &address_space_memory);
    qemu_register_reset(m4_reset, NULL);
    cpu_hw_run = m4_run;
    cpu_hw_kick = m4_kick;
    cpu_hw_leave = m4_leave;
    cpu_hw_counter = m4_counter;
    cpu_hw_check_code = m4_check_code;
    info_report("m4: 64-bit EL1 and EL0 run on this Mac's processor");
}

static void __attribute__((constructor)) m4_setup(void)
{
    struct sigaction sa = {
        .sa_sigaction = m4_trap,
        .sa_flags = SA_SIGINFO | SA_NODEFER,
    };

    if (getenv("FP4_M4")) {
        sigaction(SIGTRAP, &sa, NULL);
        signal(SIGUSR2, m4_dump);
    }
    cpu_hw_init = m4_init;
    stats = getenv("M4_STATS") != NULL;
    everything = getenv("M4_EVERYTHING") != NULL;
}

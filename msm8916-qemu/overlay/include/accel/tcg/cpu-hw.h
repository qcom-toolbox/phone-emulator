/*
 * A way for a target to run a TCG CPU's code on the real processor
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef ACCEL_TCG_CPU_HW_H
#define ACCEL_TCG_CPU_HW_H

#include "hw/core/cpu.h"

typedef enum {
    CPU_HW_NOT_POSSIBLE,        /* This is code for TCG */
    CPU_HW_AGAIN,               /* Look for interrupts and requests first */
    CPU_HW_ONE_BLOCK,           /* The same, but ask again after each block */
    CPU_HW_ONE_INSTRUCTION,     /* TCG has to execute the next instruction */
} CPUHwResult;

/* Set if this build has such a way; to be called before CPUs exist */
extern void (*cpu_hw_init)(void);
extern CPUHwResult (*cpu_hw_run)(CPUState *cpu);
/* The counter that the code sees there */
extern uint64_t (*cpu_hw_counter)(void);
/*
 * TCG does not see the hardware write to code. Whether to compare a page with
 * what it was before TCG executes from it, as its translations may be old.
 */
extern bool (*cpu_hw_check_code)(CPUState *cpu, int mmu_idx);
extern void (*cpu_hw_kick)(CPUState *cpu);
/* TCG executes nothing for this CPU until the next cpu_hw_run() */
extern void (*cpu_hw_leave)(CPUState *cpu);
/* By number of the CPU: what it has flushed since the last run */
extern MMUIdxMap cpu_hw_flush[16];

/* Drops the translations of a page that is not what it was at the last call */
void tb_check_phys_page(CPUState *cpu, uint64_t addr, const void *host);

#endif

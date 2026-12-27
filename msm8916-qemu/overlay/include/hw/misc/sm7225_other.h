/*
 * Registers of the Qualcomm SM7225 that no other model covers
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_SM7225_OTHER_H
#define HW_MISC_SM7225_OTHER_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_SM7225_OTHER "sm7225-other"
OBJECT_DECLARE_SIMPLE_TYPE(Sm7225OtherState, SM7225_OTHER)

#define SM7225_OTHER_SIZE   0x80000000ULL

struct Sm7225OtherState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    qemu_irq aop_start;
    qemu_irq memory_done;   /* For the always-on processor */
    uint64_t ram_size;      /* What the memory chips say */
    uint32_t oscillator;    /* What that of the memory chips counted last */
    bool rpmb_has_key;      /* The storage had one from the start */
    char *rules_file;       /* More answers, to find out what software wants */
    GHashTable *regs;       /* Address to value; only what was written */
    GHashTable *fuses;      /* Those that software blew; a reset keeps them */
    GHashTable *rules;
    GHashTable *seen;       /* Accesses that were logged already */
};

#endif

/*
 * Qualcomm SMMU (Arm SMMU architecture version 2)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_MSM_SMMU_H
#define HW_MISC_MSM_SMMU_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_MSM_SMMU "msm-smmu"
OBJECT_DECLARE_SIMPLE_TYPE(MsmSmmuState, MSM_SMMU)

#define MSM_SMMU_MAX_STREAMS    16
#define MSM_SMMU_MAX_BANKS      128

/* What a device behind the SMMU sees as memory */
#define TYPE_MSM_SMMU_STREAM "msm-smmu-stream"
OBJECT_DECLARE_SIMPLE_TYPE(MsmSmmuStream, MSM_SMMU_STREAM)

/*
 * Interrupts: one that all context banks share, and as named GPIO "bank" one
 * for each. A machine connects what its chip has.
 */
struct MsmSmmuState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    qemu_irq context_irq;
    qemu_irq bank_irq[MSM_SMMU_MAX_BANKS];
    uint32_t bank_offset;       /* Offset of the context banks */
    uint32_t num_banks;
    bool aarch64;               /* Later chips: also 64-bit tables */
    uint32_t *regs;
    uint32_t num_regs;
    MsmSmmuStream *stream[MSM_SMMU_MAX_STREAMS];
    unsigned num_streams;
};

/* After "aarch64" is set; the region covers 4 GiB, or 48 bits with it */
MemoryRegion *msm_smmu_add_stream(MsmSmmuState *s, const char *name,
                                  uint32_t stream_id);

#endif

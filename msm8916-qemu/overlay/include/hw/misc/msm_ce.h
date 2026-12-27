/*
 * Qualcomm crypto engine v5
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_MSM_CE_H
#define HW_MISC_MSM_CE_H

#include "hw/core/sysbus.h"
#include "hw/dma/qcom_bam.h"
#include "qom/object.h"

#define TYPE_MSM_CE "msm-ce"
OBJECT_DECLARE_SIMPLE_TYPE(MsmCeState, MSM_CE)

#define MSM_CE_MMIO_SIZE    0x6000

struct MsmCeState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    QcomBamState *bam;

    uint32_t regs[MSM_CE_MMIO_SIZE / 4];
    uint32_t version;
    bool has_sha512;
    bool running;
    bool through_regs;      /* Data comes from the registers, not the BAM */
    unsigned hardware_key;  /* 0, or 1 + the key the operation may use */
    uint32_t done;
    GByteArray *in;
    GByteArray *out;
    uint32_t out_pos;
};

#endif

/*
 * Qualcomm IPA v4.5 and GSI v2.5 minimal emulation (SM7225)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_QCOM_IPA_H
#define HW_MISC_QCOM_IPA_H

#include "hw/core/sysbus.h"
#include "system/memory.h"
#include "qom/object.h"

#define TYPE_QCOM_IPA "qcom-ipa"
OBJECT_DECLARE_SIMPLE_TYPE(QcomIpaState, QCOM_IPA)

#define QCOM_IPA_GSI_SIZE   0x23000
#define QCOM_IPA_REG_SIZE   0x44000
#define QCOM_IPA_MAX_CH     24
#define QCOM_IPA_MAX_EV     12

typedef struct QcomGsiRing {
    uint32_t cntxt[16];
    uint32_t wp_hi;
} QcomGsiRing;

struct QcomIpaState {
    SysBusDevice parent_obj;

    MemoryRegion gsi_mmio;
    MemoryRegion ipa_mmio;
    MemoryRegion *dma_mr;
    AddressSpace dma_as;

    qemu_irq ipa_irq;
    qemu_irq gsi_irq;

    GHashTable *regs;

    QcomGsiRing ch[QCOM_IPA_MAX_CH];
    QcomGsiRing ev[QCOM_IPA_MAX_EV];

    uint32_t type_irq_msk;
    uint32_t src_ch_irq;
    uint32_t src_ch_msk;
    uint32_t src_ev_irq;
    uint32_t src_ev_msk;
    uint32_t src_ieob_irq;
    uint32_t src_ieob_msk;
    uint32_t glob_irq;
    uint32_t glob_en;
};

#endif

/*
 * Qualcomm UFS host controller and its PHY
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_UFS_QCOM_UFS_H
#define HW_UFS_QCOM_UFS_H

#include "crypto/cipher.h"
#include "hw/core/sysbus.h"
#include "ufs.h"

#define TYPE_QCOM_UFS "qcom-ufs"
OBJECT_DECLARE_SIMPLE_TYPE(QcomUfsState, QCOM_UFS)

#define QCOM_UFS_SIZE           0x3000
#define QCOM_UFS_VENDOR         0xc0
#define QCOM_UFS_VENDOR_SIZE    0x40
#define QCOM_UFS_PHY_SIZE       0x1000
#define QCOM_UFS_KEYS_SIZE      0x1000
#define QCOM_UFS_ICE_SIZE       0x4000
#define QCOM_UFS_NUM_KEYS       32

/*
 * MMIO region 0 is the controller, 1 the PHY and 2 the encryption engine. The
 * link "dma" is the memory that the controller sees.
 */
struct QcomUfsState {
    SysBusDevice parent_obj;

    UfsHc ufs;
    MemoryRegion *dma;
    AddressSpace dma_as;
    MemoryRegion container;
    MemoryRegion standard;      /* The part of QEMU's registers used here */
    MemoryRegion vendor;
    MemoryRegion phy;
    MemoryRegion algorithm;
    MemoryRegion keys;
    MemoryRegion ice;
    uint32_t vendor_regs[QCOM_UFS_VENDOR_SIZE / 4];
    uint32_t phy_regs[QCOM_UFS_PHY_SIZE / 4];
    uint32_t key_regs[QCOM_UFS_KEYS_SIZE / 4];
    uint32_t ice_regs[QCOM_UFS_ICE_SIZE / 4];
    QCryptoCipher *data_cipher[QCOM_UFS_NUM_KEYS];
    QCryptoCipher *tweak_cipher[QCOM_UFS_NUM_KEYS];
};

#endif

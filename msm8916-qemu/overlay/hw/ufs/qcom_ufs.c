/*
 * Qualcomm UFS host controller and its PHY
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * QEMU's standard controller, plus the registers that Qualcomm added and the
 * PHY, which reports that it is ready once it is powered and started. As in
 * QEMU's controller, the state cannot be saved.
 *
 * The phone's Linux insists on the inline encryption engine. It is announced
 * here, but it does not encrypt: requests that ask for it fail.
 *
 * Registers: drivers/ufs/host/ufs-qcom.h and
 * drivers/phy/qualcomm/phy-qcom-qmp-ufs.c in Linux.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "migration/vmstate.h"
#include "qemu/bitops.h"
#include "qemu/module.h"
#include "qcom_ufs.h"

#define UFS_HW_VERSION          0xe4
/* A guess: Linux names no version for this chip, only a PHY of that time */
#define UFS_HW_VERSION_VALUE    0x30000000

/*
 * Inline encryption: AES-XTS with 256 bits for blocks of 4 KiB, and room for 32
 * keys. Where they are and how many fit are guesses.
 */
#define UFS_CRYPTO_ALGORITHM    0x104
#define UFS_CRYPTO_AES_XTS      (3 << 16 | 8 << 8 | 0)
#define UFS_CRYPTO_KEYS         0x1000
#define UFS_CRYPTO_CAPABILITY   ((UFS_CRYPTO_KEYS / 0x100) << 24 | 31 << 8 | 1)

#define PHY_START               0xc00
#define PHY_START_SERDES        BIT(0)
#define PHY_POWER_DOWN          0xc04
#define PHY_POWER_DOWN_NOT      BIT(0)
#define PHY_READY_STATUS        0xd60
#define PHY_READY               BIT(0)

static uint64_t ufs_vendor_read(void *opaque, hwaddr addr, unsigned size)
{
    QcomUfsState *s = opaque;

    if (QCOM_UFS_VENDOR + addr == UFS_HW_VERSION) {
        return UFS_HW_VERSION_VALUE;
    }
    return s->vendor_regs[addr / 4];
}

static void ufs_vendor_write(void *opaque, hwaddr addr, uint64_t val,
                             unsigned size)
{
    QcomUfsState *s = opaque;

    s->vendor_regs[addr / 4] = val;
}

static const MemoryRegionOps ufs_vendor_ops = {
    .read = ufs_vendor_read,
    .write = ufs_vendor_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static uint64_t ufs_phy_read(void *opaque, hwaddr addr, unsigned size)
{
    QcomUfsState *s = opaque;

    if (addr == PHY_READY_STATUS) {
        return (s->phy_regs[PHY_START / 4] & PHY_START_SERDES) &&
               (s->phy_regs[PHY_POWER_DOWN / 4] & PHY_POWER_DOWN_NOT) ?
               PHY_READY : 0;
    }
    return s->phy_regs[addr / 4];
}

static void ufs_phy_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    QcomUfsState *s = opaque;

    s->phy_regs[addr / 4] = val;
}

static const MemoryRegionOps ufs_phy_ops = {
    .read = ufs_phy_read,
    .write = ufs_phy_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static uint64_t ufs_algorithm_read(void *opaque, hwaddr addr, unsigned size)
{
    return UFS_CRYPTO_AES_XTS;
}

static void ufs_algorithm_write(void *opaque, hwaddr addr, uint64_t val,
                                unsigned size)
{
}

static const MemoryRegionOps ufs_algorithm_ops = {
    .read = ufs_algorithm_read,
    .write = ufs_algorithm_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

/* Software cannot read keys back */
static uint64_t ufs_keys_read(void *opaque, hwaddr addr, unsigned size)
{
    return 0;
}

static void ufs_keys_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    QcomUfsState *s = opaque;

    s->key_regs[addr / 4] = val;
}

static const MemoryRegionOps ufs_keys_ops = {
    .read = ufs_keys_read,
    .write = ufs_keys_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void qcom_ufs_reset_hold(Object *obj, ResetType type)
{
    QcomUfsState *s = QCOM_UFS(obj);

    memset(s->vendor_regs, 0, sizeof(s->vendor_regs));
    memset(s->phy_regs, 0, sizeof(s->phy_regs));
    memset(s->key_regs, 0, sizeof(s->key_regs));
}

static void qcom_ufs_realize(DeviceState *dev, Error **errp)
{
    QcomUfsState *s = QCOM_UFS(dev);

    if (!s->dma) {
        error_setg(errp, "%s: no memory", TYPE_QCOM_UFS);
        return;
    }
    address_space_init(&s->dma_as, s->dma, "qcom-ufs-dma");
    if (!ufs_realize(&s->ufs, dev, &s->dma_as, errp)) {
        return;
    }
    s->ufs.reg.cap = FIELD_DP32(s->ufs.reg.cap, CAP, CS, 1);
    s->ufs.reg.ccap = UFS_CRYPTO_CAPABILITY;
    memory_region_init_alias(&s->standard, OBJECT(dev), "standard",
                             &s->ufs.iomem, 0,
                             MIN(QCOM_UFS_SIZE,
                                 memory_region_size(&s->ufs.iomem)));
    memory_region_add_subregion(&s->container, 0, &s->standard);
}

static void qcom_ufs_init(Object *obj)
{
    QcomUfsState *s = QCOM_UFS(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init(&s->container, obj, TYPE_QCOM_UFS, QCOM_UFS_SIZE);
    memory_region_init_io(&s->vendor, obj, &ufs_vendor_ops, s, "vendor",
                          QCOM_UFS_VENDOR_SIZE);
    memory_region_add_subregion_overlap(&s->container, QCOM_UFS_VENDOR,
                                        &s->vendor, 1);
    memory_region_init_io(&s->algorithm, obj, &ufs_algorithm_ops, s,
                          "algorithm", 4);
    memory_region_add_subregion_overlap(&s->container, UFS_CRYPTO_ALGORITHM,
                                        &s->algorithm, 1);
    memory_region_init_io(&s->keys, obj, &ufs_keys_ops, s, "keys",
                          QCOM_UFS_KEYS_SIZE);
    memory_region_add_subregion_overlap(&s->container, UFS_CRYPTO_KEYS,
                                        &s->keys, 1);
    memory_region_init_io(&s->phy, obj, &ufs_phy_ops, s, "qcom-ufs-phy",
                          QCOM_UFS_PHY_SIZE);
    sysbus_init_mmio(sbd, &s->container);
    sysbus_init_mmio(sbd, &s->phy);
    sysbus_init_irq(sbd, &s->ufs.irq);
}

/* Two lanes, and otherwise what QEMU's own device has */
static const Property qcom_ufs_properties[] = {
    DEFINE_PROP_LINK("dma", QcomUfsState, dma, TYPE_MEMORY_REGION,
                     MemoryRegion *),
    DEFINE_PROP_STRING("serial", QcomUfsState, ufs.params.serial),
    DEFINE_PROP_DRIVE("rpmb", QcomUfsState, ufs.rpmb.blk),
    DEFINE_PROP_UINT8("nutrs", QcomUfsState, ufs.params.nutrs, 32),
    DEFINE_PROP_UINT8("nutmrs", QcomUfsState, ufs.params.nutmrs, 8),
    DEFINE_PROP_UINT8("num-lanes", QcomUfsState, ufs.params.num_lanes, 2),
    DEFINE_PROP_UINT32("x-fault-inject-tag", QcomUfsState,
                       ufs.params.fault_inject_tag, UFS_FAULT_INJECT_TAG_NONE),
};

static const VMStateDescription qcom_ufs_vmstate = {
    .name = TYPE_QCOM_UFS,
    .unmigratable = 1,
};

static void qcom_ufs_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "Qualcomm UFS host controller";
    dc->realize = qcom_ufs_realize;
    dc->vmsd = &qcom_ufs_vmstate;
    dc->user_creatable = false;
    device_class_set_props(dc, qcom_ufs_properties);
    RESETTABLE_CLASS(klass)->phases.hold = qcom_ufs_reset_hold;
    set_bit(DEVICE_CATEGORY_STORAGE, dc->categories);
}

static const TypeInfo qcom_ufs_types[] = {
    {
        .name = TYPE_QCOM_UFS,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(QcomUfsState),
        .instance_init = qcom_ufs_init,
        .class_init = qcom_ufs_class_init,
    },
};

DEFINE_TYPES(qcom_ufs_types)

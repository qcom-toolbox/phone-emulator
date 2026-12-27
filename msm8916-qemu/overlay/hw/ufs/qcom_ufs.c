/*
 * Qualcomm UFS host controller and its PHY
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * QEMU's standard controller, plus the registers that Qualcomm added and the
 * PHY, which reports that it is ready once it is powered and started. As in
 * QEMU's controller, the state cannot be saved.
 *
 * The inline encryption engine (ICE) encrypts what a request writes and decrypts
 * what it reads. Only the secure world writes keys, into the engine; the
 * standard's own key registers are there, but nothing uses them.
 *
 * Registers: drivers/ufs/host/ufs-qcom.h,
 * drivers/phy/qualcomm/phy-qcom-qmp-ufs.c and drivers/soc/qcom/ice.c in Linux.
 * The place of the keys is what the phone's TrustZone does. The order of their
 * bytes is a guess: a disk image of a real phone may not decrypt here.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "migration/vmstate.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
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

#define ICE_VERSION             0x0008
#define ICE_VERSION_VALUE       0x03010000  /* A guess */
/* For each key: 64 bytes, then the configuration as in the UFS standard */
#define ICE_KEYS                0x2000
#define ICE_KEYS_END            (ICE_KEYS + QCOM_UFS_NUM_KEYS * ICE_KEY_STRIDE)
#define ICE_KEY_STRIDE          0x80
#define ICE_KEY_SIZE            64
#define ICE_KEY_CONFIG          0x40
#define ICE_KEY_ENABLE          BIT(31)
#define ICE_KEY_UNIT(config)    (((config) & 0xff) * 512)
#define AES_BLOCK               16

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

static uint64_t ufs_ice_read(void *opaque, hwaddr addr, unsigned size)
{
    QcomUfsState *s = opaque;

    if (addr == ICE_VERSION) {
        return ICE_VERSION_VALUE;
    }
    /* Keys cannot be read back, their configuration can */
    if (addr >= ICE_KEYS && addr < ICE_KEYS_END &&
        addr % ICE_KEY_STRIDE < ICE_KEY_SIZE) {
        return 0;
    }
    return s->ice_regs[addr / 4];
}

static void ufs_ice_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    QcomUfsState *s = opaque;

    s->ice_regs[addr / 4] = val;
    if (addr >= ICE_KEYS && addr < ICE_KEYS_END) {
        int slot = (addr - ICE_KEYS) / ICE_KEY_STRIDE;

        g_clear_pointer(&s->data_cipher[slot], qcrypto_cipher_free);
        g_clear_pointer(&s->tweak_cipher[slot], qcrypto_cipher_free);
    }
}

static const MemoryRegionOps ufs_ice_ops = {
    .read = ufs_ice_read,
    .write = ufs_ice_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static bool ufs_ice_load_key(QcomUfsState *s, unsigned slot)
{
    const uint32_t *regs = &s->ice_regs[(ICE_KEYS + slot * ICE_KEY_STRIDE) / 4];
    uint8_t key[ICE_KEY_SIZE];

    if (s->data_cipher[slot]) {
        return true;
    }
    for (int i = 0; i < ICE_KEY_SIZE / 4; i++) {
        stl_le_p(key + i * 4, regs[i]);
    }
    s->data_cipher[slot] = qcrypto_cipher_new(QCRYPTO_CIPHER_ALGO_AES_256,
                                              QCRYPTO_CIPHER_MODE_ECB, key,
                                              ICE_KEY_SIZE / 2, NULL);
    s->tweak_cipher[slot] = qcrypto_cipher_new(QCRYPTO_CIPHER_ALGO_AES_256,
                                               QCRYPTO_CIPHER_MODE_ECB,
                                               key + ICE_KEY_SIZE / 2,
                                               ICE_KEY_SIZE / 2, NULL);
    return s->data_cipher[slot] && s->tweak_cipher[slot];
}

static void xor_tweak(uint8_t *buf, size_t len, uint64_t low, uint64_t high)
{
    for (size_t i = 0; i < len; i += AES_BLOCK) {
        uint64_t carry = high >> 63;

        stq_le_p(buf + i, ldq_le_p(buf + i) ^ low);
        stq_le_p(buf + i + 8, ldq_le_p(buf + i + 8) ^ high);
        high = high << 1 | low >> 63;
        low = low << 1 ^ carry * 0x87;
    }
}

/* AES-XTS; the number of the data unit is the tweak */
static bool ufs_ice_crypt(UfsHc *u, unsigned slot, uint64_t number,
                          uint8_t *buf, size_t len, bool encrypt)
{
    QcomUfsState *s = container_of(u, QcomUfsState, ufs);
    uint32_t config, unit;

    if (slot >= QCOM_UFS_NUM_KEYS) {
        return false;
    }
    config = s->ice_regs[(ICE_KEYS + slot * ICE_KEY_STRIDE +
                          ICE_KEY_CONFIG) / 4];
    unit = ICE_KEY_UNIT(config);
    if (!(config & ICE_KEY_ENABLE) || !unit || len % unit ||
        !ufs_ice_load_key(s, slot)) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "%s: %zu bytes with key %u, configuration 0x%08x\n",
                      TYPE_QCOM_UFS, len, slot, config);
        return false;
    }
    for (size_t done = 0; done < len; done += unit, number++) {
        uint8_t tweak[AES_BLOCK] = {};
        uint8_t *data = buf + done;
        uint64_t low, high;
        int ret;

        stq_le_p(tweak, number);
        if (qcrypto_cipher_encrypt(s->tweak_cipher[slot], tweak, tweak,
                                   sizeof(tweak), NULL) < 0) {
            return false;
        }
        low = ldq_le_p(tweak);
        high = ldq_le_p(tweak + 8);
        xor_tweak(data, unit, low, high);
        ret = encrypt ?
              qcrypto_cipher_encrypt(s->data_cipher[slot], data, data, unit,
                                     NULL) :
              qcrypto_cipher_decrypt(s->data_cipher[slot], data, data, unit,
                                     NULL);
        if (ret < 0) {
            return false;
        }
        xor_tweak(data, unit, low, high);
    }
    return true;
}

static void ufs_ice_forget_keys(QcomUfsState *s)
{
    for (int i = 0; i < QCOM_UFS_NUM_KEYS; i++) {
        g_clear_pointer(&s->data_cipher[i], qcrypto_cipher_free);
        g_clear_pointer(&s->tweak_cipher[i], qcrypto_cipher_free);
    }
}

static void qcom_ufs_reset_hold(Object *obj, ResetType type)
{
    QcomUfsState *s = QCOM_UFS(obj);

    memset(s->vendor_regs, 0, sizeof(s->vendor_regs));
    memset(s->phy_regs, 0, sizeof(s->phy_regs));
    memset(s->key_regs, 0, sizeof(s->key_regs));
    memset(s->ice_regs, 0, sizeof(s->ice_regs));
    ufs_ice_forget_keys(s);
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
    s->ufs.crypt = ufs_ice_crypt;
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
    memory_region_init_io(&s->ice, obj, &ufs_ice_ops, s, "qcom-ufs-ice",
                          QCOM_UFS_ICE_SIZE);
    sysbus_init_mmio(sbd, &s->container);
    sysbus_init_mmio(sbd, &s->phy);
    sysbus_init_mmio(sbd, &s->ice);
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

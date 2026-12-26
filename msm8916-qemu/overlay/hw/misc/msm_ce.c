/*
 * Qualcomm crypto engine v5
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Hashes with SHA-1 and SHA-256 and encrypts with AES in ECB, CBC and CTR
 * mode. Data goes through the engine's BAM or, as in the Redmi 2's SBL1,
 * through its data registers. HMAC, CMAC, CCM, XTS and DES are not modelled,
 * nor is doing both a hash and a cipher at once through the registers.
 *
 * Registers from Little Kernel (platform/msm_shared/crypto5_eng.c) and the
 * Linux driver (drivers/crypto/qce).
 */

#include "qemu/osdep.h"
#include "hw/misc/msm_ce.h"
#include "crypto/aes.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/module.h"

#define CE_VERSION              0x000
#define CE_DATA_IN0             0x010
#define CE_DATA_OUT0            0x020
#define CE_STATUS               0x100
#define STATUS_SW_ERR           BIT(0)
#define STATUS_OPERATION_DONE   BIT(1)
#define STATUS_DIN_RDY          BIT(2)
#define STATUS_DOUT_RDY         BIT(3)
#define STATUS_PROCESSING       (2 << 10)
#define CE_STATUS2              0x104
#define CE_ENGINES_AVAIL        0x108
#define CE_SEG_SIZE             0x110
#define CE_GOPROC               0x120
#define CE_ENCR_SEG_CFG         0x200
#define CE_ENCR_SEG_SIZE        0x204
#define CE_ENCR_SEG_START       0x208
#define CE_CNTR0_IV0            0x20c
#define CE_AUTH_SEG_CFG         0x300
#define CE_AUTH_SEG_SIZE        0x304
#define CE_AUTH_SEG_START       0x308
#define CE_AUTH_IV0             0x310
#define CE_AUTH_BYTECNT0        0x390
#define CE_CONFIG               0x400
#define CONFIG_LITTLE_ENDIAN    BIT(9)
#define CE_ENCR_KEY0            0x3000

#define AUTH_ALG(cfg)           extract32(cfg, 0, 3)
#define AUTH_ALG_SHA            1
#define AUTH_SIZE(cfg)          extract32(cfg, 9, 5)
#define AUTH_SIZE_SHA1          0
#define AUTH_SIZE_SHA256        1
#define AUTH_MODE(cfg)          extract32(cfg, 6, 3)
#define AUTH_LAST               BIT(16)

#define ENCR_ALG(cfg)           extract32(cfg, 0, 3)
#define ENCR_ALG_AES            2
#define ENCR_KEY_SIZE(cfg)      extract32(cfg, 3, 3)
#define ENCR_KEY_AES256         2
#define ENCR_MODE(cfg)          extract32(cfg, 6, 4)
#define ENCR_MODE_ECB           0
#define ENCR_MODE_CBC           1
#define ENCR_MODE_CTR           2
#define ENCR_ENCODE             BIT(10)

/* Written after the data: digest, byte count, counter, status */
#define RESULT_SIZE             128

static uint32_t *ce_reg(MsmCeState *s, hwaddr addr)
{
    return &s->regs[addr / 4];
}

/* Keys, vectors and digests are byte strings; the order is configurable */
static uint32_t ce_get_be(MsmCeState *s, hwaddr addr)
{
    uint32_t val = *ce_reg(s, addr);

    return *ce_reg(s, CE_CONFIG) & CONFIG_LITTLE_ENDIAN ? bswap32(val) : val;
}

static void ce_put_be(MsmCeState *s, hwaddr addr, uint32_t val)
{
    *ce_reg(s, addr) = *ce_reg(s, CE_CONFIG) & CONFIG_LITTLE_ENDIAN ?
                       bswap32(val) : val;
}

static void sha1_block(uint32_t *h, const uint8_t *p)
{
    uint32_t w[80], a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];

    for (int i = 0; i < 80; i++) {
        uint32_t f, k, t;

        w[i] = i < 16 ? ldl_be_p(p + i * 4) :
               rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        if (i < 20) {
            f = (b & c) | (~b & d);
            k = 0x5a827999;
        } else if (i < 40) {
            f = b ^ c ^ d;
            k = 0x6ed9eba1;
        } else if (i < 60) {
            f = (b & c) | (b & d) | (c & d);
            k = 0x8f1bbcdc;
        } else {
            f = b ^ c ^ d;
            k = 0xca62c1d6;
        }
        t = rol32(a, 5) + f + e + k + w[i];
        e = d;
        d = c;
        c = rol32(b, 30);
        b = a;
        a = t;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
}

static void sha256_block(uint32_t *h, const uint8_t *p)
{
    static const uint32_t k[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
        0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
        0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
        0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
        0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
        0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
        0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
        0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
        0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
    };
    uint32_t w[64], v[8];

    memcpy(v, h, sizeof(v));
    for (int i = 0; i < 64; i++) {
        uint32_t s0, s1, t1, t2;

        if (i < 16) {
            w[i] = ldl_be_p(p + i * 4);
        } else {
            s0 = ror32(w[i - 15], 7) ^ ror32(w[i - 15], 18) ^ w[i - 15] >> 3;
            s1 = ror32(w[i - 2], 17) ^ ror32(w[i - 2], 19) ^ w[i - 2] >> 10;
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        s1 = ror32(v[4], 6) ^ ror32(v[4], 11) ^ ror32(v[4], 25);
        t1 = v[7] + s1 + ((v[4] & v[5]) ^ (~v[4] & v[6])) + k[i] + w[i];
        s0 = ror32(v[0], 2) ^ ror32(v[0], 13) ^ ror32(v[0], 22);
        t2 = s0 + ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));
        memmove(v + 1, v, 7 * sizeof(v[0]));
        v[4] += t1;
        v[0] = t1 + t2;
    }
    for (int i = 0; i < 8; i++) {
        h[i] += v[i];
    }
}

static bool ce_hash(MsmCeState *s, const uint8_t *data, uint32_t len)
{
    uint32_t cfg = *ce_reg(s, CE_AUTH_SEG_CFG);
    bool sha256 = AUTH_SIZE(cfg) == AUTH_SIZE_SHA256;
    void (*block)(uint32_t *, const uint8_t *) =
        sha256 ? sha256_block : sha1_block;
    uint64_t count = *ce_reg(s, CE_AUTH_BYTECNT0) |
                     (uint64_t)*ce_reg(s, CE_AUTH_BYTECNT0 + 4) << 32;
    int words = sha256 ? 8 : 5;
    uint32_t h[8];

    if (AUTH_ALG(cfg) != AUTH_ALG_SHA || AUTH_MODE(cfg) ||
        AUTH_SIZE(cfg) > AUTH_SIZE_SHA256) {
        qemu_log_mask(LOG_UNIMP, "%s: authentication mode 0x%08x\n",
                      TYPE_MSM_CE, cfg);
        return false;
    }
    for (int i = 0; i < words; i++) {
        h[i] = ce_get_be(s, CE_AUTH_IV0 + i * 4);
    }
    count += len;
    for (; len >= 64; data += 64, len -= 64) {
        block(h, data);
    }
    if (cfg & AUTH_LAST) {
        uint8_t tail[128] = { };
        unsigned size = len < 56 ? 64 : 128;

        memcpy(tail, data, len);
        tail[len] = 0x80;
        stq_be_p(tail + size - 8, count * 8);
        block(h, tail);
        if (size == 128) {
            block(h, tail + 64);
        }
    } else if (len) {
        qemu_log_mask(LOG_GUEST_ERROR, "%s: partial block in the middle\n",
                      TYPE_MSM_CE);
        return false;
    }
    for (int i = 0; i < words; i++) {
        ce_put_be(s, CE_AUTH_IV0 + i * 4, h[i]);
    }
    *ce_reg(s, CE_AUTH_BYTECNT0) = count;
    *ce_reg(s, CE_AUTH_BYTECNT0 + 4) = count >> 32;
    return true;
}

static bool ce_cipher(MsmCeState *s, uint8_t *data, uint32_t len)
{
    uint32_t cfg = *ce_reg(s, CE_ENCR_SEG_CFG);
    unsigned mode = ENCR_MODE(cfg);
    bool encode = cfg & ENCR_ENCODE;
    unsigned key_len = ENCR_KEY_SIZE(cfg) == ENCR_KEY_AES256 ? 32 : 16;
    uint8_t key[32], iv[16], out[16];
    AES_KEY aes;

    if (ENCR_ALG(cfg) != ENCR_ALG_AES || mode > ENCR_MODE_CTR ||
        (mode != ENCR_MODE_CTR && len % 16)) {
        qemu_log_mask(LOG_UNIMP, "%s: cipher mode 0x%08x, length %u\n",
                      TYPE_MSM_CE, cfg, len);
        return false;
    }
    for (int i = 0; i < key_len; i += 4) {
        stl_be_p(key + i, ce_get_be(s, CE_ENCR_KEY0 + i));
    }
    for (int i = 0; i < 16; i += 4) {
        stl_be_p(iv + i, ce_get_be(s, CE_CNTR0_IV0 + i));
    }
    if (encode || mode == ENCR_MODE_CTR) {
        AES_set_encrypt_key(key, key_len * 8, &aes);
    } else {
        AES_set_decrypt_key(key, key_len * 8, &aes);
    }
    for (uint32_t pos = 0; pos < len; pos += 16) {
        uint8_t *p = data + pos;

        switch (mode) {
        case ENCR_MODE_ECB:
            (encode ? AES_encrypt : AES_decrypt)(p, out, &aes);
            memcpy(p, out, 16);
            break;
        case ENCR_MODE_CBC:
            if (encode) {
                for (int i = 0; i < 16; i++) {
                    iv[i] ^= p[i];
                }
                AES_encrypt(iv, out, &aes);
                memcpy(iv, out, 16);
            } else {
                AES_decrypt(p, out, &aes);
                for (int i = 0; i < 16; i++) {
                    out[i] ^= iv[i];
                }
                memcpy(iv, p, 16);
            }
            memcpy(p, out, 16);
            break;
        case ENCR_MODE_CTR:
            AES_encrypt(iv, out, &aes);
            for (int i = 0; i < 16 && pos + i < len; i++) {
                p[i] ^= out[i];
            }
            for (int i = 15; i >= 0 && !++iv[i]; i--) {
                /* Carry into the next byte */
            }
            break;
        }
    }
    for (int i = 0; i < 16; i += 4) {
        ce_put_be(s, CE_CNTR0_IV0 + i, ldl_be_p(iv + i));
    }
    return true;
}

static void ce_finish(MsmCeState *s)
{
    uint32_t encr = *ce_reg(s, CE_ENCR_SEG_CFG);
    uint32_t auth = *ce_reg(s, CE_AUTH_SEG_CFG);
    uint8_t result[RESULT_SIZE] = { };
    bool ok = true;

    if (AUTH_ALG(auth)) {
        uint32_t start = *ce_reg(s, CE_AUTH_SEG_START);
        uint32_t len = *ce_reg(s, CE_AUTH_SEG_SIZE);

        ok = (uint64_t)start + len <= s->in->len &&
             ce_hash(s, s->in->data + start, len);
    }
    if (ENCR_ALG(encr)) {
        uint32_t start = *ce_reg(s, CE_ENCR_SEG_START);
        uint32_t len = *ce_reg(s, CE_ENCR_SEG_SIZE);

        ok = ok && (uint64_t)start + len <= s->in->len &&
             ce_cipher(s, s->in->data + start, len);
        g_byte_array_append(s->out, s->in->data, s->in->len);
    }
    *ce_reg(s, CE_STATUS) = STATUS_OPERATION_DONE | (ok ? 0 : STATUS_SW_ERR);
    for (int i = 0; i < 16; i++) {
        stl_be_p(result + i * 4, ce_get_be(s, CE_AUTH_IV0 + i * 4));
    }
    for (int i = 0; i < 4; i++) {
        stl_be_p(result + 64 + i * 4, *ce_reg(s, CE_AUTH_BYTECNT0 + i * 4));
        stl_be_p(result + 80 + i * 4, ce_get_be(s, CE_CNTR0_IV0 + i * 4));
    }
    stl_be_p(result + 96, *ce_reg(s, CE_STATUS));
    stl_be_p(result + 100, *ce_reg(s, CE_STATUS2));
    g_byte_array_append(s->out, result, sizeof(result));
    g_byte_array_set_size(s->in, 0);
    s->running = false;
}

static bool ce_bam_write(void *opaque, unsigned pipe, const uint8_t *buf,
                         uint32_t len, uint8_t flags)
{
    MsmCeState *s = opaque;

    if (!s->running) {
        return false;
    }
    g_byte_array_append(s->in, buf, len);
    if (s->in->len >= *ce_reg(s, CE_SEG_SIZE)) {
        ce_finish(s);
    }
    return true;
}

static int ce_bam_read(void *opaque, unsigned pipe, uint8_t *buf, uint32_t len,
                       bool *eot)
{
    MsmCeState *s = opaque;
    uint32_t left = s->out->len - s->out_pos;

    if (!left) {
        return -1;
    }
    len = MIN(len, left);
    memcpy(buf, s->out->data + s->out_pos, len);
    s->out_pos += len;
    if (s->out_pos == s->out->len) {
        g_byte_array_set_size(s->out, 0);
        s->out_pos = 0;
        *eot = true;
    }
    return len;
}

static const QcomBamClient ce_bam_client = {
    .write = ce_bam_write,
    .read = ce_bam_read,
};

/* One word written to the data registers */
static void ce_data_in(MsmCeState *s, uint32_t value)
{
    uint8_t word[4];

    if (!s->running) {
        return;
    }
    if (*ce_reg(s, CE_CONFIG) & CONFIG_LITTLE_ENDIAN) {
        stl_le_p(word, value);
    } else {
        stl_be_p(word, value);
    }
    g_byte_array_append(s->in, word, sizeof(word));
    s->through_regs = true;
    if (ENCR_ALG(*ce_reg(s, CE_ENCR_SEG_CFG))) {
        /* Software reads each block back before it writes the next one */
        if (s->in->len == 16) {
            bool ok = ce_cipher(s, s->in->data, 16);

            g_byte_array_append(s->out, s->in->data, 16);
            g_byte_array_set_size(s->in, 0);
            s->done += 16;
            if (!ok || s->done >= *ce_reg(s, CE_SEG_SIZE)) {
                *ce_reg(s, CE_STATUS) = STATUS_OPERATION_DONE |
                                        (ok ? 0 : STATUS_SW_ERR);
                s->running = false;
            }
        }
    } else if (s->in->len >= *ce_reg(s, CE_SEG_SIZE)) {
        ce_finish(s);
        g_byte_array_set_size(s->out, 0);
    }
}

static uint32_t ce_data_out(MsmCeState *s)
{
    uint8_t word[4] = { };

    if (s->out->len - s->out_pos >= 4) {
        memcpy(word, s->out->data + s->out_pos, 4);
        s->out_pos += 4;
        if (s->out_pos == s->out->len) {
            g_byte_array_set_size(s->out, 0);
            s->out_pos = 0;
        }
    }
    return *ce_reg(s, CE_CONFIG) & CONFIG_LITTLE_ENDIAN ? ldl_le_p(word)
                                                        : ldl_be_p(word);
}

static uint64_t ce_read(void *opaque, hwaddr addr, unsigned size)
{
    MsmCeState *s = opaque;

    if (addr >= CE_DATA_OUT0 && addr < CE_DATA_OUT0 + 16) {
        return ce_data_out(s);
    }
    if (addr == CE_STATUS) {
        uint32_t val = *ce_reg(s, CE_STATUS);

        if (s->running) {
            val |= STATUS_PROCESSING | STATUS_DIN_RDY;
        }
        if (s->through_regs && s->out->len) {
            val |= STATUS_DOUT_RDY;
        }
        return val;
    }
    return *ce_reg(s, addr);
}

static void ce_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    MsmCeState *s = opaque;

    switch (addr) {
    case CE_DATA_IN0 ... CE_DATA_IN0 + 12:
        ce_data_in(s, value);
        return;
    case CE_VERSION:
    case CE_STATUS2:
    case CE_ENGINES_AVAIL:
        return;
    case CE_GOPROC:
        if (value & 1) {
            g_byte_array_set_size(s->in, 0);
            g_byte_array_set_size(s->out, 0);
            s->out_pos = 0;
            *ce_reg(s, CE_STATUS) = 0;
            s->done = 0;
            s->through_regs = false;
            s->running = true;
            if (!*ce_reg(s, CE_SEG_SIZE)) {
                ce_finish(s);
            }
            qcom_bam_kick(s->bam);
        }
        return;
    }
    *ce_reg(s, addr) = value;
}

static const MemoryRegionOps ce_ops = {
    .read = ce_read,
    .write = ce_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static void ce_reset_hold(Object *obj, ResetType type)
{
    MsmCeState *s = MSM_CE(obj);

    memset(s->regs, 0, sizeof(s->regs));
    /* The exact revision is not confirmed against hardware */
    *ce_reg(s, CE_VERSION) = 0x05030000;
    *ce_reg(s, CE_CONFIG) = 0xe000f;
    s->running = false;
    s->through_regs = false;
    s->done = 0;
    g_byte_array_set_size(s->in, 0);
    g_byte_array_set_size(s->out, 0);
    s->out_pos = 0;
}

static void ce_realize(DeviceState *dev, Error **errp)
{
    MsmCeState *s = MSM_CE(dev);

    if (!s->bam) {
        error_setg(errp, "%s: the 'bam' link is not set", TYPE_MSM_CE);
        return;
    }
    qcom_bam_set_client(s->bam, &ce_bam_client, s);
}

static void ce_init(Object *obj)
{
    MsmCeState *s = MSM_CE(obj);

    memory_region_init_io(&s->iomem, obj, &ce_ops, s, TYPE_MSM_CE,
                          MSM_CE_MMIO_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    s->in = g_byte_array_new();
    s->out = g_byte_array_new();
}

static void ce_finalize(Object *obj)
{
    MsmCeState *s = MSM_CE(obj);

    g_byte_array_unref(s->in);
    g_byte_array_unref(s->out);
}

static const Property ce_properties[] = {
    DEFINE_PROP_LINK("bam", MsmCeState, bam, TYPE_QCOM_BAM, QcomBamState *),
};


static int ce_pre_save(void *opaque)
{
    MsmCeState *s = opaque;

    /* The data in flight is not migrated */
    return s->running || s->out->len ? -EBUSY : 0;
}

static const VMStateDescription vmstate_ce = {
    .name = TYPE_MSM_CE,
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_save = ce_pre_save,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, MsmCeState, MSM_CE_MMIO_SIZE / 4),
        VMSTATE_END_OF_LIST()
    }
};

static void ce_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->desc = "Qualcomm crypto engine v5";
    dc->realize = ce_realize;
    dc->vmsd = &vmstate_ce;
    device_class_set_props(dc, ce_properties);
    rc->phases.hold = ce_reset_hold;
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
}

static const TypeInfo ce_types[] = {
    {
        .name = TYPE_MSM_CE,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(MsmCeState),
        .instance_init = ce_init,
        .instance_finalize = ce_finalize,
        .class_init = ce_class_init,
    },
};

DEFINE_TYPES(ce_types)

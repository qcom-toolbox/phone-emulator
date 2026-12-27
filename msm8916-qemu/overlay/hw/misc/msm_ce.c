/*
 * Qualcomm crypto engine v5
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Hashes with SHA-1, SHA-256 and, where the board says so, SHA-384 and
 * SHA-512, authenticates with AES-CMAC and with HMAC of the first two, and
 * encrypts with AES in ECB, CBC and CTR mode. Data goes through the engine's
 * BAM or, as in the Redmi 2's SBL1, through its data registers. CCM, XTS and
 * DES are not modelled, nor is doing both a hash and a cipher at once through
 * the registers.
 *
 * The chip has two keys of its own that software can use but not read, one from
 * Qualcomm and one from the maker of the phone. They are made up here, the same
 * in every emulated phone, so they protect nothing.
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
#define ENGINES_AES             BIT(0)
#define ENGINES_SHA             BIT(4)
#define ENGINES_SHA512          BIT(5)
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
#define CE_GOPROC_CHIP_KEY      0x1000      /* As CE_GOPROC, with such a key */
#define CE_GOPROC_MAKER_KEY     0x2000
#define CE_ENCR_KEY0            0x3000
#define CE_AUTH_KEY0            0x3040

#define AUTH_ALG(cfg)           extract32(cfg, 0, 3)
#define AUTH_ALG_SHA            1
#define AUTH_ALG_AES            2
#define AUTH_KEY_SIZE(cfg)      extract32(cfg, 3, 3)
#define AUTH_KEY_AES256         2
#define AUTH_SIZE(cfg)          extract32(cfg, 9, 5)
#define AUTH_SIZE_SHA1          0
#define AUTH_SIZE_SHA256        1
#define AUTH_SIZE_SHA384        2
#define AUTH_SIZE_SHA512        3
#define AUTH_SIZE_16_BYTES      15
#define AUTH_MODE(cfg)          extract32(cfg, 6, 3)
#define AUTH_MODE_CMAC          1    /* With AES */
#define AUTH_MODE_HMAC          1    /* With SHA */
#define HMAC_BLOCK_SIZE         64
#define AUTH_LAST               BIT(16)
#define AUTH_FIRST              BIT(17)
#define AUTH_HW_KEY             BIT(18)

#define ENCR_ALG(cfg)           extract32(cfg, 0, 3)
#define ENCR_ALG_AES            2
#define ENCR_KEY_SIZE(cfg)      extract32(cfg, 3, 3)
#define ENCR_KEY_AES256         2
#define ENCR_MODE(cfg)          extract32(cfg, 6, 4)
#define ENCR_MODE_ECB           0
#define ENCR_MODE_CBC           1
#define ENCR_MODE_CTR           2
#define ENCR_ENCODE             BIT(10)
#define ENCR_HW_KEY             BIT(14)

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

static const char hardware_keys[][33] = {
    "QEMU: not the key of a real chip",
    "QEMU: not the key of a real make",
};

/* The key for the operation that runs, from the registers or the chip's own */
static bool ce_get_key(MsmCeState *s, bool hardware, hwaddr addr, uint8_t *key,
                       unsigned len)
{
    if (!hardware) {
        for (int i = 0; i < len; i += 4) {
            stl_be_p(key + i, ce_get_be(s, addr + i));
        }
        return true;
    }
    if (!s->hardware_key) {
        qemu_log_mask(LOG_GUEST_ERROR, "%s: started without the key of the "
                      "chip\n", TYPE_MSM_CE);
        return false;
    }
    memset(key, 0, len);
    memcpy(key, hardware_keys[s->hardware_key - 1], MIN(len, 32));
    return true;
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

static void sha512_block(uint32_t *h, const uint8_t *p)
{
    static const uint64_t k[80] = {
        0x428a2f98d728ae22, 0x7137449123ef65cd, 0xb5c0fbcfec4d3b2f,
        0xe9b5dba58189dbbc, 0x3956c25bf348b538, 0x59f111f1b605d019,
        0x923f82a4af194f9b, 0xab1c5ed5da6d8118, 0xd807aa98a3030242,
        0x12835b0145706fbe, 0x243185be4ee4b28c, 0x550c7dc3d5ffb4e2,
        0x72be5d74f27b896f, 0x80deb1fe3b1696b1, 0x9bdc06a725c71235,
        0xc19bf174cf692694, 0xe49b69c19ef14ad2, 0xefbe4786384f25e3,
        0x0fc19dc68b8cd5b5, 0x240ca1cc77ac9c65, 0x2de92c6f592b0275,
        0x4a7484aa6ea6e483, 0x5cb0a9dcbd41fbd4, 0x76f988da831153b5,
        0x983e5152ee66dfab, 0xa831c66d2db43210, 0xb00327c898fb213f,
        0xbf597fc7beef0ee4, 0xc6e00bf33da88fc2, 0xd5a79147930aa725,
        0x06ca6351e003826f, 0x142929670a0e6e70, 0x27b70a8546d22ffc,
        0x2e1b21385c26c926, 0x4d2c6dfc5ac42aed, 0x53380d139d95b3df,
        0x650a73548baf63de, 0x766a0abb3c77b2a8, 0x81c2c92e47edaee6,
        0x92722c851482353b, 0xa2bfe8a14cf10364, 0xa81a664bbc423001,
        0xc24b8b70d0f89791, 0xc76c51a30654be30, 0xd192e819d6ef5218,
        0xd69906245565a910, 0xf40e35855771202a, 0x106aa07032bbd1b8,
        0x19a4c116b8d2d0c8, 0x1e376c085141ab53, 0x2748774cdf8eeb99,
        0x34b0bcb5e19b48a8, 0x391c0cb3c5c95a63, 0x4ed8aa4ae3418acb,
        0x5b9cca4f7763e373, 0x682e6ff3d6b2b8a3, 0x748f82ee5defb2fc,
        0x78a5636f43172f60, 0x84c87814a1f0ab72, 0x8cc702081a6439ec,
        0x90befffa23631e28, 0xa4506cebde82bde9, 0xbef9a3f7b2c67915,
        0xc67178f2e372532b, 0xca273eceea26619c, 0xd186b8c721c0c207,
        0xeada7dd6cde0eb1e, 0xf57d4f7fee6ed178, 0x06f067aa72176fba,
        0x0a637dc5a2c898a6, 0x113f9804bef90dae, 0x1b710b35131c471b,
        0x28db77f523047d84, 0x32caab7b40c72493, 0x3c9ebe0a15c9bebc,
        0x431d67c49c100d4c, 0x4cc5d4becb3e42b6, 0x597f299cfc657e2a,
        0x5fcb6fab3ad6faec, 0x6c44198c4a475817,
    };
    uint64_t w[80], v[8];

    for (int i = 0; i < 8; i++) {
        v[i] = (uint64_t)h[i * 2] << 32 | h[i * 2 + 1];
    }
    for (int i = 0; i < 80; i++) {
        uint64_t s0, s1, t1, t2;

        if (i < 16) {
            w[i] = ldq_be_p(p + i * 8);
        } else {
            s0 = ror64(w[i - 15], 1) ^ ror64(w[i - 15], 8) ^ w[i - 15] >> 7;
            s1 = ror64(w[i - 2], 19) ^ ror64(w[i - 2], 61) ^ w[i - 2] >> 6;
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        s1 = ror64(v[4], 14) ^ ror64(v[4], 18) ^ ror64(v[4], 41);
        t1 = v[7] + s1 + ((v[4] & v[5]) ^ (~v[4] & v[6])) + k[i] + w[i];
        s0 = ror64(v[0], 28) ^ ror64(v[0], 34) ^ ror64(v[0], 39);
        t2 = s0 + ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));
        memmove(v + 1, v, 7 * sizeof(v[0]));
        v[4] += t1;
        v[0] = t1 + t2;
    }
    for (int i = 0; i < 8; i++) {
        uint64_t sum = ((uint64_t)h[i * 2] << 32 | h[i * 2 + 1]) + v[i];

        h[i * 2] = sum >> 32;
        h[i * 2 + 1] = sum;
    }
}

/* The key of an HMAC, combined with the value for its inner or outer hash */
static bool ce_hmac_key(MsmCeState *s, uint8_t *block, uint8_t pad)
{
    if (!ce_get_key(s, *ce_reg(s, CE_AUTH_SEG_CFG) & AUTH_HW_KEY, CE_AUTH_KEY0,
                    block, HMAC_BLOCK_SIZE)) {
        return false;
    }
    for (int i = 0; i < HMAC_BLOCK_SIZE; i++) {
        block[i] ^= pad;
    }
    return true;
}

static bool ce_hash(MsmCeState *s, const uint8_t *data, uint32_t len)
{
    static const struct {
        void (*block)(uint32_t *h, const uint8_t *p);
        unsigned words;         /* Of the state */
        unsigned block_size;
        unsigned length_size;   /* Of the bit count at the end */
    } kinds[] = {
        [AUTH_SIZE_SHA1] = { sha1_block, 5, 64, 8 },
        [AUTH_SIZE_SHA256] = { sha256_block, 8, 64, 8 },
        [AUTH_SIZE_SHA384] = { sha512_block, 16, 128, 16 },
        [AUTH_SIZE_SHA512] = { sha512_block, 16, 128, 16 },
    };
    static const uint32_t sha1_start[] = {
        0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0,
    };
    static const uint32_t sha256_start[] = {
        0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
        0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19,
    };
    uint32_t cfg = *ce_reg(s, CE_AUTH_SEG_CFG);
    unsigned kind = AUTH_SIZE(cfg);
    uint64_t count = *ce_reg(s, CE_AUTH_BYTECNT0) |
                     (uint64_t)*ce_reg(s, CE_AUTH_BYTECNT0 + 4) << 32;
    bool hmac = AUTH_MODE(cfg) == AUTH_MODE_HMAC;
    uint8_t pad[HMAC_BLOCK_SIZE];
    unsigned block_size;
    uint32_t h[16];

    if (AUTH_ALG(cfg) != AUTH_ALG_SHA || AUTH_MODE(cfg) > AUTH_MODE_HMAC ||
        (hmac && kind > AUTH_SIZE_SHA256) ||
        kind > (s->has_sha512 ? AUTH_SIZE_SHA512 : AUTH_SIZE_SHA256)) {
        qemu_log_mask(LOG_UNIMP, "%s: authentication mode 0x%08x\n",
                      TYPE_MSM_CE, cfg);
        return false;
    }
    block_size = kinds[kind].block_size;
    for (int i = 0; i < kinds[kind].words; i++) {
        h[i] = ce_get_be(s, CE_AUTH_IV0 + i * 4);
    }
    if (hmac && (cfg & AUTH_FIRST)) {
        if (!ce_hmac_key(s, pad, 0x36)) {
            return false;
        }
        kinds[kind].block(h, pad);
    }
    count += len;
    for (; len >= block_size; data += block_size, len -= block_size) {
        kinds[kind].block(h, data);
    }
    if (cfg & AUTH_LAST) {
        uint8_t tail[256] = { };
        unsigned size = len + 1 + kinds[kind].length_size <= block_size ?
                        block_size : 2 * block_size;

        memcpy(tail, data, len);
        tail[len] = 0x80;
        stq_be_p(tail + size - 8, (count + (hmac ? HMAC_BLOCK_SIZE : 0)) * 8);
        for (unsigned pos = 0; pos < size; pos += block_size) {
            kinds[kind].block(h, tail + pos);
        }
        if (hmac) {
            unsigned digest = kinds[kind].words * 4;

            memset(tail, 0, sizeof(tail));
            for (int i = 0; i < kinds[kind].words; i++) {
                stl_be_p(tail + i * 4, h[i]);
            }
            tail[digest] = 0x80;
            stq_be_p(tail + block_size - 8, (HMAC_BLOCK_SIZE + digest) * 8);
            memcpy(h, kind == AUTH_SIZE_SHA1 ? sha1_start : sha256_start,
                   digest);
            if (!ce_hmac_key(s, pad, 0x5c)) {
                return false;
            }
            kinds[kind].block(h, pad);
            kinds[kind].block(h, tail);
        }
    } else if (len) {
        qemu_log_mask(LOG_GUEST_ERROR, "%s: partial block in the middle\n",
                      TYPE_MSM_CE);
        return false;
    }
    for (int i = 0; i < kinds[kind].words; i++) {
        ce_put_be(s, CE_AUTH_IV0 + i * 4, h[i]);
    }
    *ce_reg(s, CE_AUTH_BYTECNT0) = count;
    *ce_reg(s, CE_AUTH_BYTECNT0 + 4) = count >> 32;
    return true;
}

/* Doubles a number in GF(2^128) */
static void cmac_double(uint8_t *v)
{
    uint8_t carry = v[0] >> 7;

    for (int i = 0; i < 15; i++) {
        v[i] = v[i] << 1 | v[i + 1] >> 7;
    }
    v[15] = v[15] << 1 ^ (carry ? 0x87 : 0);
}

/* AES-CMAC (NIST SP 800-38B); a message may come in several segments */
static bool ce_cmac(MsmCeState *s, const uint8_t *data, uint32_t len)
{
    uint32_t cfg = *ce_reg(s, CE_AUTH_SEG_CFG);
    unsigned key_len = AUTH_KEY_SIZE(cfg) == AUTH_KEY_AES256 ? 32 : 16;
    uint32_t count = *ce_reg(s, CE_AUTH_BYTECNT0) + len;
    uint8_t key[32], mac[16], last[16] = { }, subkey[16] = { };
    AES_KEY aes;

    if (AUTH_SIZE(cfg) != AUTH_SIZE_16_BYTES ||
        (!(cfg & AUTH_LAST) && len % 16)) {
        qemu_log_mask(LOG_UNIMP, "%s: CMAC mode 0x%08x, length %u\n",
                      TYPE_MSM_CE, cfg, len);
        return false;
    }
    if (!ce_get_key(s, cfg & AUTH_HW_KEY, CE_AUTH_KEY0, key, key_len)) {
        return false;
    }
    for (int i = 0; i < 16; i += 4) {
        stl_be_p(mac + i, ce_get_be(s, CE_AUTH_IV0 + i));
    }
    AES_set_encrypt_key(key, key_len * 8, &aes);

    for (; len > ((cfg & AUTH_LAST) ? 16 : 0); data += 16, len -= 16) {
        for (int i = 0; i < 16; i++) {
            mac[i] ^= data[i];
        }
        AES_encrypt(mac, mac, &aes);
    }
    if (cfg & AUTH_LAST) {
        AES_encrypt(subkey, subkey, &aes);
        cmac_double(subkey);
        memcpy(last, data, len);
        if (len < 16) {
            last[len] = 0x80;
            cmac_double(subkey);
        }
        for (int i = 0; i < 16; i++) {
            mac[i] ^= last[i] ^ subkey[i];
        }
        AES_encrypt(mac, mac, &aes);
    }

    for (int i = 0; i < 16; i += 4) {
        ce_put_be(s, CE_AUTH_IV0 + i, ldl_be_p(mac + i));
    }
    *ce_reg(s, CE_AUTH_BYTECNT0) = count;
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
    if (!ce_get_key(s, cfg & ENCR_HW_KEY, CE_ENCR_KEY0, key, key_len)) {
        return false;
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
             (AUTH_ALG(auth) == AUTH_ALG_AES &&
              AUTH_MODE(auth) == AUTH_MODE_CMAC ?
              ce_cmac : ce_hash)(s, s->in->data + start, len);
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
    case CE_GOPROC_CHIP_KEY:
    case CE_GOPROC_MAKER_KEY:
        if (value & 1) {
            s->hardware_key = addr / CE_GOPROC_CHIP_KEY;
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
    *ce_reg(s, CE_VERSION) = s->version;
    *ce_reg(s, CE_CONFIG) = 0xe000f;
    /* A real one has more; this is what is modelled */
    *ce_reg(s, CE_ENGINES_AVAIL) = ENGINES_AES | ENGINES_SHA |
                                  (s->has_sha512 ? ENGINES_SHA512 : 0);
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
    /* Neither revision in use is confirmed against hardware */
    DEFINE_PROP_UINT32("version", MsmCeState, version, 0x05030000),
    DEFINE_PROP_BOOL("sha512", MsmCeState, has_sha512, false),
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

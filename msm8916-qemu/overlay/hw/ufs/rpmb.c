/*
 * UFS replay protected memory block (RPMB), JESD220 "RPMB well known logical
 * unit".
 *
 * A small memory that only the holder of a key can write, and whose answers
 * only the holder of the key can check. The key is programmed once and can't
 * be read. A counter that never goes back protects against old contents.
 *
 * With a drive (property "rpmb" of the controller) the contents, the key and
 * the counter are kept in it: n * 128 KiB of data, then one block of 4 KiB with
 * the magic "QEMURPMB", the counter (big endian), one byte that is 1 when the
 * key is programmed, three bytes 0, and the key. An image of zeroes is an RPMB
 * that never was used. Without a drive it's lost when QEMU ends.
 *
 * Not modelled: more than one region, and the write protection of areas
 * (requests 6 and 7).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/cutils.h"
#include "qemu/iov.h"
#include "qemu/log.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "crypto/hmac.h"
#include "system/block-backend.h"
#include "rpmb.h"
#include "trace.h"

#define RPMB_UNIT           (128 * KiB)     /* capacity is a multiple of it */
#define RPMB_MAX_SIZE       (16 * MiB)      /* 16-bit addresses */
#define RPMB_DEFAULT_SIZE   (4 * MiB)
#define RPMB_STATE_SIZE     (4 * KiB)
#define RPMB_MAGIC          "QEMURPMB"

typedef struct QEMU_PACKED RpmbState {
    uint8_t magic[8];
    uint32_t write_counter;
    uint8_t key_set;
    uint8_t reserved[3];
    uint8_t key[UFS_RPMB_KEY_LEN];
} RpmbState;

enum {
    REQ_PROGRAM_KEY = 1,
    REQ_READ_COUNTER = 2,
    REQ_WRITE_DATA = 3,
    REQ_READ_DATA = 4,
    REQ_READ_RESULT = 5,
};
#define RPMB_RESPONSE(req)  ((req) << 8)

enum {
    RESULT_OK = 0,
    RESULT_GENERAL_FAILURE = 1,
    RESULT_AUTH_FAILURE = 2,
    RESULT_COUNTER_FAILURE = 3,
    RESULT_ADDRESS_FAILURE = 4,
    RESULT_WRITE_FAILURE = 5,
    RESULT_NO_KEY = 7,
    RESULT_COUNTER_EXPIRED = 0x80,
};

static bool rpmb_mac(UfsRpmb *r, const UfsRpmbFrame *frames, uint32_t n,
                     uint8_t *mac)
{
    g_autoptr(QCryptoHmac) hmac = NULL;
    struct iovec iov[UFS_RPMB_MAX_FRAMES];
    size_t mac_len = UFS_RPMB_KEY_LEN;
    Error *err = NULL;

    for (uint32_t i = 0; i < n; i++) {
        iov[i].iov_base = (void *)frames[i].data;
        iov[i].iov_len = sizeof(frames[i]) - offsetof(UfsRpmbFrame, data);
    }
    hmac = qcrypto_hmac_new(QCRYPTO_HASH_ALGO_SHA256, r->key, sizeof(r->key),
                            &err);
    if (!hmac || qcrypto_hmac_bytesv(hmac, iov, n, &mac, &mac_len, &err) < 0) {
        error_report_err(err);
        return false;
    }
    return true;
}

static bool rpmb_store(UfsRpmb *r, uint32_t block, uint32_t n)
{
    RpmbState state = {
        .write_counter = cpu_to_be32(r->write_counter),
        .key_set = r->key_set,
    };

    if (!r->blk) {
        return true;
    }
    memcpy(state.magic, RPMB_MAGIC, sizeof(state.magic));
    memcpy(state.key, r->key, sizeof(state.key));
    return (!n || blk_pwrite(r->blk, (int64_t)block * UFS_RPMB_DATA_LEN,
                             n * UFS_RPMB_DATA_LEN,
                             r->data + (size_t)block * UFS_RPMB_DATA_LEN,
                             0) >= 0) &&
           blk_pwrite(r->blk, (int64_t)r->blocks * UFS_RPMB_DATA_LEN,
                      sizeof(state), &state, 0) >= 0 &&
           blk_flush(r->blk) >= 0;
}

static uint16_t rpmb_write_data(UfsRpmb *r, const UfsRpmbFrame *frames,
                                uint32_t n)
{
    const UfsRpmbFrame *last = &frames[n - 1];
    uint32_t address = be16_to_cpu(frames[0].address);
    uint8_t mac[UFS_RPMB_KEY_LEN];

    if (r->write_counter == UINT32_MAX) {
        return RESULT_WRITE_FAILURE;
    }
    if (be16_to_cpu(last->block_count) != n) {
        return RESULT_GENERAL_FAILURE;
    }
    if (address + n > r->blocks) {
        return RESULT_ADDRESS_FAILURE;
    }
    if (!rpmb_mac(r, frames, n, mac) || memcmp(mac, last->mac, sizeof(mac))) {
        return RESULT_AUTH_FAILURE;
    }
    if (be32_to_cpu(last->write_counter) != r->write_counter) {
        return RESULT_COUNTER_FAILURE;
    }
    for (uint32_t i = 0; i < n; i++) {
        memcpy(r->data + (size_t)(address + i) * UFS_RPMB_DATA_LEN,
               frames[i].data, UFS_RPMB_DATA_LEN);
    }
    r->write_counter++;
    return rpmb_store(r, address, n) ? RESULT_OK : RESULT_WRITE_FAILURE;
}

bool ufs_rpmb_out(UfsRpmb *r, const UfsRpmbFrame *frames, uint32_t len)
{
    uint32_t n = len / sizeof(*frames);
    uint16_t req, result = RESULT_OK;
    UfsRpmbFrame *resp = &r->response;

    if (!n || n > UFS_RPMB_MAX_FRAMES || len % sizeof(*frames)) {
        return false;
    }

    req = be16_to_cpu(frames[0].req_resp);
    if (req == REQ_READ_RESULT) {
        /* The response is that of the request before */
        return true;
    }

    memset(resp, 0, sizeof(*resp));
    resp->address = frames[0].address;
    resp->req_resp = cpu_to_be16(RPMB_RESPONSE(req));

    if (!r->key_set && req != REQ_PROGRAM_KEY) {
        result = RESULT_NO_KEY;
    } else {
        switch (req) {
        case REQ_PROGRAM_KEY:
            if (r->key_set) {
                result = RESULT_GENERAL_FAILURE;
                break;
            }
            memcpy(r->key, frames[0].mac, sizeof(r->key));
            r->key_set = true;
            result = rpmb_store(r, 0, 0) ? RESULT_OK : RESULT_WRITE_FAILURE;
            break;
        case REQ_READ_COUNTER:
            memcpy(resp->nonce, frames[0].nonce, sizeof(resp->nonce));
            break;
        case REQ_WRITE_DATA:
            result = rpmb_write_data(r, frames, n);
            break;
        case REQ_READ_DATA:
            memcpy(resp->nonce, frames[0].nonce, sizeof(resp->nonce));
            resp->block_count = frames[0].block_count;
            if (be16_to_cpu(frames[0].address) >= r->blocks) {
                result = RESULT_ADDRESS_FAILURE;
            }
            break;
        default:
            qemu_log_mask(LOG_UNIMP, "ufs: RPMB request %u\n", req);
            result = RESULT_GENERAL_FAILURE;
        }
    }

    if (req == REQ_READ_COUNTER || req == REQ_WRITE_DATA) {
        resp->write_counter = cpu_to_be32(r->write_counter);
    }
    if (r->write_counter == UINT32_MAX) {
        result |= RESULT_COUNTER_EXPIRED;
    }
    resp->result = cpu_to_be16(result);
    trace_ufs_rpmb(req, be16_to_cpu(frames[0].address), n, result);
    return true;
}

bool ufs_rpmb_in(UfsRpmb *r, UfsRpmbFrame *frames, uint32_t len)
{
    uint32_t n = len / sizeof(*frames);
    uint32_t address = be16_to_cpu(r->response.address);

    if (!n || n > UFS_RPMB_MAX_FRAMES || len % sizeof(*frames)) {
        return false;
    }

    for (uint32_t i = 0; i < n; i++) {
        frames[i] = r->response;
    }
    if (be16_to_cpu(r->response.req_resp) == RPMB_RESPONSE(REQ_READ_DATA) &&
        !(be16_to_cpu(r->response.result) & ~RESULT_COUNTER_EXPIRED)) {
        uint16_t result = be16_to_cpu(r->response.result);

        if (address + n > r->blocks) {
            result |= RESULT_ADDRESS_FAILURE;
        }
        for (uint32_t i = 0; i < n; i++) {
            frames[i].block_count = cpu_to_be16(n);
            frames[i].result = cpu_to_be16(result);
            if (address + n <= r->blocks) {
                memcpy(frames[i].data,
                       r->data + (size_t)(address + i) * UFS_RPMB_DATA_LEN,
                       UFS_RPMB_DATA_LEN);
            }
        }
    }
    return !r->key_set || rpmb_mac(r, frames, n, frames[n - 1].mac);
}

bool ufs_rpmb_realize(UfsRpmb *r, Error **errp)
{
    int64_t size = RPMB_DEFAULT_SIZE;
    RpmbState state;

    if (r->blk) {
        size = blk_getlength(r->blk) - RPMB_STATE_SIZE;
        if (size <= 0 || size > RPMB_MAX_SIZE || size % RPMB_UNIT) {
            error_setg(errp, "the RPMB image must have a size of 4 KiB plus a "
                       "multiple of 128 KiB, at most 16 MiB");
            return false;
        }
        if (blk_set_perm(r->blk, BLK_PERM_CONSISTENT_READ | BLK_PERM_WRITE,
                         BLK_PERM_ALL, errp) < 0) {
            return false;
        }
    }
    r->blocks = size / UFS_RPMB_DATA_LEN;
    r->data = g_malloc0(size);
    if (!r->blk) {
        return true;
    }

    if (blk_pread(r->blk, 0, size, r->data, 0) < 0 ||
        blk_pread(r->blk, size, sizeof(state), &state, 0) < 0) {
        error_setg(errp, "can't read the RPMB image");
        return false;
    }
    if (buffer_is_zero(&state, sizeof(state))) {
        return true;
    }
    if (memcmp(state.magic, RPMB_MAGIC, sizeof(state.magic))) {
        error_setg(errp, "the RPMB image has unknown contents");
        return false;
    }
    r->write_counter = be32_to_cpu(state.write_counter);
    r->key_set = state.key_set;
    memcpy(r->key, state.key, sizeof(r->key));
    return true;
}

void ufs_rpmb_unrealize(UfsRpmb *r)
{
    g_free(r->data);
    r->data = NULL;
}

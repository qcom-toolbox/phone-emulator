/*
 * Virtual Qualcomm SM7225 modem subsystem: SMEM, SMP2P, GLINK-SMEM, QRTR
 * and a minimal QMI responder (test IMEI, virtual USIM, and fake LTE cell).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Speaks the protocols of Linux's drivers/soc/qcom/smem.c, smp2p.c,
 * drivers/rpmsg/qcom_glink_smem.c, qcom_glink_native.c and net/qrtr/qrtr.c so
 * unmodified Fairphone 4 Android brings pil-modem online and qcrild sees a
 * registered virtual LTE network (3GPP test PLMN 001-01) and the official
 * 3GPP/Android emulator test IMEI (004999010640000).
 */

#include "qemu/osdep.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/misc/qcom_modem.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "system/address-spaces.h"

/* SMEM constants (drivers/soc/qcom/smem.c) */
#define SMEM_PTABLE_OFFSET_END  4096
#define SMEM_PTABLE_MAGIC       0x434f5424  /* "$TOC" */
#define SMEM_PART_MAGIC         0x54525024  /* "$PRT" */
#define SMEM_ITEM_CANARY        0xa5a5
#define SMEM_HOST_APPS          0
#define SMEM_HOST_MODEM         1

#define SMEM_SMP2P_MPSS_TO_APPS 435         /* 0x1b3 (qcom,smem[0]: in) */
#define SMEM_SMP2P_APPS_TO_MPSS 428         /* 0x1ac (qcom,smem[1]: out) */
#define SMEM_GLINK_DESC         478         /* 0x1de */
#define SMEM_GLINK_FIFO_0       479         /* 0x1df (APPS -> MPSS) */
#define SMEM_GLINK_FIFO_1       480         /* 0x1e0 (MPSS -> APPS) */
#define GLINK_FIFO_SIZE         0x4000      /* 16 KiB */
#define GLINK_DESC_SIZE         32

/* IPCC signals between APPS (8) and MPSS (2) */
#define IPCC_SIG_GLINK          0
#define IPCC_SIG_SMP2P          2

/* SMP2P constants (drivers/soc/qcom/smp2p.c) */
#define SMP2P_MAGIC             0x504d5324  /* "$SMP" */
#define SMP2P_FEATURE_SSR_ACK   BIT(0)
#define SMP2P_FLAGS_RESTART     BIT(0)
#define SMP2P_MAX_ENTRIES       16
#define SMP2P_ITEM_SIZE         (20 + SMP2P_MAX_ENTRIES * 20)
#define SMP2P_BIT_ERR_READY     BIT(1)
#define SMP2P_BIT_PROXY_UNVOTE  BIT(2)
#define SMP2P_BIT_STOP_ACK      BIT(3)
#define SMP2P_BIT_SHUTDOWN_ACK  BIT(7)

/* GLINK native protocol commands (drivers/rpmsg/qcom_glink_native.c) */
enum {
    GLINK_CMD_VERSION           = 0,
    GLINK_CMD_VERSION_ACK       = 1,
    GLINK_CMD_OPEN              = 2,
    GLINK_CMD_CLOSE             = 3,
    GLINK_CMD_OPEN_ACK          = 4,
    GLINK_CMD_INTENT            = 5,
    GLINK_CMD_RX_DONE           = 6,
    GLINK_CMD_RX_INTENT_REQ     = 7,
    GLINK_CMD_RX_INTENT_REQ_ACK = 8,
    GLINK_CMD_TX_DATA           = 9,
    GLINK_CMD_CLOSE_ACK         = 11,
    GLINK_CMD_TX_DATA_CONT      = 12,
    GLINK_CMD_READ_NOTIF        = 13,
    GLINK_CMD_RX_DONE_W_REUSE   = 14,
    GLINK_CMD_SIGNALS           = 15,
};

/* QRTR v1 constants (net/qrtr/qrtr.c) */
#define QRTR_PROTO_VER_1        1
#define QRTR_NODE_MPSS          0
#define QRTR_NODE_APPS          1
#define QRTR_PORT_CTRL          0xfffffffeu

enum {
    QRTR_TYPE_DATA       = 1,
    QRTR_TYPE_HELLO      = 2,
    QRTR_TYPE_BYE        = 3,
    QRTR_TYPE_NEW_SERVER = 4,
    QRTR_TYPE_DEL_SERVER = 5,
    QRTR_TYPE_DEL_CLIENT = 6,
    QRTR_TYPE_RESUME_TX  = 7,
    QRTR_TYPE_EXIT       = 8,
    QRTR_TYPE_PING       = 9,
    QRTR_TYPE_NEW_LOOKUP = 10,
    QRTR_TYPE_DEL_LOOKUP = 11,
};

/* QMI header & service IDs */
#define QMI_TYPE_REQ            0
#define QMI_TYPE_RESP           2
#define QMI_TYPE_IND            4

#define QMI_SVC_WDS             0x01
#define QMI_SVC_DMS             0x02
#define QMI_SVC_NAS             0x03
#define QMI_SVC_QOS             0x04
#define QMI_SVC_WMS             0x05
#define QMI_SVC_AUTH            0x07
#define QMI_SVC_VOICE           0x09
#define QMI_SVC_CAT             0x0a
#define QMI_SVC_UIM             0x0b
#define QMI_SVC_PBM             0x0c
#define QMI_SVC_LOC             0x10
#define QMI_SVC_SAR             0x11
#define QMI_SVC_IMSS            0x12
#define QMI_SVC_WDA             0x1a
#define QMI_SVC_IMSA            0x21
#define QMI_SVC_PDC             0x24
#define QMI_SVC_RFRPE           0x29
#define QMI_SVC_DSD             0x2a
#define QMI_SVC_SSCTL           0x2b
#define QMI_SVC_DPM             0x2f
#define QMI_SVC_DFS             0x30
#define QMI_SVC_UIM_HTTP        0x3f
#define QMI_SVC_LTE             0x46

/* Official 3GPP/Android emulator test IMEI (never a real phone's identity) */
#define TEST_IMEI               "004999010640000"
#define TEST_MEID               "00499901064000"
#define TEST_OPER_NAME          "Fairphone Test"

static bool mlog_on(void)
{
    static int on = -1;

    if (on < 0) {
        on = getenv("FP4_MODEM_LOG") != NULL;
    }
    return on;
}

#define MLOG(fmt, ...) do { \
    if (mlog_on()) { \
        fprintf(stderr, "qcom-modem: " fmt "\n", ##__VA_ARGS__); \
    } \
} while (0)

/* ---- Guest physical memory helpers ---- */

static void mem_read(uint64_t addr, void *buf, size_t len)
{
    address_space_read(&address_space_memory, addr, MEMTXATTRS_UNSPECIFIED,
                       buf, len);
}

static void mem_write(uint64_t addr, const void *buf, size_t len)
{
    address_space_write(&address_space_memory, addr, MEMTXATTRS_UNSPECIFIED,
                        buf, len);
}

static uint32_t mem_read32(uint64_t addr)
{
    uint32_t v = 0;

    mem_read(addr, &v, 4);
    return le32_to_cpu(v);
}

static void mem_write32(uint64_t addr, uint32_t v)
{
    uint32_t le = cpu_to_le32(v);

    mem_write(addr, &le, 4);
}

/* ---- SMEM partition reader / allocator ---- */

static bool smem_init_partition(QcomModemState *s)
{
    uint64_t toc_addr;
    uint32_t magic, num;

    if (s->smem_ready) {
        return true;
    }
    if (!s->smem_base || s->smem_size < SMEM_PTABLE_OFFSET_END * 2) {
        return false;
    }
    toc_addr = s->smem_base + s->smem_size - SMEM_PTABLE_OFFSET_END;
    magic = mem_read32(toc_addr);
    if (magic != SMEM_PTABLE_MAGIC) {
        return false;
    }
    num = mem_read32(toc_addr + 8);
    if (num > 64) {
        num = 64;
    }
    for (uint32_t i = 0; i < num; i++) {
        uint8_t e[32];
        uint32_t off, sz;
        uint16_t h0, h1;

        /* struct smem_ptable: 32-byte header, 48-byte entries */
        mem_read(toc_addr + 32 + i * 48, e, sizeof(e));
        off = ldl_le_p(e + 0);
        sz = ldl_le_p(e + 4);
        h0 = lduw_le_p(e + 12);
        h1 = lduw_le_p(e + 14);
        if (sz && ((h0 == SMEM_HOST_APPS && h1 == SMEM_HOST_MODEM) ||
                   (h0 == SMEM_HOST_MODEM && h1 == SMEM_HOST_APPS))) {
            uint64_t paddr = s->smem_base + off;

            if (mem_read32(paddr) == SMEM_PART_MAGIC) {
                s->part_addr = paddr;
                s->part_size = sz;
                s->smem_ready = true;
                MLOG("SMEM APPS-MPSS partition at 0x%" PRIx64 " size 0x%x",
                     paddr, sz);
                return true;
            }
        }
    }
    MLOG("SMEM APPS-MPSS partition not found (magic=0x%x num=%u)", magic, num);
    return false;
}

static uint64_t smem_find(QcomModemState *s, uint16_t item, uint32_t *out_size)
{
    uint32_t free_uncached, pos;

    if (!smem_init_partition(s)) {
        return 0;
    }
    /* struct smem_partition_header: magic(4) h0(2) h1(2) size(4) uncached(4) cached(4) */
    free_uncached = mem_read32(s->part_addr + 12);
    if (free_uncached < 32 || free_uncached > s->part_size) {
        return 0;
    }
    pos = 32;
    while (pos + 16 <= free_uncached) {
        uint8_t hdr[16];
        uint16_t canary, id, pad_data, pad_hdr;
        uint32_t esz;

        mem_read(s->part_addr + pos, hdr, sizeof(hdr));
        canary = lduw_le_p(hdr + 0);
        id = lduw_le_p(hdr + 2);
        esz = ldl_le_p(hdr + 4);
        pad_data = lduw_le_p(hdr + 8);
        pad_hdr = lduw_le_p(hdr + 10);
        if (canary != SMEM_ITEM_CANARY || pos + 16 + pad_hdr + esz > s->part_size) {
            break;
        }
        if (id == item) {
            if (out_size) {
                *out_size = esz - pad_data;
            }
            return s->part_addr + pos + 16 + pad_hdr;
        }
        pos += 16 + pad_hdr + esz;
    }
    return 0;
}

static uint64_t smem_alloc(QcomModemState *s, uint16_t item, uint32_t size)
{
    uint64_t existing = smem_find(s, item, NULL);
    uint32_t free_uncached, free_cached, aligned;
    uint8_t hdr[16];
    g_autofree uint8_t *zeros = NULL;

    if (existing) {
        return existing;
    }
    if (!smem_init_partition(s)) {
        return 0;
    }
    free_uncached = mem_read32(s->part_addr + 12);
    free_cached = mem_read32(s->part_addr + 16);
    aligned = QEMU_ALIGN_UP(size, 8);
    if (free_uncached < 32 || free_uncached + 16 + aligned > free_cached) {
        MLOG("smem_alloc item %u size %u failed (uncached=0x%x cached=0x%x)",
             item, size, free_uncached, free_cached);
        return 0;
    }
    memset(hdr, 0, sizeof(hdr));
    stw_le_p(hdr + 0, SMEM_ITEM_CANARY);
    stw_le_p(hdr + 2, item);
    stl_le_p(hdr + 4, aligned);
    stw_le_p(hdr + 8, aligned - size);
    stw_le_p(hdr + 10, 0);
    mem_write(s->part_addr + free_uncached, hdr, sizeof(hdr));
    zeros = g_malloc0(aligned);
    mem_write(s->part_addr + free_uncached + 16, zeros, aligned);
    mem_write32(s->part_addr + 12, free_uncached + 16 + aligned);
    MLOG("smem_alloc item %u (%u bytes) -> 0x%" PRIx64,
         item, size, s->part_addr + free_uncached + 16);
    return s->part_addr + free_uncached + 16;
}

/* ---- SMP2P (MPSS <-> APPS) ---- */

static void smp2p_write_in(QcomModemState *s)
{
    uint8_t item[SMP2P_ITEM_SIZE];

    if (!s->smp2p_in_addr) {
        s->smp2p_in_addr = smem_alloc(s, SMEM_SMP2P_MPSS_TO_APPS,
                                      SMP2P_ITEM_SIZE);
        MLOG("smp2p_in_addr=0x%" PRIx64, s->smp2p_in_addr);
        if (!s->smp2p_in_addr) {
            return;
        }
    }
    memset(item, 0, sizeof(item));
    stl_le_p(item + 0, SMP2P_MAGIC);
    item[4] = 1;                        /* version = 1 */
    item[5] = SMP2P_FEATURE_SSR_ACK;    /* 24-bit features */
    stw_le_p(item + 8, SMEM_HOST_MODEM);
    stw_le_p(item + 10, SMEM_HOST_APPS);
    stw_le_p(item + 12, SMP2P_MAX_ENTRIES);
    stw_le_p(item + 14, 3);             /* valid_entries */
    stl_le_p(item + 16, s->smp2p_flags);

    /* Entry 0: slave-kernel */
    memcpy(item + 20, "slave-kernel", 12);
    stl_le_p(item + 20 + 16, s->smp2p_slave_bits);
    /* Entry 1: ipa */
    memcpy(item + 40, "ipa", 3);
    stl_le_p(item + 40 + 16, 0);
    /* Entry 2: wlan */
    memcpy(item + 60, "wlan", 4);
    stl_le_p(item + 60 + 16, 0);

    mem_write(s->smp2p_in_addr, item, sizeof(item));
    MLOG("smp2p_write_in flags=0x%x slave=0x%x ipcc_en=0x%x",
         s->smp2p_flags, s->smp2p_slave_bits,
         s->ipcc->enabled[QCOM_IPCC_APPS * QCOM_IPCC_NUM_CLIENTS +
                          QCOM_IPCC_MPSS]);
    qcom_ipcc_send(s->ipcc, QCOM_IPCC_MPSS, QCOM_IPCC_APPS, IPCC_SIG_SMP2P);
}

static void smp2p_handle_apps(QcomModemState *s)
{
    uint32_t out_flags, valid;
    bool notify = false;

    if (!s->smp2p_out_addr) {
        s->smp2p_out_addr = smem_find(s, SMEM_SMP2P_APPS_TO_MPSS, NULL);
    }
    if (!s->smp2p_out_addr) {
        return;
    }
    if (mem_read32(s->smp2p_out_addr) != SMP2P_MAGIC) {
        return;
    }
    out_flags = mem_read32(s->smp2p_out_addr + 16);
    if ((out_flags & SMP2P_FLAGS_RESTART) !=
        (s->smp2p_flags & SMP2P_FLAGS_RESTART)) {
        s->smp2p_flags = (s->smp2p_flags & ~SMP2P_FLAGS_RESTART) |
                         (out_flags & SMP2P_FLAGS_RESTART);
        notify = true;
    }
    valid = mem_read32(s->smp2p_out_addr + 12) >> 16;
    if (valid > SMP2P_MAX_ENTRIES) {
        valid = SMP2P_MAX_ENTRIES;
    }
    for (uint32_t i = 0; i < valid; i++) {
        uint8_t entry[20];

        mem_read(s->smp2p_out_addr + 20 + i * 20, entry, sizeof(entry));
        if (!strncmp((char *)entry, "master-kernel", 13)) {
            uint32_t val = ldl_le_p(entry + 16);

            if ((val & BIT(0)) && !(s->smp2p_slave_bits & SMP2P_BIT_STOP_ACK)) {
                s->smp2p_slave_bits |= SMP2P_BIT_STOP_ACK |
                                       SMP2P_BIT_SHUTDOWN_ACK;
                notify = true;
            }
        }
    }
    if (notify && s->started) {
        smp2p_write_in(s);
    }
}

/* ---- GLINK-SMEM FIFO & native protocol ---- */

static bool glink_ensure_fifos(QcomModemState *s)
{
    uint32_t dsz = 0, txsz = 0;

    if (s->glink_ready) {
        return true;
    }
    s->desc_addr = smem_find(s, SMEM_GLINK_DESC, &dsz);
    s->apps_tx_addr = smem_find(s, SMEM_GLINK_FIFO_0, &txsz);
    MLOG("glink_ensure_fifos desc=0x%" PRIx64 "(%u) tx=0x%" PRIx64 "(%u)",
         s->desc_addr, dsz, s->apps_tx_addr, txsz);
    if (!s->desc_addr || dsz < GLINK_DESC_SIZE || !s->apps_tx_addr || !txsz) {
        return false;
    }
    s->apps_tx_size = txsz;
    s->apps_rx_addr = smem_alloc(s, SMEM_GLINK_FIFO_1, GLINK_FIFO_SIZE);
    if (!s->apps_rx_addr) {
        return false;
    }
    s->apps_rx_size = GLINK_FIFO_SIZE;
    s->glink_ready = true;
    return true;
}

static uint32_t glink_rx_avail(QcomModemState *s)
{
    uint32_t tail = mem_read32(s->desc_addr + 0);
    uint32_t head = mem_read32(s->desc_addr + 4);

    if (head >= tail) {
        return head - tail;
    }
    return s->apps_tx_size - tail + head;
}

static void glink_rx_peek(QcomModemState *s, void *dst, size_t off, size_t len)
{
    uint32_t tail = (mem_read32(s->desc_addr + 0) + off) % s->apps_tx_size;
    size_t first = MIN(len, s->apps_tx_size - tail);

    mem_read(s->apps_tx_addr + tail, dst, first);
    if (len > first) {
        mem_read(s->apps_tx_addr, (uint8_t *)dst + first, len - first);
    }
}

static void glink_rx_advance(QcomModemState *s, size_t len)
{
    uint32_t tail = mem_read32(s->desc_addr + 0);

    tail = (tail + QEMU_ALIGN_UP(len, 8)) % s->apps_tx_size;
    mem_write32(s->desc_addr + 0, tail);
}

static uint32_t glink_tx_avail(QcomModemState *s)
{
    uint32_t tail = mem_read32(s->desc_addr + 8);
    uint32_t head = mem_read32(s->desc_addr + 12);

    if (head < tail) {
        return tail - head - 8;
    }
    return s->apps_rx_size - head + tail - 8;
}

static bool glink_tx_write(QcomModemState *s, const void *hdr, size_t hlen,
                           const void *data, size_t dlen)
{
    size_t total = QEMU_ALIGN_UP(hlen + dlen, 8);
    uint32_t head;
    uint8_t pad[8] = { 0 };
    size_t pad_len = total - (hlen + dlen);

    if (!glink_ensure_fifos(s) || glink_tx_avail(s) < total) {
        MLOG("glink_tx_write FULL avail=%u need=%zu", glink_tx_avail(s), total);
        return false;
    }
    head = mem_read32(s->desc_addr + 12);

    struct {
        const void *p;
        size_t n;
    } segs[3] = { { hdr, hlen }, { data, dlen }, { pad, pad_len } };

    for (int i = 0; i < 3; i++) {
        size_t left = segs[i].n;
        const uint8_t *src = segs[i].p;

        while (left) {
            size_t chunk = MIN(left, s->apps_rx_size - head);

            mem_write(s->apps_rx_addr + head, src, chunk);
            head = (head + chunk) % s->apps_rx_size;
            src += chunk;
            left -= chunk;
        }
    }
    mem_write32(s->desc_addr + 12, head);
    qcom_ipcc_send(s->ipcc, QCOM_IPCC_MPSS, QCOM_IPCC_APPS, IPCC_SIG_GLINK);
    return true;
}

static void glink_send_cmd(QcomModemState *s, uint16_t cmd, uint16_t p1,
                           uint32_t p2, const void *extra, size_t elen)
{
    uint8_t hdr[8];

    stw_le_p(hdr + 0, cmd);
    stw_le_p(hdr + 2, p1);
    stl_le_p(hdr + 4, p2);
    glink_tx_write(s, hdr, 8, extra, elen);
}

static QcomGlinkChan *glink_find_by_name(QcomModemState *s, const char *name)
{
    for (int i = 0; i < QCOM_MODEM_MAX_CHANS; i++) {
        if (s->chans[i].used && !strcmp(s->chans[i].name, name)) {
            return &s->chans[i];
        }
    }
    for (int i = 0; i < QCOM_MODEM_MAX_CHANS; i++) {
        if (!s->chans[i].used) {
            QcomGlinkChan *ch = &s->chans[i];

            memset(ch, 0, sizeof(*ch));
            ch->used = true;
            g_strlcpy(ch->name, name, sizeof(ch->name));
            ch->lcid = ++s->next_lcid;
            return ch;
        }
    }
    return NULL;
}

static QcomGlinkChan *glink_find_by_lcid(QcomModemState *s, uint16_t lcid)
{
    for (int i = 0; i < QCOM_MODEM_MAX_CHANS; i++) {
        if (s->chans[i].used && s->chans[i].lcid == lcid) {
            return &s->chans[i];
        }
    }
    return NULL;
}

static QcomGlinkChan *glink_find_by_rcid(QcomModemState *s, uint16_t rcid)
{
    for (int i = 0; i < QCOM_MODEM_MAX_CHANS; i++) {
        if (s->chans[i].used && s->chans[i].remote_open &&
            s->chans[i].rcid == rcid) {
            return &s->chans[i];
        }
    }
    return NULL;
}

static void glink_advertise_intents(QcomModemState *s, QcomGlinkChan *ch)
{
    /* Advertise 8 reusable 16 KiB RX intents for APPS -> MPSS traffic */
    uint8_t payload[8 * 8];

    for (uint32_t i = 0; i < 8; i++) {
        stl_le_p(payload + i * 8 + 0, 16384);
        stl_le_p(payload + i * 8 + 4, i + 1);
    }
    glink_send_cmd(s, GLINK_CMD_INTENT, ch->lcid, 8, payload, sizeof(payload));
}

static bool glink_try_send_data(QcomModemState *s, QcomGlinkChan *ch,
                                const uint8_t *data, size_t len)
{
    int idx = -1;
    uint32_t liid;
    uint8_t hdr[16];

    if (!ch || !ch->local_open || !ch->remote_open) {
        return false;
    }
    for (unsigned i = 0; i < ch->num_intents; i++) {
        if (ch->intents[i].size >= len) {
            idx = i;
            break;
        }
    }
    if (idx < 0) {
        return false;
    }
    if (glink_tx_avail(s) < QEMU_ALIGN_UP(16 + len, 8)) {
        return false;
    }
    liid = ch->intents[idx].id;
    memmove(&ch->intents[idx], &ch->intents[idx + 1],
            (ch->num_intents - idx - 1) * sizeof(ch->intents[0]));
    ch->num_intents--;

    stw_le_p(hdr + 0, GLINK_CMD_TX_DATA);
    stw_le_p(hdr + 2, ch->lcid);
    stl_le_p(hdr + 4, liid);
    stl_le_p(hdr + 8, len);
    stl_le_p(hdr + 12, 0);
    glink_tx_write(s, hdr, 16, data, len);
    return true;
}

static void glink_flush_txq(QcomModemState *s)
{
    while (s->txq_head != s->txq_tail) {
        QcomTxQueued *q = &s->txq[s->txq_head];
        QcomGlinkChan *ch = glink_find_by_lcid(s, q->lcid);

        if (!ch || !ch->local_open || !ch->remote_open) {
            break;
        }
        if (!glink_try_send_data(s, ch, q->data, q->len)) {
            glink_send_cmd(s, GLINK_CMD_RX_INTENT_REQ, ch->lcid,
                           (uint32_t)q->len, NULL, 0);
            break;
        }
        g_free(q->data);
        q->data = NULL;
        s->txq_head = (s->txq_head + 1) % QCOM_MODEM_MAX_TXQ;
    }
}

static void glink_queue_send(QcomModemState *s, uint16_t lcid,
                             const uint8_t *data, size_t len)
{
    QcomGlinkChan *ch = glink_find_by_lcid(s, lcid);
    unsigned next;

    if (s->txq_head == s->txq_tail && glink_try_send_data(s, ch, data, len)) {
        return;
    }
    next = (s->txq_tail + 1) % QCOM_MODEM_MAX_TXQ;
    if (next == s->txq_head) {
        MLOG("glink_queue_send TXQ OVERFLOW len=%zu", len);
        return;
    }
    s->txq[s->txq_tail].lcid = lcid;
    s->txq[s->txq_tail].data = g_memdup2(data, len);
    s->txq[s->txq_tail].len = len;
    s->txq_tail = next;
    glink_flush_txq(s);
}

/* ---- QRTR v1 Router ---- */

static void qrtr_send_pkt(QcomModemState *s, uint32_t type,
                          uint32_t src_node, uint32_t src_port,
                          uint32_t dst_node, uint32_t dst_port,
                          const void *payload, size_t plen)
{
    /* Linux net/qrtr/qrtr.c requires total == 32 + ALIGN(plen, 4) */
    size_t total = 32 + QEMU_ALIGN_UP(plen, 4);
    g_autofree uint8_t *buf = g_malloc0(total);

    if (!s->ipcrtr_lcid) {
        return;
    }
    stl_le_p(buf + 0, QRTR_PROTO_VER_1);
    stl_le_p(buf + 4, type);
    stl_le_p(buf + 8, src_node);
    stl_le_p(buf + 12, src_port);
    stl_le_p(buf + 16, 0);          /* confirm_rx */
    stl_le_p(buf + 20, plen);
    stl_le_p(buf + 24, dst_node);
    stl_le_p(buf + 28, dst_port);
    if (plen && payload) {
        memcpy(buf + 32, payload, plen);
    }
    glink_queue_send(s, s->ipcrtr_lcid, buf, total);
}

static void qrtr_send_new_server(QcomModemState *s, uint32_t dst_node,
                                 uint32_t dst_port, const QcomQrtrService *svc)
{
    uint8_t ctrl[20] = { 0 };

    stl_le_p(ctrl + 0, QRTR_TYPE_NEW_SERVER);
    stl_le_p(ctrl + 4, svc->service);
    stl_le_p(ctrl + 8, svc->instance);
    stl_le_p(ctrl + 12, QRTR_NODE_MPSS);
    stl_le_p(ctrl + 16, svc->port);
    qrtr_send_pkt(s, QRTR_TYPE_NEW_SERVER, QRTR_NODE_MPSS, QRTR_PORT_CTRL,
                  dst_node, dst_port, ctrl, sizeof(ctrl));
}

static void qrtr_announce_all(QcomModemState *s, uint32_t dst_node,
                              uint32_t dst_port)
{
    for (unsigned i = 0; i < s->num_svcs; i++) {
        qrtr_send_new_server(s, dst_node, dst_port, &s->svcs[i]);
    }
}

static void qrtr_send_hello(QcomModemState *s)
{
    uint8_t ctrl[20] = { 0 };

    stl_le_p(ctrl + 0, QRTR_TYPE_HELLO);
    qrtr_send_pkt(s, QRTR_TYPE_HELLO, QRTR_NODE_MPSS, QRTR_PORT_CTRL,
                  QRTR_NODE_APPS, QRTR_PORT_CTRL, ctrl, sizeof(ctrl));
    s->qrtr_hello_sent = true;
    qrtr_announce_all(s, QRTR_NODE_APPS, QRTR_PORT_CTRL);
}

void qcom_modem_send_qmi(QcomModemState *s, uint32_t src_port,
                         uint32_t dst_node, uint32_t dst_port,
                         uint8_t qmi_type, uint16_t txn_id,
                         uint16_t msg_id, const uint8_t *tlvs,
                         size_t tlv_len)
{
    g_autofree uint8_t *msg = g_malloc(7 + tlv_len);

    msg[0] = qmi_type;
    stw_le_p(msg + 1, txn_id);
    stw_le_p(msg + 3, msg_id);
    stw_le_p(msg + 5, tlv_len);
    if (tlv_len && tlvs) {
        memcpy(msg + 7, tlvs, tlv_len);
    }
    qrtr_send_pkt(s, QRTR_TYPE_DATA, QRTR_NODE_MPSS, src_port,
                  dst_node, dst_port, msg, 7 + tlv_len);
}

static void qrtr_handle_rx(QcomModemState *s, const uint8_t *buf, size_t len)
{
    uint32_t ver, type, src_node, src_port, confirm_rx, size, dst_port;
    const uint8_t *payload;

    if (len < 32) {
        return;
    }
    ver = ldl_le_p(buf + 0);
    if (ver != QRTR_PROTO_VER_1) {
        return;
    }
    type = ldl_le_p(buf + 4);
    src_node = ldl_le_p(buf + 8);
    src_port = ldl_le_p(buf + 12);
    confirm_rx = ldl_le_p(buf + 16);
    size = ldl_le_p(buf + 20);
    dst_port = ldl_le_p(buf + 28);
    if (32 + size > len) {
        size = len - 32;
    }
    payload = buf + 32;

    if (confirm_rx) {
        uint8_t ctrl[20] = { 0 };

        stl_le_p(ctrl + 0, QRTR_TYPE_RESUME_TX);
        stl_le_p(ctrl + 4, QRTR_NODE_MPSS);
        stl_le_p(ctrl + 8, dst_port);
        qrtr_send_pkt(s, QRTR_TYPE_RESUME_TX, QRTR_NODE_MPSS, QRTR_PORT_CTRL,
                      src_node, QRTR_PORT_CTRL, ctrl, sizeof(ctrl));
    }

    switch (type) {
    case QRTR_TYPE_HELLO:
        if (!s->qrtr_hello_sent) {
            qrtr_send_hello(s);
        } else {
            qrtr_announce_all(s, src_node, QRTR_PORT_CTRL);
        }
        break;
    case QRTR_TYPE_NEW_LOOKUP:
        if (size >= 20) {
            uint32_t want_svc = ldl_le_p(payload + 4);
            uint32_t want_inst = ldl_le_p(payload + 8);
            bool matched = false;

            for (unsigned i = 0; i < s->num_svcs; i++) {
                if ((want_svc == 0 || s->svcs[i].service == want_svc) &&
                    (want_inst == 0 || s->svcs[i].instance == want_inst)) {
                    qrtr_send_new_server(s, src_node, src_port, &s->svcs[i]);
                    matched = true;
                }
            }
            MLOG("QRTR NEW_LOOKUP svc=0x%02x inst=0x%x from %u:%u matched=%d",
                 want_svc, want_inst, src_node, src_port, matched);
        }
        break;
    case QRTR_TYPE_DATA:
        if (size >= 7) {
            uint8_t qtype = payload[0];
            uint16_t txn = lduw_le_p(payload + 1);
            uint16_t mid = lduw_le_p(payload + 3);
            uint16_t mlen = lduw_le_p(payload + 5);

            if (7 + mlen > size) {
                mlen = size - 7;
            }
            if (qtype == QMI_TYPE_REQ) {
                for (unsigned i = 0; i < s->num_svcs; i++) {
                    if (s->svcs[i].port == dst_port && s->svcs[i].handler) {
                        if (mlog_on()) {
                            char hex[192] = { 0 };
                            size_t n = MIN(mlen, 48);
                            for (size_t k = 0; k < n; k++) {
                                sprintf(hex + k * 3, "%02x ", payload[7 + k]);
                            }
                            MLOG("QMI REQ svc=0x%02x port=%u mid=0x%04x txn=%u len=%u [%s]",
                                 s->svcs[i].service, dst_port, mid, txn, mlen, hex);
                        }
                        s->svcs[i].handler(s, s->svcs[i].opaque, src_node,
                                           src_port, s->svcs[i].service, txn,
                                           mid, payload + 7, mlen);
                        return;
                    }
                }
                MLOG("QMI REQ unhandled port=%u mid=0x%04x", dst_port, mid);
            }
        }
        break;
    default:
        break;
    }
}

/* ---- QMI TLV helpers ---- */

typedef struct QmiBuf {
    uint8_t data[2048];
    size_t len;
} QmiBuf;

static void qmi_add_tlv(QmiBuf *b, uint8_t type, const void *val, uint16_t vlen)
{
    if (b->len + 3 + vlen > sizeof(b->data)) {
        return;
    }
    b->data[b->len] = type;
    stw_le_p(b->data + b->len + 1, vlen);
    if (vlen && val) {
        memcpy(b->data + b->len + 3, val, vlen);
    }
    b->len += 3 + vlen;
}

static void qmi_add_result(QmiBuf *b, uint16_t result, uint16_t err)
{
    uint8_t v[4];

    stw_le_p(v + 0, result);
    stw_le_p(v + 2, err);
    qmi_add_tlv(b, 0x02, v, 4);
}

static void qmi_add_u8(QmiBuf *b, uint8_t type, uint8_t val)
{
    qmi_add_tlv(b, type, &val, 1);
}

static void qmi_add_u16(QmiBuf *b, uint8_t type, uint16_t val)
{
    uint8_t v[2];

    stw_le_p(v, val);
    qmi_add_tlv(b, type, v, 2);
}

static void qmi_add_u64(QmiBuf *b, uint8_t type, uint64_t val)
{
    uint8_t v[8];

    stq_le_p(v, val);
    qmi_add_tlv(b, type, v, 8);
}

static void qmi_add_str(QmiBuf *b, uint8_t type, const char *str)
{
    qmi_add_tlv(b, type, str, (uint16_t)strlen(str));
}

static const uint8_t *qmi_find_tlv(const uint8_t *tlvs, size_t len,
                                   uint8_t want, uint16_t *out_len)
{
    size_t pos = 0;

    while (pos + 3 <= len) {
        uint8_t t = tlvs[pos];
        uint16_t l = lduw_le_p(tlvs + pos + 1);

        if (pos + 3 + l > len) {
            break;
        }
        if (t == want) {
            if (out_len) {
                *out_len = l;
            }
            return tlvs + pos + 3;
        }
        pos += 3 + l;
    }
    return NULL;
}

/* ---- QMI Fake Modem Services ---- */

static void qmi_add_sub(QcomQrtrPeer *list, unsigned *count,
                        uint32_t node, uint32_t port)
{
    for (unsigned i = 0; i < *count; i++) {
        if (list[i].node == node && list[i].port == port) {
            return;
        }
    }
    if (*count < QCOM_MODEM_MAX_SUBS) {
        list[*count].node = node;
        list[*count].port = port;
        (*count)++;
    }
}

static void qmi_nas_fill_serving_system(QmiBuf *b, bool online)
{
    uint8_t ss[6] = {
        online ? 1 : 0, /* REGISTERED / NOT_REGISTERED */
        online ? 1 : 2, /* CS ATTACHED / DETACHED */
        online ? 1 : 2, /* PS ATTACHED / DETACHED */
        2,              /* 3GPP */
        online ? 1 : 0, /* num_radio_if */
        8,              /* LTE */
    };
    uint8_t plmn[32] = { 0 };
    size_t nlen = strlen(TEST_OPER_NAME);
    uint8_t dcap[2] = { 1, 11 /* LTE */ };

    qmi_add_tlv(b, 0x01, ss, online ? 6 : 5);
    if (online) {
        qmi_add_u8(b, 0x10, 1);        /* roaming = OFF */
        qmi_add_tlv(b, 0x11, dcap, 2);
        stw_le_p(plmn + 0, 1);          /* MCC 001 */
        stw_le_p(plmn + 2, 1);          /* MNC 01 */
        plmn[4] = nlen;
        memcpy(plmn + 5, TEST_OPER_NAME, nlen);
        qmi_add_tlv(b, 0x12, plmn, 5 + nlen);
        qmi_add_u16(b, 0x1d, 1);       /* LTE TAC */
    }
}

static void qmi_nas_fill_sys_info(QmiBuf *b, bool online)
{
    uint8_t srv[3] = {
        online ? 2 : 0, /* FULL / NO_SRV */
        online ? 2 : 0,
        online ? 1 : 0, /* is_pref_data_path */
    };
    uint8_t lte[29] = { 0 };

    qmi_add_tlv(b, 0x14, srv, sizeof(srv));
    if (online) {
        lte[0] = 1; lte[1] = 3;         /* srv_domain = CS_PS */
        lte[2] = 1; lte[3] = 3;         /* srv_cap = CS_PS */
        lte[4] = 1; lte[5] = 0;         /* roam_status = OFF */
        lte[6] = 1; lte[7] = 0;         /* forbidden = 0 */
        lte[8] = 0;                     /* lac_valid */
        lte[11] = 1;                    /* cell_id_valid */
        stl_le_p(lte + 12, 0x00001001); /* cell_id */
        lte[16] = 0;                    /* reg_reject_valid */
        lte[19] = 1;                    /* network_id_valid */
        lte[20] = '0'; lte[21] = '0'; lte[22] = '1';
        lte[23] = '0'; lte[24] = '1'; lte[25] = 0xff;
        lte[26] = 1;                    /* tac_valid */
        stw_le_p(lte + 27, 1);          /* tac = 1 */
        qmi_add_tlv(b, 0x19, lte, sizeof(lte));
    }
}

static void qmi_nas_fill_sig_info(QmiBuf *b)
{
    uint8_t lte[6];

    lte[0] = (uint8_t)(int8_t)-65;              /* RSSI */
    lte[1] = (uint8_t)(int8_t)-8;               /* RSRQ */
    stw_le_p(lte + 2, (uint16_t)(int16_t)-85);  /* RSRP */
    stw_le_p(lte + 4, (uint16_t)(int16_t)180);  /* SNR (18.0 dB) */
    qmi_add_tlv(b, 0x14, lte, sizeof(lte));
}

static void qmi_notify_op_mode(QcomModemState *s)
{
    QmiBuf db = { .len = 0 };
    QmiBuf nb_sys = { .len = 0 };
    QmiBuf nb_ss = { .len = 0 };
    QmiBuf nb_sig = { .len = 0 };
    bool online = (s->op_mode == 0);

    qmi_add_u8(&db, 0x14, s->op_mode);
    for (unsigned i = 0; i < s->num_dms_subs; i++) {
        qcom_modem_send_qmi(s, 11, s->dms_subs[i].node, s->dms_subs[i].port,
                            QMI_TYPE_IND, ++s->ind_txn, 0x0001,
                            db.data, db.len);
    }

    qmi_nas_fill_sys_info(&nb_sys, online);
    qmi_nas_fill_serving_system(&nb_ss, online);
    qmi_nas_fill_sig_info(&nb_sig);
    for (unsigned i = 0; i < s->num_nas_subs; i++) {
        qcom_modem_send_qmi(s, 12, s->nas_subs[i].node, s->nas_subs[i].port,
                            QMI_TYPE_IND, ++s->ind_txn, 0x004e,
                            nb_sys.data, nb_sys.len);
        qcom_modem_send_qmi(s, 12, s->nas_subs[i].node, s->nas_subs[i].port,
                            QMI_TYPE_IND, ++s->ind_txn, 0x0024,
                            nb_ss.data, nb_ss.len);
        if (online) {
            qcom_modem_send_qmi(s, 12, s->nas_subs[i].node, s->nas_subs[i].port,
                                QMI_TYPE_IND, ++s->ind_txn, 0x0051,
                                nb_sig.data, nb_sig.len);
        }
    }
}

static void qmi_dms_handle(QcomModemState *s, void *opaque,
                           uint32_t src_node, uint32_t src_port,
                           uint32_t service, uint16_t txn, uint16_t mid,
                           const uint8_t *tlvs, size_t tlv_len)
{
    QmiBuf b = { .len = 0 };
    uint16_t l;
    const uint8_t *v;
    bool mode_changed = false;

    qmi_add_result(&b, 0, 0);
    switch (mid) {
    case 0x0001: /* SET_EVENT_REPORT */
        qmi_add_sub(s->dms_subs, &s->num_dms_subs, src_node, src_port);
        break;
    case 0x0020: { /* GET_DEVICE_CAP */
        uint8_t cap[14] = { 0 };

        stl_le_p(cap + 0, 50000000);    /* max_tx_channel_rate */
        stl_le_p(cap + 4, 150000000);   /* max_rx_channel_rate */
        cap[8] = 3;                     /* SIMULTANEOUS_CS_AND_PS */
        cap[9] = 2;                     /* DMS_SIM_SUPPORTED_V01 */
        cap[10] = 3;                    /* radio_if_list len */
        cap[11] = 4;                    /* GSM */
        cap[12] = 5;                    /* UMTS */
        cap[13] = 8;                    /* LTE */
        qmi_add_tlv(&b, 0x01, cap, sizeof(cap));
        qmi_add_u8(&b, 0x11, 2);        /* max_active_subscriptions */
        qmi_add_u8(&b, 0x12, 2);        /* max_subscriptions */
        break;
    }
    case 0x0021: /* GET_DEVICE_MFR */
        qmi_add_str(&b, 0x01, "Fairphone");
        break;
    case 0x0022: /* GET_DEVICE_MODEL_ID */
        qmi_add_str(&b, 0x01, "FP4");
        break;
    case 0x0023: /* GET_DEVICE_REV_ID */
        qmi_add_str(&b, 0x01, "MPSS.HI.2.0.c7-QEMU");
        break;
    case 0x0025: /* GET_DEVICE_SERIAL_NUMBERS */
        qmi_add_str(&b, 0x11, TEST_IMEI);
        qmi_add_str(&b, 0x12, TEST_MEID);
        qmi_add_str(&b, 0x13, "01");
        break;
    case 0x002d: /* GET_OPERATING_MODE */
        qmi_add_u8(&b, 0x01, s->op_mode);
        break;
    case 0x002e: /* SET_OPERATING_MODE */
        v = qmi_find_tlv(tlvs, tlv_len, 0x01, &l);
        if (v && l >= 1) {
            s->op_mode = v[0];
            mode_changed = true;
            MLOG("DMS SET_OPERATING_MODE -> %u", s->op_mode);
        }
        break;
    case 0x0049: /* GET_BAND_CAP */
        qmi_add_u64(&b, 0x01, 0x0000000000ffffffULL);
        qmi_add_u64(&b, 0x10, 0x00000000000fffffULL);
        break;
    case 0x0051: /* GET_SW_VERSION */
        qmi_add_str(&b, 0x01, "MPSS.HI.2.0.c7-QEMU");
        break;
    case 0x0054: /* BIND_SUBSCRIPTION */
        break;
    case 0x005c: { /* GET_MAC_ADDRESS */
        uint8_t mac[7] = { 6, 0x02, 0x00, 0x46, 0x50, 0x04, 0x01 };
        uint32_t dev_type = 0;

        v = qmi_find_tlv(tlvs, tlv_len, 0x01, &l);
        if (v && l >= 4) {
            dev_type = ldl_le_p(v);
        }
        mac[6] = (uint8_t)(dev_type + 1);
        qmi_add_tlv(&b, 0x10, mac, sizeof(mac));
        break;
    }
    default:
        qemu_log_mask(LOG_UNIMP, "qcom-modem: DMS msg 0x%04x\n", mid);
        break;
    }
    qcom_modem_send_qmi(s, 11, src_node, src_port, QMI_TYPE_RESP, txn, mid,
                        b.data, b.len);
    if (mode_changed) {
        qmi_notify_op_mode(s);
    }
}

static size_t uim_ef_data(uint16_t file_id, uint8_t *out, size_t max_len)
{
    /* Official 3GPP test SIM (MCC=001, MNC=01, IMSI=001010123456789) */
    static const uint8_t ef_iccid[] = {
        0x98, 0x10, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
    };
    static const uint8_t ef_imsi[] = {
        0x08, 0x09, 0x10, 0x10, 0x10, 0x32, 0x54, 0x76, 0x98,
    };
    static const uint8_t ef_ad[] = { 0x00, 0x00, 0x00, 0x02 };
    static const uint8_t ef_spn[] = {
        0x00, 'F', 'a', 'i', 'r', 'p', 'h', 'o', 'n', 'e', ' ',
        'T', 'e', 's', 't', 0xff, 0xff,
    };
    static const uint8_t ef_ust[] = {
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    };
    static const uint8_t ef_loci[] = {
        0xff, 0xff, 0xff, 0xff, 0x00, 0xf1, 0x10, 0x00, 0x01, 0xff, 0x00,
    };
    const uint8_t *src = NULL;
    size_t n = 0;

    switch (file_id) {
    case 0x2fe2: src = ef_iccid; n = sizeof(ef_iccid); break;
    case 0x6f07: src = ef_imsi; n = sizeof(ef_imsi); break;
    case 0x6fad: src = ef_ad; n = sizeof(ef_ad); break;
    case 0x6f46: src = ef_spn; n = sizeof(ef_spn); break;
    case 0x6f38: src = ef_ust; n = sizeof(ef_ust); break;
    case 0x6f7e: src = ef_loci; n = sizeof(ef_loci); break;
    default:
        n = MIN(max_len, 16);
        memset(out, 0xff, n);
        return n;
    }
    n = MIN(n, max_len);
    memcpy(out, src, n);
    return n;
}

static void qmi_uim_handle(QcomModemState *s, void *opaque,
                           uint32_t src_node, uint32_t src_port,
                           uint32_t service, uint16_t txn, uint16_t mid,
                           const uint8_t *tlvs, size_t tlv_len)
{
    QmiBuf b = { .len = 0 };
    uint16_t l;
    const uint8_t *v;

    if (mid == 0x003f || mid == 0x0042) { /* OPEN/LOGICAL_CHANNEL */
        uint8_t sw[2] = { 0x6a, 0x82 }; /* ISO 7816: AID not found */

        qmi_add_result(&b, 1, 0x0003);  /* QMI_RESULT_FAILURE, INTERNAL */
        qmi_add_tlv(&b, 0x10, sw, sizeof(sw));
        qcom_modem_send_qmi(s, 15, src_node, src_port, QMI_TYPE_RESP, txn, mid,
                            b.data, b.len);
        return;
    }

    qmi_add_result(&b, 0, 0);
    switch (mid) {
    case 0x002f: { /* GET_CARD_STATUS */
        static const uint8_t usim_aid[16] = {
            0xa0, 0x00, 0x00, 0x00, 0x87, 0x10, 0x02, 0xff,
            0x86, 0xff, 0xff, 0x89, 0xff, 0xff, 0xff, 0xff,
        };
        uint8_t cs[80] = { 0 };
        size_t p = 0;

        stw_le_p(cs + p, 0x0000); p += 2;   /* index_gw_pri = slot 0, app 0 */
        stw_le_p(cs + p, 0xffff); p += 2;   /* index_1x_pri */
        stw_le_p(cs + p, 0xffff); p += 2;   /* index_gw_sec */
        stw_le_p(cs + p, 0xffff); p += 2;   /* index_1x_sec */
        cs[p++] = 2;                        /* num_slots = 2 (DSDS) */
        /* Slot 0: virtual test USIM PRESENT & READY */
        cs[p++] = 1;                        /* card_state = PRESENT */
        cs[p++] = 0;                        /* upin_state */
        cs[p++] = 3;                        /* upin_retries */
        cs[p++] = 10;                       /* upuk_retries */
        cs[p++] = 0;                        /* error_code */
        cs[p++] = 1;                        /* num_apps */
        cs[p++] = 2;                        /* app_type = USIM */
        cs[p++] = 7;                        /* app_state = READY */
        cs[p++] = 0;                        /* perso_state */
        cs[p++] = 0;                        /* perso_feature */
        cs[p++] = 0;                        /* perso_retries */
        cs[p++] = 0;                        /* perso_unblock_retries */
        cs[p++] = sizeof(usim_aid);
        memcpy(cs + p, usim_aid, sizeof(usim_aid));
        p += sizeof(usim_aid);
        cs[p++] = 0;                        /* upin_replaces_pin1 */
        cs[p++] = 3;                        /* pin1_state = DISABLED */
        cs[p++] = 3;                        /* pin1_retries */
        cs[p++] = 10;                       /* puk1_retries */
        cs[p++] = 3;                        /* pin2_state = DISABLED */
        cs[p++] = 3;                        /* pin2_retries */
        cs[p++] = 10;                       /* puk2_retries */
        /* Slot 1: empty (ABSENT) */
        cs[p++] = 0;                        /* card_state = ABSENT */
        cs[p++] = 0;                        /* upin_state */
        cs[p++] = 0;                        /* upin_retries */
        cs[p++] = 0;                        /* upuk_retries */
        cs[p++] = 3;                        /* error_code = NO_CARD */
        cs[p++] = 0;                        /* num_apps = 0 */
        qmi_add_tlv(&b, 0x10, cs, p);
        break;
    }
    case 0x0039: { /* GET_LABEL */
        uint8_t lbl[32] = { 0 };
        size_t nlen = strlen(TEST_OPER_NAME);

        lbl[0] = nlen;
        memcpy(lbl + 1, TEST_OPER_NAME, nlen);
        qmi_add_tlv(&b, 0x10, lbl, 1 + nlen);
        break;
    }
    case 0x0047: { /* GET_SLOTS_STATUS */
        static const uint8_t iccid[10] = {
            0x98, 0x10, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
        };
        uint8_t ss[32] = { 0 };
        size_t p = 0;

        ss[p++] = 2;                        /* num_slots = 2 */
        /* Slot 0: PRESENT & ACTIVE */
        ss[p++] = 1;                        /* card_state = PRESENT */
        ss[p++] = 2;                        /* slot_state = ACTIVE */
        ss[p++] = 1;                        /* logical_slot = 1 */
        ss[p++] = sizeof(iccid);
        memcpy(ss + p, iccid, sizeof(iccid));
        p += sizeof(iccid);
        /* Slot 1: ABSENT & ACTIVE */
        ss[p++] = 0;                        /* card_state = ABSENT */
        ss[p++] = 2;                        /* slot_state = ACTIVE */
        ss[p++] = 2;                        /* logical_slot = 2 */
        ss[p++] = 0;                        /* iccid_len = 0 */
        qmi_add_tlv(&b, 0x10, ss, p);
        break;
    }
    case 0x0020: /* READ_TRANSPARENT */
    case 0x0021: /* READ_RECORD */ {
        uint16_t fid = 0;
        uint8_t sw[2] = { 0x90, 0x00 };
        uint8_t res[66];
        size_t n;

        v = qmi_find_tlv(tlvs, tlv_len, 0x02, &l);
        if (v && l >= 2) {
            fid = lduw_le_p(v);
        }
        n = uim_ef_data(fid, res + 2, sizeof(res) - 2);
        stw_le_p(res, n);
        qmi_add_tlv(&b, 0x10, sw, 2);
        qmi_add_tlv(&b, 0x11, res, 2 + n);
        break;
    }
    case 0x0022: { /* GET_FILE_ATTRIBUTES */
        uint16_t fid = 0;
        uint8_t sw[2] = { 0x90, 0x00 };
        uint8_t dummy[64];
        uint8_t attr[24] = { 0 };
        size_t n;

        v = qmi_find_tlv(tlvs, tlv_len, 0x02, &l);
        if (v && l >= 2) {
            fid = lduw_le_p(v);
        }
        n = uim_ef_data(fid, dummy, sizeof(dummy));
        stw_le_p(attr + 0, n);              /* file_size */
        stw_le_p(attr + 2, fid);            /* file_id */
        attr[4] = 2;                        /* TRANSPARENT */
        stw_le_p(attr + 5, 0);              /* rec_size */
        stw_le_p(attr + 7, 0);              /* rec_count */
        qmi_add_tlv(&b, 0x10, sw, 2);
        qmi_add_tlv(&b, 0x11, attr, 18);
        break;
    }
    default:
        qemu_log_mask(LOG_UNIMP, "qcom-modem: UIM msg 0x%04x\n", mid);
        break;
    }
    qcom_modem_send_qmi(s, 15, src_node, src_port, QMI_TYPE_RESP, txn, mid,
                        b.data, b.len);
}

static void qmi_nas_handle(QcomModemState *s, void *opaque,
                           uint32_t src_node, uint32_t src_port,
                           uint32_t service, uint16_t txn, uint16_t mid,
                           const uint8_t *tlvs, size_t tlv_len)
{
    QmiBuf b = { .len = 0 };
    bool online = (s->op_mode == 0);

    qmi_add_result(&b, 0, 0);
    switch (mid) {
    case 0x0003: /* INDICATION_REGISTER */
        qmi_add_sub(s->nas_subs, &s->num_nas_subs, src_node, src_port);
        break;
    case 0x0020: { /* GET_SIGNAL_STRENGTH */
        uint8_t sig[2] = { (uint8_t)(int8_t)-65, 8 /* LTE */ };
        uint8_t rsrp[2];

        qmi_add_tlv(&b, 0x01, sig, 2);
        stw_le_p(rsrp, (uint16_t)(int16_t)-85);
        qmi_add_tlv(&b, 0x14, rsrp, 2);
        break;
    }
    case 0x0024: /* GET_SERVING_SYSTEM */
        qmi_nas_fill_serving_system(&b, online);
        break;
    case 0x0025: { /* GET_HOME_NETWORK */
        uint8_t hn[32] = { 0 };
        size_t nlen = strlen(TEST_OPER_NAME);

        stw_le_p(hn + 0, 1);                /* MCC 001 */
        stw_le_p(hn + 2, 1);                /* MNC 01 */
        hn[4] = nlen;
        memcpy(hn + 5, TEST_OPER_NAME, nlen);
        qmi_add_tlv(&b, 0x01, hn, 5 + nlen);
        break;
    }
    case 0x0033: /* SET_SYSTEM_SELECTION_PREFERENCE */
        break;
    case 0x0034: { /* GET_SYSTEM_SELECTION_PREFERENCE */
        uint8_t nsel[5] = { 0 };            /* mode=0 AUTOMATIC, mcc=0, mnc=0 */

        qmi_add_u16(&b, 0x11, 0x001c);      /* GSM | UMTS | LTE */
        qmi_add_u16(&b, 0x14, 0x00ff);      /* ROAM_PREF_ANY */
        qmi_add_tlv(&b, 0x16, nsel, sizeof(nsel));
        break;
    }
    case 0x0039: { /* GET_OPERATOR_NAME_DATA */
        uint8_t spn[32] = { 0 };
        size_t nlen = strlen(TEST_OPER_NAME);

        spn[0] = 0;                         /* display_cond */
        spn[1] = nlen;
        memcpy(spn + 2, TEST_OPER_NAME, nlen);
        qmi_add_tlv(&b, 0x10, spn, 2 + nlen);
        break;
    }
    case 0x0043: { /* GET_CELL_LOCATION_INFO */
        if (online) {
            uint8_t lte[19] = { 0 };

            lte[0] = 1;                     /* ue_in_idle */
            lte[1] = 0x00;                  /* PLMN BCD 001-01 */
            lte[2] = 0xf1;
            lte[3] = 0x10;
            stw_le_p(lte + 4, 1);           /* tac = 1 */
            stl_le_p(lte + 6, 0x00001001);  /* global_cell_id */
            stw_le_p(lte + 10, 300);        /* earfcn */
            stw_le_p(lte + 12, 1);          /* serving_cell_id (PCI) */
            lte[14] = 5;
            lte[15] = 10;
            lte[16] = 4;
            lte[17] = 20;
            lte[18] = 0;                    /* neighbor cells = 0 */
            qmi_add_tlv(&b, 0x13, lte, sizeof(lte));
        }
        break;
    }
    case 0x004d: /* GET_SYS_INFO */
        qmi_nas_fill_sys_info(&b, online);
        break;
    case 0x004f: /* GET_SIG_INFO */
        qmi_nas_fill_sig_info(&b);
        break;
    case 0x003a: { /* GET_RF_BAND_INFO */
        uint8_t rf[6] = { 0 };

        rf[0] = 1;                          /* count = 1 */
        rf[1] = 8;                          /* LTE */
        stw_le_p(rf + 2, 120);              /* LTE Band 1 */
        stw_le_p(rf + 4, 300);              /* EARFCN */
        qmi_add_tlv(&b, 0x01, rf, sizeof(rf));
        break;
    }
    default:
        qemu_log_mask(LOG_UNIMP, "qcom-modem: NAS msg 0x%04x\n", mid);
        break;
    }
    qcom_modem_send_qmi(s, 12, src_node, src_port, QMI_TYPE_RESP, txn, mid,
                        b.data, b.len);
}

static void qmi_generic_ok(QcomModemState *s, void *opaque,
                           uint32_t src_node, uint32_t src_port,
                           uint32_t service, uint16_t txn, uint16_t mid,
                           const uint8_t *tlvs, size_t tlv_len)
{
    uint32_t my_port = (uint32_t)(uintptr_t)opaque;
    QmiBuf b = { .len = 0 };

    qemu_log_mask(LOG_UNIMP, "qcom-modem: svc 0x%02x msg 0x%04x\n",
                  service, mid);
    qmi_add_result(&b, 0, 0);
    qcom_modem_send_qmi(s, my_port, src_node, src_port, QMI_TYPE_RESP, txn,
                        mid, b.data, b.len);
}

/* ---- GLINK command pump ---- */

static void glink_handle_channel_rx(QcomModemState *s, QcomGlinkChan *ch,
                                    const uint8_t *data, size_t len)
{
    if (!strcmp(ch->name, "IPCRTR")) {
        qrtr_handle_rx(s, data, len);
    }
}

static void glink_open_local(QcomModemState *s, const char *name)
{
    QcomGlinkChan *ch = glink_find_by_name(s, name);
    size_t nlen;

    if (!ch || ch->local_open) {
        return;
    }
    nlen = strlen(ch->name) + 1;
    MLOG("GLINK TX OPEN '%s' lcid=%u", ch->name, ch->lcid);
    glink_send_cmd(s, GLINK_CMD_OPEN, ch->lcid, nlen, ch->name, nlen);
    glink_advertise_intents(s, ch);
    if (!strcmp(ch->name, "IPCRTR")) {
        s->ipcrtr_lcid = ch->lcid;
    }
}

static void glink_pump_rx(QcomModemState *s)
{
    if (!glink_ensure_fifos(s)) {
        return;
    }
    if (!s->glink_version_sent) {
        s->glink_version_sent = true;
        glink_send_cmd(s, GLINK_CMD_VERSION, 1, 1, NULL, 0);
    }

    while (glink_rx_avail(s) >= 8) {
        uint8_t hdr[8];
        uint16_t cmd, p1;
        uint32_t p2;
        uint32_t avail = glink_rx_avail(s);

        glink_rx_peek(s, hdr, 0, 8);
        cmd = lduw_le_p(hdr + 0);
        p1 = lduw_le_p(hdr + 2);
        p2 = ldl_le_p(hdr + 4);

        switch (cmd) {
        case GLINK_CMD_VERSION:
            glink_rx_advance(s, 8);
            /* Support GLINK_FEATURE_INTENT_REUSE (BIT(0)) if offered */
            glink_send_cmd(s, GLINK_CMD_VERSION_ACK, p1, p2 & 1u, NULL, 0);
            break;
        case GLINK_CMD_VERSION_ACK:
            glink_rx_advance(s, 8);
            /* Announce MPSS channels so Linux rpmsg drivers (qrtr) probe */
            glink_open_local(s, "IPCRTR");
            glink_open_local(s, "glink_ssr");
            break;
        case GLINK_CMD_OPEN: {
            size_t total = 8 + QEMU_ALIGN_UP(p2, 8);
            char name[32] = { 0 };
            QcomGlinkChan *ch;

            if (avail < total) {
                return;
            }
            glink_rx_peek(s, name, 8, MIN(p2, sizeof(name) - 1));
            glink_rx_advance(s, total);
            MLOG("GLINK RX OPEN '%s' rcid=%u", name, p1);
            ch = glink_find_by_name(s, name);
            if (ch) {
                ch->rcid = p1;
                ch->remote_open = true;
                glink_send_cmd(s, GLINK_CMD_OPEN_ACK, ch->rcid, 0, NULL, 0);
                if (!ch->local_open) {
                    glink_open_local(s, ch->name);
                } else if (!strcmp(ch->name, "IPCRTR") && !s->qrtr_hello_sent) {
                    s->ipcrtr_lcid = ch->lcid;
                    qrtr_send_hello(s);
                }
                glink_flush_txq(s);
            }
            break;
        }
        case GLINK_CMD_OPEN_ACK: {
            QcomGlinkChan *ch = glink_find_by_lcid(s, p1);

            glink_rx_advance(s, 8);
            if (ch) {
                ch->local_open = true;
                MLOG("GLINK RX OPEN_ACK '%s' lcid=%u (remote_open=%d)",
                     ch->name, ch->lcid, ch->remote_open);
                if (!strcmp(ch->name, "IPCRTR") && ch->remote_open &&
                    !s->qrtr_hello_sent) {
                    s->ipcrtr_lcid = ch->lcid;
                    qrtr_send_hello(s);
                }
                glink_flush_txq(s);
            }
            break;
        }
        case GLINK_CMD_CLOSE: {
            QcomGlinkChan *ch = glink_find_by_rcid(s, p1);

            glink_rx_advance(s, 8);
            if (ch) {
                ch->remote_open = false;
                glink_send_cmd(s, GLINK_CMD_CLOSE_ACK, p1, 0, NULL, 0);
            }
            break;
        }
        case GLINK_CMD_CLOSE_ACK:
            glink_rx_advance(s, 8);
            break;
        case GLINK_CMD_INTENT: {
            size_t total = 8 + (size_t)p2 * 8;
            QcomGlinkChan *ch = glink_find_by_rcid(s, p1);

            if (avail < total) {
                return;
            }
            for (uint32_t i = 0; i < p2; i++) {
                uint8_t pair[8];
                uint32_t isz, iid;

                glink_rx_peek(s, pair, 8 + i * 8, 8);
                isz = ldl_le_p(pair + 0);
                iid = ldl_le_p(pair + 4);
                if (ch && ch->num_intents < QCOM_MODEM_MAX_INTENTS) {
                    ch->intents[ch->num_intents].size = isz;
                    ch->intents[ch->num_intents].id = iid;
                    ch->num_intents++;
                }
                if (ch && ch->num_known < QCOM_MODEM_MAX_INTENTS) {
                    ch->known_intents[ch->num_known].size = isz;
                    ch->known_intents[ch->num_known].id = iid;
                    ch->num_known++;
                }
            }
            glink_rx_advance(s, total);
            glink_flush_txq(s);
            break;
        }
        case GLINK_CMD_RX_INTENT_REQ: {
            QcomGlinkChan *ch = glink_find_by_rcid(s, p1);
            static uint32_t extra_liid = 100;

            glink_rx_advance(s, 8);
            if (ch) {
                uint8_t pair[8];

                glink_send_cmd(s, GLINK_CMD_RX_INTENT_REQ_ACK, ch->rcid, 1,
                               NULL, 0);
                stl_le_p(pair + 0, MAX(p2, 16384u));
                stl_le_p(pair + 4, ++extra_liid);
                glink_send_cmd(s, GLINK_CMD_INTENT, ch->lcid, 1, pair, 8);
            }
            break;
        }
        case GLINK_CMD_RX_DONE_W_REUSE: {
            QcomGlinkChan *ch = glink_find_by_lcid(s, p1);

            glink_rx_advance(s, 8);
            if (ch && ch->num_intents < QCOM_MODEM_MAX_INTENTS) {
                uint32_t isz = 16384;

                for (unsigned i = 0; i < ch->num_known; i++) {
                    if (ch->known_intents[i].id == p2) {
                        isz = ch->known_intents[i].size;
                        break;
                    }
                }
                ch->intents[ch->num_intents].size = isz;
                ch->intents[ch->num_intents].id = p2;
                ch->num_intents++;
                glink_flush_txq(s);
            }
            break;
        }
        case GLINK_CMD_RX_INTENT_REQ_ACK:
        case GLINK_CMD_RX_DONE:
        case GLINK_CMD_READ_NOTIF:
        case GLINK_CMD_SIGNALS:
            glink_rx_advance(s, 8);
            break;
        case GLINK_CMD_TX_DATA:
        case GLINK_CMD_TX_DATA_CONT: {
            uint8_t meta[8];
            uint32_t chunk_sz, left_sz;
            size_t total;
            QcomGlinkChan *ch;

            if (avail < 16) {
                return;
            }
            glink_rx_peek(s, meta, 8, 8);
            chunk_sz = ldl_le_p(meta + 0);
            left_sz = ldl_le_p(meta + 4);
            total = 16 + QEMU_ALIGN_UP(chunk_sz, 8);
            if (avail < total) {
                return;
            }
            ch = glink_find_by_rcid(s, p1);
            if (ch) {
                if (cmd == GLINK_CMD_TX_DATA) {
                    ch->rx_len = 0;
                    ch->rx_liid = p2;
                }
                if (ch->rx_len + chunk_sz > ch->rx_cap) {
                    ch->rx_cap = MAX(ch->rx_len + chunk_sz, 16384);
                    ch->rx_buf = g_realloc(ch->rx_buf, ch->rx_cap);
                }
                glink_rx_peek(s, ch->rx_buf + ch->rx_len, 16, chunk_sz);
                ch->rx_len += chunk_sz;
                glink_rx_advance(s, total);
                if (left_sz == 0) {
                    glink_send_cmd(s, GLINK_CMD_RX_DONE_W_REUSE, ch->rcid,
                                   ch->rx_liid, NULL, 0);
                    glink_handle_channel_rx(s, ch, ch->rx_buf, ch->rx_len);
                    ch->rx_len = 0;
                }
            } else {
                glink_rx_advance(s, total);
            }
            break;
        }
        default:
            /* Unknown command: skip 8 bytes to avoid stalling */
            glink_rx_advance(s, 8);
            break;
        }
    }
}

/* ---- Boot, IPCC & Device Boilerplate ---- */

static void modem_boot_cb(void *opaque)
{
    QcomModemState *s = opaque;

    if (!s->started) {
        s->started = true;
        MLOG("modem boot phase 1: opening SMP2P");
        if (s->ipcc) {
            qcom_ipcc_enable(s->ipcc, QCOM_IPCC_MPSS, QCOM_IPCC_APPS,
                             BIT(IPCC_SIG_GLINK) | BIT(IPCC_SIG_SMP2P));
        }
        s->smp2p_slave_bits = 0;
        smp2p_handle_apps(s);
        smp2p_write_in(s);
        /* Step 2: assert err-ready + proxy-unvote after SMP2P opens */
        timer_mod(s->boot_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 40);
        return;
    }
    MLOG("modem boot phase 2: asserting err-ready + proxy-unvote");
    s->smp2p_slave_bits = SMP2P_BIT_ERR_READY | SMP2P_BIT_PROXY_UNVOTE;
    smp2p_write_in(s);
    glink_pump_rx(s);
}

static void modem_start_irq(void *opaque, int n, int level)
{
    QcomModemState *s = opaque;

    if (level && !s->started) {
        MLOG("modem-start pulse received");
        /* Delay slightly so TrustZone finishes PAS_AUTH_AND_RESET cleanly */
        timer_mod(s->boot_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 80);
    }
}

static void modem_ipcc_irq(void *opaque, int n, int level)
{
    QcomModemState *s = opaque;
    uint32_t bits;

    if (!level || !s->ipcc) {
        return;
    }
    bits = qcom_ipcc_take(s->ipcc, QCOM_IPCC_MPSS, QCOM_IPCC_APPS);
    if (bits & BIT(IPCC_SIG_SMP2P)) {
        smp2p_handle_apps(s);
    }
    if ((bits & BIT(IPCC_SIG_GLINK)) && s->started) {
        glink_pump_rx(s);
    }
}

void qcom_modem_register_service(QcomModemState *s, uint32_t service,
                                 uint32_t instance, uint32_t port,
                                 QcomQmiHandler handler, void *opaque)
{
    if (s->num_svcs >= QCOM_MODEM_MAX_SVCS) {
        return;
    }
    s->svcs[s->num_svcs++] = (QcomQrtrService) {
        .service = service,
        .instance = instance,
        .port = port,
        .handler = handler,
        .opaque = opaque,
    };
    if (s->qrtr_hello_sent) {
        qrtr_send_new_server(s, QRTR_NODE_APPS, QRTR_PORT_CTRL,
                             &s->svcs[s->num_svcs - 1]);
    }
}

static void modem_reset_hold(Object *obj, ResetType type)
{
    QcomModemState *s = QCOM_MODEM(obj);

    timer_del(s->boot_timer);
    for (int i = 0; i < QCOM_MODEM_MAX_CHANS; i++) {
        g_free(s->chans[i].rx_buf);
    }
    memset(s->chans, 0, sizeof(s->chans));
    while (s->txq_head != s->txq_tail) {
        g_free(s->txq[s->txq_head].data);
        s->txq[s->txq_head].data = NULL;
        s->txq_head = (s->txq_head + 1) % QCOM_MODEM_MAX_TXQ;
    }
    s->smem_ready = false;
    s->started = false;
    s->smp2p_in_addr = 0;
    s->smp2p_out_addr = 0;
    s->smp2p_flags = 0;
    s->smp2p_slave_bits = 0;
    s->glink_ready = false;
    s->glink_version_sent = false;
    s->desc_addr = 0;
    s->apps_tx_addr = 0;
    s->apps_rx_addr = 0;
    s->next_lcid = 0;
    s->qrtr_hello_sent = false;
    s->ipcrtr_lcid = 0;
    s->op_mode = 0;
    s->ind_txn = 0;
    s->num_dms_subs = 0;
    s->num_nas_subs = 0;
    if (s->ipcc) {
        qcom_ipcc_enable(s->ipcc, QCOM_IPCC_MPSS, QCOM_IPCC_APPS,
                         BIT(IPCC_SIG_GLINK) | BIT(IPCC_SIG_SMP2P));
    }
}

static void modem_realize(DeviceState *dev, Error **errp)
{
    QcomModemState *s = QCOM_MODEM(dev);

    if (!s->ipcc) {
        error_setg(errp, "%s: ipcc link is required", TYPE_QCOM_MODEM);
        return;
    }
    s->boot_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, modem_boot_cb, s);
    qcom_modem_register_service(s, QMI_SVC_WDS, 1, 10, qmi_generic_ok,
                                (void *)(uintptr_t)10);
    qcom_modem_register_service(s, QMI_SVC_DMS, 1, 11, qmi_dms_handle, NULL);
    qcom_modem_register_service(s, QMI_SVC_NAS, 1, 12, qmi_nas_handle, NULL);
    qcom_modem_register_service(s, QMI_SVC_WMS, 1, 13, qmi_generic_ok,
                                (void *)(uintptr_t)13);
    qcom_modem_register_service(s, QMI_SVC_VOICE, 1, 14, qmi_generic_ok,
                                (void *)(uintptr_t)14);
    qcom_modem_register_service(s, QMI_SVC_UIM, 1, 15, qmi_uim_handle, NULL);
    qcom_modem_register_service(s, QMI_SVC_WDA, 1, 16, qmi_generic_ok,
                                (void *)(uintptr_t)16);
    qcom_modem_register_service(s, QMI_SVC_PDC, 1, 17, qmi_generic_ok,
                                (void *)(uintptr_t)17);
    qcom_modem_register_service(s, QMI_SVC_SSCTL, 0x12, 18, qmi_generic_ok,
                                (void *)(uintptr_t)18);
    qcom_modem_register_service(s, QMI_SVC_DPM, 1, 19, qmi_generic_ok,
                                (void *)(uintptr_t)19);
    qcom_modem_register_service(s, QMI_SVC_QOS, 1, 20, qmi_generic_ok,
                                (void *)(uintptr_t)20);
    qcom_modem_register_service(s, QMI_SVC_AUTH, 1, 21, qmi_generic_ok,
                                (void *)(uintptr_t)21);
    qcom_modem_register_service(s, QMI_SVC_CAT, 2, 22, qmi_generic_ok,
                                (void *)(uintptr_t)22);
    qcom_modem_register_service(s, QMI_SVC_PBM, 1, 23, qmi_generic_ok,
                                (void *)(uintptr_t)23);
    qcom_modem_register_service(s, QMI_SVC_LOC, 2, 24, qmi_generic_ok,
                                (void *)(uintptr_t)24);
    qcom_modem_register_service(s, QMI_SVC_SAR, 1, 25, qmi_generic_ok,
                                (void *)(uintptr_t)25);
    qcom_modem_register_service(s, QMI_SVC_IMSS, 1, 26, qmi_generic_ok,
                                (void *)(uintptr_t)26);
    qcom_modem_register_service(s, QMI_SVC_IMSA, 1, 27, qmi_generic_ok,
                                (void *)(uintptr_t)27);
    qcom_modem_register_service(s, QMI_SVC_RFRPE, 1, 28, qmi_generic_ok,
                                (void *)(uintptr_t)28);
    qcom_modem_register_service(s, QMI_SVC_DSD, 1, 29, qmi_generic_ok,
                                (void *)(uintptr_t)29);
    qcom_modem_register_service(s, QMI_SVC_DFS, 1, 30, qmi_generic_ok,
                                (void *)(uintptr_t)30);
    qcom_modem_register_service(s, QMI_SVC_UIM_HTTP, 1, 31, qmi_generic_ok,
                                (void *)(uintptr_t)31);
    qcom_modem_register_service(s, QMI_SVC_LTE, 1, 32, qmi_generic_ok,
                                (void *)(uintptr_t)32);
}

static void modem_init(Object *obj)
{
    qdev_init_gpio_in_named(DEVICE(obj), modem_start_irq, "start", 1);
    qdev_init_gpio_in_named(DEVICE(obj), modem_ipcc_irq, "ipcc", 1);
}

static const Property modem_properties[] = {
    DEFINE_PROP_LINK("ipcc", QcomModemState, ipcc, TYPE_QCOM_IPCC,
                     QcomIpccState *),
    DEFINE_PROP_UINT64("smem-base", QcomModemState, smem_base, 0x80900000),
    DEFINE_PROP_UINT64("smem-size", QcomModemState, smem_size, 0x200000),
};

static const VMStateDescription modem_vmstate = {
    .name = TYPE_QCOM_MODEM,
    .unmigratable = 1,
};

static void modem_reset_exit(Object *obj, ResetType type)
{
    QcomModemState *s = QCOM_MODEM(obj);

    if (s->ipcc) {
        qcom_ipcc_enable(s->ipcc, QCOM_IPCC_MPSS, QCOM_IPCC_APPS,
                         BIT(IPCC_SIG_GLINK) | BIT(IPCC_SIG_SMP2P));
    }
}

static void modem_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->desc = "Virtual Qualcomm SM7225 modem (SMP2P, GLINK-SMEM, QRTR, QMI)";
    dc->realize = modem_realize;
    dc->vmsd = &modem_vmstate;
    device_class_set_props(dc, modem_properties);
    rc->phases.hold = modem_reset_hold;
    rc->phases.exit = modem_reset_exit;
}

static const TypeInfo modem_types[] = {
    {
        .name = TYPE_QCOM_MODEM,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(QcomModemState),
        .instance_init = modem_init,
        .class_init = modem_class_init,
    },
};

DEFINE_TYPES(modem_types)

/*
 * Qualcomm IPA v4.5 and GSI v2.5 minimal emulation (SM7225)
 *
 * Allows unmodified Fairphone 4 Android kernels to complete IPA3 post-init
 * and process IPA immediate commands (such as header table commits from
 * wlan_ipa / ipa_wdi_reg_intf) via GSI channel/event-ring handshakes.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/misc/qcom_ipa.h"
#include "migration/vmstate.h"
#include "qemu/bitops.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "system/dma.h"

/* IPA registers (offset from ipa-base 0x01e00000; IPA block starts at +0x40000) */
#define IPA_REG_BASE                0x40000
#define IPA_COMP_HW_VERSION         (IPA_REG_BASE + 0x0034)
#define IPA_FLAVOR_0                (IPA_REG_BASE + 0x0038)
#define IPA_SHARED_MEM_SIZE         (IPA_REG_BASE + 0x0054)

/* Sequencer memory bounds read by TrustZone during lagoon_ipa_fws load */
#define IPA_SEQ_0_START             (IPA_REG_BASE + 0x2570)
#define IPA_SEQ_0_END               (IPA_REG_BASE + 0x2574)
#define IPA_SEQ_1_START             (IPA_REG_BASE + 0x2578)
#define IPA_SEQ_1_END               (IPA_REG_BASE + 0x257c)

/* GSI v2.5 registers (offset from gsi-base 0x01e04000, EE = 0 for APPS) */
#define GSI_BASE                    0x04000
#define GSI_CH_CNTXT_BASE           0x0f000
#define GSI_CH_CNTXT_END            0x10000
#define GSI_EV_CNTXT_BASE           0x10000
#define GSI_EV_CNTXT_END            0x11000
#define GSI_CH_DB_BASE              0x11000
#define GSI_CH_DB_END               0x11100
#define GSI_EV_DB_BASE              0x11100
#define GSI_EV_DB_END               0x11200

#define GSI_EE_CH_CMD               0x12008
#define GSI_EE_EV_CMD               0x12010
#define GSI_EE_GENERIC_CMD          0x12018
#define GSI_EE_HW_PARAM_0           0x12040
#define GSI_EE_CNTXT_TYPE_IRQ       0x12080
#define GSI_EE_CNTXT_TYPE_IRQ_MSK   0x12088
#define GSI_EE_CNTXT_SRC_CH_IRQ     0x12090
#define GSI_EE_CNTXT_SRC_EV_IRQ     0x12094
#define GSI_EE_CNTXT_SRC_CH_MSK     0x12098
#define GSI_EE_CNTXT_SRC_EV_MSK     0x1209c
#define GSI_EE_CNTXT_SRC_CH_CLR     0x120a0
#define GSI_EE_CNTXT_SRC_EV_CLR     0x120a4
#define GSI_EE_CNTXT_SRC_IEOB_IRQ   0x120b0
#define GSI_EE_CNTXT_SRC_IEOB_MSK   0x120b8
#define GSI_EE_CNTXT_SRC_IEOB_CLR   0x120c0
#define GSI_EE_CNTXT_GLOB_STTS      0x12100
#define GSI_EE_CNTXT_GLOB_EN        0x12108
#define GSI_EE_CNTXT_GLOB_CLR       0x12110
#define GSI_EE_GSI_STATUS           0x12180
#define GSI_EE_HW_PARAM_2           0x1f040

/* GSI channel / event ring states (CNTXT_0 bits [23:20]) */
#define GSI_STATE_NOT_ALLOCATED     0
#define GSI_STATE_ALLOCATED         1
#define GSI_STATE_STARTED           2
#define GSI_STATE_STOPPED           3

/* GSI command opcodes (bits [31:24]) */
#define GSI_CMD_ALLOCATE            0
#define GSI_CMD_START               1
#define GSI_CMD_STOP                2
#define GSI_CMD_RESET               9
#define GSI_CMD_DE_ALLOC            10

/* GSI TRE flags */
#define GSI_TRE_FLAG_CHAIN          BIT(0)
#define GSI_TRE_FLAG_IEOT           BIT(9)
#define GSI_TRE_FLAG_IEOB           BIT(10)

/* GSI completion event constants */
#define GSI_EVT_EOT                 2
#define GSI_EVT_EOB                 4
#define GSI_EVT_XFER_COMPLETION     0x20

static bool ipa_debug(void)
{
    static int enabled = -1;
    if (enabled < 0) {
        enabled = getenv("FP4_IPA_LOG") != NULL;
    }
    return enabled;
}

#define IPA_LOG(fmt, ...) do { \
    if (ipa_debug()) { \
        fprintf(stderr, "qcom-ipa: " fmt "\n", ##__VA_ARGS__); \
    } \
} while (0)

static uint32_t gsi_type_irq(QcomIpaState *s)
{
    uint32_t t = 0;

    if (s->src_ch_irq & s->src_ch_msk) {
        t |= BIT(0);
    }
    if (s->src_ev_irq & s->src_ev_msk) {
        t |= BIT(1);
    }
    if (s->glob_irq & s->glob_en) {
        t |= BIT(2);
    }
    if (s->src_ieob_irq & s->src_ieob_msk) {
        t |= BIT(3);
    }
    return t;
}

static void gsi_update_irq(QcomIpaState *s)
{
    uint32_t active = gsi_type_irq(s) & s->type_irq_msk;
    qemu_set_irq(s->gsi_irq, active != 0);
}

static uint64_t ring_base(const QcomGsiRing *r)
{
    return ((uint64_t)r->cntxt[3] << 32) | r->cntxt[2];
}

static uint32_t ring_len(const QcomGsiRing *r)
{
    return r->cntxt[1] & 0xffff;
}

static uint32_t ring_elem_size(const QcomGsiRing *r)
{
    uint32_t sz = (r->cntxt[0] >> 24) & 0xff;
    return sz ? sz : 16;
}

static uint64_t ring_rp(const QcomGsiRing *r)
{
    return ((uint64_t)r->cntxt[5] << 32) | r->cntxt[4];
}

static void ring_set_rp(QcomGsiRing *r, uint64_t rp)
{
    r->cntxt[4] = (uint32_t)rp;
    r->cntxt[5] = (uint32_t)(rp >> 32);
}

static void ring_set_wp(QcomGsiRing *r, uint64_t wp)
{
    r->cntxt[6] = (uint32_t)wp;
    r->cntxt[7] = (uint32_t)(wp >> 32);
}

static void gsi_post_evt(QcomIpaState *s, uint32_t ev_id, uint32_t ch_id,
                         uint64_t xfer_ptr, uint16_t len)
{
    QcomGsiRing *ev;
    uint64_t base, rp;
    uint32_t rlen, esz;
    uint8_t evt[16];

    if (ev_id >= QCOM_IPA_MAX_EV) {
        return;
    }
    ev = &s->ev[ev_id];
    base = ring_base(ev);
    rlen = ring_len(ev);
    esz = ring_elem_size(ev);
    if (!base || rlen < 16 || esz < 16) {
        return;
    }
    rp = ring_rp(ev);
    if (rp < base || rp >= base + rlen) {
        rp = base;
    }

    memset(evt, 0, sizeof(evt));
    stq_le_p(evt + 0, xfer_ptr);
    stw_le_p(evt + 8, len);
    evt[11] = GSI_EVT_EOT;
    evt[14] = GSI_EVT_XFER_COMPLETION;
    evt[15] = (uint8_t)ch_id;

    address_space_write(&s->dma_as, rp, MEMTXATTRS_UNSPECIFIED, evt, sizeof(evt));

    rp += esz;
    if (rp >= base + rlen) {
        rp = base;
    }
    ring_set_rp(ev, rp);
    s->src_ieob_irq |= BIT(ev_id);
}

static void gsi_process_ch_doorbell(QcomIpaState *s, uint32_t ch_id,
                                    uint64_t new_wp)
{
    QcomGsiRing *ch;
    uint64_t base, rp;
    uint32_t rlen, esz, erindex;
    int budget = 512;

    if (ch_id >= QCOM_IPA_MAX_CH) {
        return;
    }
    ch = &s->ch[ch_id];
    ring_set_wp(ch, new_wp);

    /*
     * CH_CNTXT_0 bit 3 is CHDIR: 1 = TO_GSI (APPS->IPA TX/CMD),
     * 0 = FROM_GSI (IPA->APPS RX buffer replenish). Do not auto-complete
     * empty RX buffers posted by the host.
     */
    if (!(ch->cntxt[0] & BIT(3))) {
        return;
    }

    base = ring_base(ch);
    rlen = ring_len(ch);
    esz = ring_elem_size(ch);
    if (!base || rlen < 16 || esz < 16) {
        return;
    }
    if (new_wp < base || new_wp >= base + rlen) {
        return;
    }

    rp = ring_rp(ch);
    if (rp < base || rp >= base + rlen) {
        rp = base;
    }

    erindex = extract32(ch->cntxt[0], 14, 5);
    IPA_LOG("GSI CH%u doorbell rp=0x%" PRIx64 " -> wp=0x%" PRIx64 " (ev=%u)",
            ch_id, rp, new_wp, erindex);

    while (rp != new_wp && budget-- > 0) {
        uint8_t tre[16];
        uint16_t buf_len;
        uint32_t flags;
        uint64_t tre_addr = rp;

        if (address_space_read(&s->dma_as, tre_addr, MEMTXATTRS_UNSPECIFIED,
                               tre, sizeof(tre)) != MEMTX_OK) {
            break;
        }
        buf_len = lduw_le_p(tre + 8);
        flags = ldl_le_p(tre + 12);
        IPA_LOG("  TRE @0x%" PRIx64 ": ptr=0x%" PRIx64 " len=%u flags=0x%08x",
                tre_addr, ldq_le_p(tre), buf_len, flags);

        rp += esz;
        if (rp >= base + rlen) {
            rp = base;
        }
        ring_set_rp(ch, rp);

        if (!(flags & GSI_TRE_FLAG_CHAIN) ||
            (flags & (GSI_TRE_FLAG_IEOT | GSI_TRE_FLAG_IEOB))) {
            gsi_post_evt(s, erindex, ch_id, tre_addr, buf_len);
        }
    }
    gsi_update_irq(s);
}

static void gsi_handle_ch_cmd(QcomIpaState *s, uint32_t val)
{
    uint32_t ch_id = val & 0xff;
    uint32_t op = (val >> 24) & 0xff;
    uint32_t state;

    if (ch_id >= QCOM_IPA_MAX_CH) {
        return;
    }
    state = extract32(s->ch[ch_id].cntxt[0], 20, 4);
    switch (op) {
    case GSI_CMD_ALLOCATE:
    case GSI_CMD_RESET:
        state = GSI_STATE_ALLOCATED;
        ring_set_rp(&s->ch[ch_id], ring_base(&s->ch[ch_id]));
        ring_set_wp(&s->ch[ch_id], ring_base(&s->ch[ch_id]));
        break;
    case GSI_CMD_START:
        state = GSI_STATE_STARTED;
        if (ring_rp(&s->ch[ch_id]) == 0 && ring_base(&s->ch[ch_id]) != 0) {
            ring_set_rp(&s->ch[ch_id], ring_base(&s->ch[ch_id]));
        }
        break;
    case GSI_CMD_STOP:
        state = GSI_STATE_STOPPED;
        break;
    case GSI_CMD_DE_ALLOC:
        state = GSI_STATE_NOT_ALLOCATED;
        break;
    default:
        break;
    }
    s->ch[ch_id].cntxt[0] = deposit32(s->ch[ch_id].cntxt[0], 20, 4, state);
    s->src_ch_irq |= BIT(ch_id);
    IPA_LOG("GSI CH_CMD ch=%u op=%u -> state=%u", ch_id, op, state);
    gsi_update_irq(s);
}

static void gsi_handle_ev_cmd(QcomIpaState *s, uint32_t val)
{
    uint32_t ev_id = val & 0xff;
    uint32_t op = (val >> 24) & 0xff;
    uint32_t state;

    if (ev_id >= QCOM_IPA_MAX_EV) {
        return;
    }
    state = extract32(s->ev[ev_id].cntxt[0], 20, 4);
    switch (op) {
    case GSI_CMD_ALLOCATE:
    case GSI_CMD_RESET:
        state = GSI_STATE_ALLOCATED;
        ring_set_rp(&s->ev[ev_id], ring_base(&s->ev[ev_id]));
        ring_set_wp(&s->ev[ev_id], ring_base(&s->ev[ev_id]));
        break;
    case GSI_CMD_DE_ALLOC:
        state = GSI_STATE_NOT_ALLOCATED;
        break;
    default:
        break;
    }
    s->ev[ev_id].cntxt[0] = deposit32(s->ev[ev_id].cntxt[0], 20, 4, state);
    s->src_ev_irq |= BIT(ev_id);
    IPA_LOG("GSI EV_CMD ev=%u op=%u -> state=%u", ev_id, op, state);
    gsi_update_irq(s);
}

static uint32_t ipa_reg_read32(QcomIpaState *s, uint32_t off)
{
    switch (off) {
    case IPA_COMP_HW_VERSION:
        return 0x04050000; /* IPA v4.5 */
    case IPA_FLAVOR_0:
        return QCOM_IPA_MAX_CH; /* 24 pipes (< 32) */
    case IPA_SHARED_MEM_SIZE:
        return 0x00001000; /* 0x1000 * 8 = 32 KiB SRAM, 0 restricted bytes */
    case IPA_SEQ_0_START:
        return 0x81000;
    case IPA_SEQ_0_END:
        return 0x8107c;
    case IPA_SEQ_1_START:
        return 0x81080;
    case IPA_SEQ_1_END:
        return 0x812ac;
    default:
        break;
    }

    if (off >= GSI_BASE && off < GSI_BASE + 0x23000) {
        uint32_t goff = off - GSI_BASE;

        if (goff >= GSI_CH_CNTXT_BASE && goff < GSI_CH_CNTXT_END) {
            uint32_t ch = (goff - GSI_CH_CNTXT_BASE) / 0x80;
            uint32_t r = ((goff - GSI_CH_CNTXT_BASE) % 0x80) / 4;
            if (ch < QCOM_IPA_MAX_CH && r < ARRAY_SIZE(s->ch[0].cntxt)) {
                return s->ch[ch].cntxt[r];
            }
            return 0;
        }
        if (goff >= GSI_EV_CNTXT_BASE && goff < GSI_EV_CNTXT_END) {
            uint32_t ev = (goff - GSI_EV_CNTXT_BASE) / 0x80;
            uint32_t r = ((goff - GSI_EV_CNTXT_BASE) % 0x80) / 4;
            if (ev < QCOM_IPA_MAX_EV && r < ARRAY_SIZE(s->ev[0].cntxt)) {
                return s->ev[ev].cntxt[r];
            }
            return 0;
        }
        switch (goff) {
        case GSI_EE_HW_PARAM_0:
            return (QCOM_IPA_MAX_EV << 8) | (QCOM_IPA_MAX_CH << 3);
        case GSI_EE_HW_PARAM_2:
            return (QCOM_IPA_MAX_CH << 8) | QCOM_IPA_MAX_EV;
        case GSI_EE_GSI_STATUS:
            return 1; /* ENABLED */
        case GSI_EE_CNTXT_TYPE_IRQ:
            return gsi_type_irq(s);
        case GSI_EE_CNTXT_TYPE_IRQ_MSK:
            return s->type_irq_msk;
        case GSI_EE_CNTXT_SRC_CH_IRQ:
            return s->src_ch_irq;
        case GSI_EE_CNTXT_SRC_EV_IRQ:
            return s->src_ev_irq;
        case GSI_EE_CNTXT_SRC_CH_MSK:
            return s->src_ch_msk;
        case GSI_EE_CNTXT_SRC_EV_MSK:
            return s->src_ev_msk;
        case GSI_EE_CNTXT_SRC_IEOB_IRQ:
            return s->src_ieob_irq;
        case GSI_EE_CNTXT_SRC_IEOB_MSK:
            return s->src_ieob_msk;
        case GSI_EE_CNTXT_GLOB_STTS:
            return s->glob_irq;
        case GSI_EE_CNTXT_GLOB_EN:
            return s->glob_en;
        default:
            break;
        }
    }

    return GPOINTER_TO_UINT(g_hash_table_lookup(s->regs,
                                                GUINT_TO_POINTER(off)));
}

static void ipa_reg_write32(QcomIpaState *s, uint32_t off, uint32_t val)
{
    if (off >= GSI_BASE && off < GSI_BASE + 0x23000) {
        uint32_t goff = off - GSI_BASE;

        if (goff >= GSI_CH_CNTXT_BASE && goff < GSI_CH_CNTXT_END) {
            uint32_t ch = (goff - GSI_CH_CNTXT_BASE) / 0x80;
            uint32_t r = ((goff - GSI_CH_CNTXT_BASE) % 0x80) / 4;
            if (ch < QCOM_IPA_MAX_CH && r < ARRAY_SIZE(s->ch[0].cntxt)) {
                if (r == 0) {
                    /* Preserve HW CHSTATE bits [23:20] */
                    uint32_t st = extract32(s->ch[ch].cntxt[0], 20, 4);
                    s->ch[ch].cntxt[0] = deposit32(val, 20, 4, st);
                } else {
                    s->ch[ch].cntxt[r] = val;
                    if (r == 2 || r == 3) {
                        ring_set_rp(&s->ch[ch], ring_base(&s->ch[ch]));
                    }
                }
            }
            return;
        }
        if (goff >= GSI_EV_CNTXT_BASE && goff < GSI_EV_CNTXT_END) {
            uint32_t ev = (goff - GSI_EV_CNTXT_BASE) / 0x80;
            uint32_t r = ((goff - GSI_EV_CNTXT_BASE) % 0x80) / 4;
            if (ev < QCOM_IPA_MAX_EV && r < ARRAY_SIZE(s->ev[0].cntxt)) {
                if (r == 0) {
                    uint32_t st = extract32(s->ev[ev].cntxt[0], 20, 4);
                    s->ev[ev].cntxt[0] = deposit32(val, 20, 4, st);
                } else {
                    s->ev[ev].cntxt[r] = val;
                    if (r == 2 || r == 3) {
                        ring_set_rp(&s->ev[ev], ring_base(&s->ev[ev]));
                    }
                }
            }
            return;
        }
        if (goff >= GSI_CH_DB_BASE && goff < GSI_CH_DB_END) {
            uint32_t ch = (goff - GSI_CH_DB_BASE) / 8;
            if (ch < QCOM_IPA_MAX_CH) {
                if ((goff - GSI_CH_DB_BASE) & 4) {
                    s->ch[ch].wp_hi = val;
                } else {
                    uint64_t wp = ((uint64_t)s->ch[ch].wp_hi << 32) | val;
                    gsi_process_ch_doorbell(s, ch, wp);
                }
            }
            return;
        }
        if (goff >= GSI_EV_DB_BASE && goff < GSI_EV_DB_END) {
            uint32_t ev = (goff - GSI_EV_DB_BASE) / 8;
            if (ev < QCOM_IPA_MAX_EV) {
                if ((goff - GSI_EV_DB_BASE) & 4) {
                    s->ev[ev].wp_hi = val;
                } else {
                    uint64_t wp = ((uint64_t)s->ev[ev].wp_hi << 32) | val;
                    ring_set_wp(&s->ev[ev], wp);
                }
            }
            return;
        }
        switch (goff) {
        case GSI_EE_CH_CMD:
            gsi_handle_ch_cmd(s, val);
            return;
        case GSI_EE_EV_CMD:
            gsi_handle_ev_cmd(s, val);
            return;
        case GSI_EE_CNTXT_TYPE_IRQ_MSK:
            s->type_irq_msk = val;
            gsi_update_irq(s);
            return;
        case GSI_EE_CNTXT_SRC_CH_MSK:
            s->src_ch_msk = val;
            gsi_update_irq(s);
            return;
        case GSI_EE_CNTXT_SRC_EV_MSK:
            s->src_ev_msk = val;
            gsi_update_irq(s);
            return;
        case GSI_EE_CNTXT_SRC_CH_CLR:
            s->src_ch_irq &= ~val;
            gsi_update_irq(s);
            return;
        case GSI_EE_CNTXT_SRC_EV_CLR:
            s->src_ev_irq &= ~val;
            gsi_update_irq(s);
            return;
        case GSI_EE_CNTXT_SRC_IEOB_MSK:
            s->src_ieob_msk = val;
            gsi_update_irq(s);
            return;
        case GSI_EE_CNTXT_SRC_IEOB_CLR:
            s->src_ieob_irq &= ~val;
            gsi_update_irq(s);
            return;
        case GSI_EE_CNTXT_GLOB_EN:
            s->glob_en = val;
            gsi_update_irq(s);
            return;
        case GSI_EE_CNTXT_GLOB_CLR:
            s->glob_irq &= ~val;
            gsi_update_irq(s);
            return;
        default:
            break;
        }
    }

    g_hash_table_insert(s->regs, GUINT_TO_POINTER(off), GUINT_TO_POINTER(val));
}

static uint64_t qcom_gsi_read(void *opaque, hwaddr addr, unsigned size)
{
    QcomIpaState *s = opaque;
    uint32_t word = (uint32_t)(addr & ~3u);
    uint32_t val = ipa_reg_read32(s, GSI_BASE + word);

    return extract32(val, (addr & 3) * 8, size * 8);
}

static void qcom_gsi_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    QcomIpaState *s = opaque;
    uint32_t word = (uint32_t)(addr & ~3u);
    uint32_t cur = (size == 4 && !(addr & 3)) ? 0
                   : ipa_reg_read32(s, GSI_BASE + word);
    uint32_t merged = deposit32(cur, (addr & 3) * 8, size * 8, (uint32_t)val);

    ipa_reg_write32(s, GSI_BASE + word, merged);
}

static uint64_t qcom_ipa_read(void *opaque, hwaddr addr, unsigned size)
{
    QcomIpaState *s = opaque;
    uint32_t word = (uint32_t)(addr & ~3u);
    uint32_t val = ipa_reg_read32(s, IPA_REG_BASE + word);

    return extract32(val, (addr & 3) * 8, size * 8);
}

static void qcom_ipa_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    QcomIpaState *s = opaque;
    uint32_t word = (uint32_t)(addr & ~3u);
    uint32_t cur = (size == 4 && !(addr & 3)) ? 0
                   : ipa_reg_read32(s, IPA_REG_BASE + word);
    uint32_t merged = deposit32(cur, (addr & 3) * 8, size * 8, (uint32_t)val);

    ipa_reg_write32(s, IPA_REG_BASE + word, merged);
}

static const MemoryRegionOps qcom_gsi_ops = {
    .read = qcom_gsi_read,
    .write = qcom_gsi_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 8,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

static const MemoryRegionOps qcom_ipa_ops = {
    .read = qcom_ipa_read,
    .write = qcom_ipa_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 8,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

static void qcom_ipa_reset_hold(Object *obj, ResetType type)
{
    QcomIpaState *s = QCOM_IPA(obj);

    g_hash_table_remove_all(s->regs);
    memset(s->ch, 0, sizeof(s->ch));
    memset(s->ev, 0, sizeof(s->ev));
    s->type_irq_msk = 0;
    s->src_ch_irq = 0;
    s->src_ch_msk = 0;
    s->src_ev_irq = 0;
    s->src_ev_msk = 0;
    s->src_ieob_irq = 0;
    s->src_ieob_msk = 0;
    s->glob_irq = 0;
    s->glob_en = 0;
    qemu_set_irq(s->ipa_irq, 0);
    qemu_set_irq(s->gsi_irq, 0);
}

static void qcom_ipa_realize(DeviceState *dev, Error **errp)
{
    QcomIpaState *s = QCOM_IPA(dev);

    address_space_init(&s->dma_as,
                       s->dma_mr ? s->dma_mr : get_system_memory(),
                       "qcom-ipa-dma");
}

static void qcom_ipa_init(Object *obj)
{
    QcomIpaState *s = QCOM_IPA(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    s->regs = g_hash_table_new(NULL, NULL);
    memory_region_init_io(&s->gsi_mmio, obj, &qcom_gsi_ops, s,
                          TYPE_QCOM_IPA ".gsi", QCOM_IPA_GSI_SIZE);
    memory_region_init_io(&s->ipa_mmio, obj, &qcom_ipa_ops, s,
                          TYPE_QCOM_IPA ".reg", QCOM_IPA_REG_SIZE);
    sysbus_init_mmio(sbd, &s->gsi_mmio);
    sysbus_init_mmio(sbd, &s->ipa_mmio);
    sysbus_init_irq(sbd, &s->ipa_irq);
    sysbus_init_irq(sbd, &s->gsi_irq);
}

static void qcom_ipa_finalize(Object *obj)
{
    QcomIpaState *s = QCOM_IPA(obj);

    g_hash_table_destroy(s->regs);
}

static const Property qcom_ipa_properties[] = {
    DEFINE_PROP_LINK("dma", QcomIpaState, dma_mr,
                     TYPE_MEMORY_REGION, MemoryRegion *),
};

static const VMStateDescription qcom_ipa_vmstate = {
    .name = TYPE_QCOM_IPA,
    .unmigratable = 1,
};

static void qcom_ipa_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "Qualcomm IPA v4.5 and GSI v2.5 controller";
    dc->realize = qcom_ipa_realize;
    dc->vmsd = &qcom_ipa_vmstate;
    device_class_set_props(dc, qcom_ipa_properties);
    RESETTABLE_CLASS(klass)->phases.hold = qcom_ipa_reset_hold;
}

static const TypeInfo qcom_ipa_types[] = {
    {
        .name = TYPE_QCOM_IPA,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(QcomIpaState),
        .instance_init = qcom_ipa_init,
        .instance_finalize = qcom_ipa_finalize,
        .class_init = qcom_ipa_class_init,
    },
};

DEFINE_TYPES(qcom_ipa_types)

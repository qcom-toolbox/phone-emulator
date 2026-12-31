/*
 * Virtual Qualcomm WCN3990 (SNOC / icnss) Wi-Fi device for Fairphone 4.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/net/qcom_wcn3990.h"
#include "migration/vmstate.h"
#include "net/checksum.h"
#include "qapi/error.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "system/address-spaces.h"

/* QMI WLFW service constants (drivers/net/wireless/ath/ath10k/qmi_wlfw_v01.h) */
#define QMI_SVC_WLFW                    0x45
#define QMI_WLFW_PORT                   40
#define QMI_TYPE_RESP                   2
#define QMI_TYPE_IND                    4

#define QMI_WLFW_IND_REGISTER_REQ       0x0020
#define QMI_WLFW_FW_READY_IND           0x0021
#define QMI_WLFW_WLAN_MODE_REQ          0x0022
#define QMI_WLFW_WLAN_CFG_REQ           0x0023
#define QMI_WLFW_CAP_REQ                0x0024
#define QMI_WLFW_MSA_READY_IND          0x002b
#define QMI_WLFW_PIN_CONNECT_RESULT_IND 0x002c
#define QMI_WLFW_MSA_INFO_REQ           0x002d
#define QMI_WLFW_MSA_READY_REQ          0x002e
#define QMI_WLFW_INI_REQ                0x002f
#define QMI_WLFW_DYNAMIC_FEATURE_REQ    0x003b

/* WCN3990 Copy Engine MMIO layout */
#define WCN3990_CE0_BASE                0x00240000
#define WCN3990_CE_STRIDE               0x00001000
#define WCN3990_CE_WRAPPER_BASE         0x0024c000
#define WCN3990_SHADOW_SR_BASE          0x00032000  /* + ce*4 = SR_WR_INDEX */
#define WCN3990_SHADOW_DR_BASE          0x00032030  /* + ce*4 = DR_WR_INDEX */

/* Per-CE register offsets (Adrastea / WCN3990 CE) */
#define CE_SR_BASE_ADDR_LO              0x000
#define CE_SR_BASE_ADDR_HI              0x004
#define CE_SR_SIZE                      0x008
#define CE_DR_BASE_ADDR_LO              0x00c
#define CE_DR_BASE_ADDR_HI              0x010
#define CE_DR_SIZE                      0x014
#define CE_CTRL1                        0x018
#define CE_HOST_IE                      0x02c
#define CE_HOST_IS                      0x030
#define CE_MISC_IE                      0x034
#define CE_MISC_IS                      0x038
#define CE_SR_WR_INDEX                  0x03c
#define CE_DR_WR_INDEX                  0x040
#define CE_SR_RD_INDEX                  0x044
#define CE_DR_RD_INDEX                  0x048
#define CE_SR_WATER_MARK                0x04c
#define CE_DR_WATER_MARK                0x050

/* HTC message and service IDs */
#define HTC_MSG_READY_ID                0x0001
#define HTC_MSG_CONNECT_SERVICE_ID      0x0002
#define HTC_MSG_CONNECT_SERVICE_RESP_ID 0x0003
#define HTC_MSG_SETUP_COMPLETE_ID       0x0004
#define HTC_MSG_SETUP_COMPLETE_EX_ID    0x0005
#define HTC_MSG_READY_EX_ID             0x0006

#define HTC_SVC_HTC_CTRL                0x0000
#define HTC_SVC_WMI_CONTROL             0x0100
#define HTC_SVC_HTT_DATA_MSG            0x0300

/* WMI commands & events (qcacld-3.0 WMI TLV) */
#define WMI_INIT_CMDID                  0x000001
#define WMI_START_SCAN_CMDID            0x003001
#define WMI_STOP_SCAN_CMDID             0x003002
#define WMI_VDEV_CREATE_CMDID           0x005001
#define WMI_VDEV_DELETE_CMDID           0x005002
#define WMI_VDEV_START_REQUEST_CMDID    0x005003
#define WMI_VDEV_RESTART_REQUEST_CMDID  0x005004
#define WMI_VDEV_UP_CMDID               0x005005
#define WMI_VDEV_STOP_CMDID             0x005006
#define WMI_VDEV_DOWN_CMDID             0x005007
#define WMI_PEER_CREATE_CMDID           0x006001
#define WMI_PEER_DELETE_CMDID           0x006002
#define WMI_MGMT_TX_SEND_CMDID          0x007008

#define WMI_SERVICE_READY_EVENTID       0x000001
#define WMI_READY_EVENTID               0x000002
#define WMI_SCAN_EVENTID                0x003001
#define WMI_VDEV_START_RESP_EVENTID     0x005001
#define WMI_VDEV_STOPPED_EVENTID        0x005002
#define WMI_MGMT_RX_EVENTID             0x007001
#define WMI_MGMT_TX_COMPLETION_EVENTID  0x007009

/* WMI TLV tags (extracted from qca_cld3_wlan.ko evt_attr_list) */
#define WMITLV_TAG_ARRAY_UINT32         16
#define WMITLV_TAG_ARRAY_BYTE           17
#define WMITLV_TAG_ARRAY_STRUC          18
#define WMITLV_TAG_ARRAY_FIXED_STRUC    19
#define WMITLV_TAG_STRUC_SVC_READY      32
#define WMITLV_TAG_STRUC_HAL_REG_CAP    33
#define WMITLV_TAG_STRUC_READY_EVT      35
#define WMITLV_TAG_STRUC_SCAN_EVT       36
#define WMITLV_TAG_STRUC_VDEV_START_RSP 40
#define WMITLV_TAG_STRUC_VDEV_STOPPED   41
#define WMITLV_TAG_STRUC_MGMT_RX_HDR    44
#define WMITLV_TAG_STRUC_MGMT_TX_COMPL  642
#define WMITLV_TAG_STRUC_MGMT_RX_EXT    978

/* WMI_SCAN_EVENT types & reasons */
#define WMI_SCAN_EVENT_STARTED          0x0001
#define WMI_SCAN_EVENT_COMPLETED        0x0002
#define WMI_SCAN_REASON_COMPLETED       0x0000
#define WMI_SCAN_REASON_NONE            0x00ff

/* HTT H2T / T2H message types (verified from qca_cld3_wlan.ko) */
#define HTT_H2T_MSG_TYPE_VERSION_REQ     0x00
#define HTT_H2T_MSG_TYPE_TX_FRM          0x01
#define HTT_H2T_MSG_TYPE_RX_RING_CFG     0x02
#define HTT_T2H_MSG_TYPE_VERSION_CONF    0x00
#define HTT_T2H_MSG_TYPE_PEER_MAP        0x03
#define HTT_T2H_MSG_TYPE_PEER_UNMAP      0x04
#define HTT_T2H_MSG_TYPE_TX_COMPL_IND    0x07
#define HTT_T2H_MSG_TYPE_RX_IN_ORD_IND   0x12
#define HTT_T2H_MSG_TYPE_FLOW_POOL_MAP   0x18
#define HTT_T2H_MSG_TYPE_FLOW_POOL_UNMAP 0x19

/* Virtual AP identity */
#define VIRTUAL_AP_SSID                 "Fairphone Wi-Fi"
#define VIRTUAL_AP_FREQ                 2437
#define VIRTUAL_AP_CHAN                 6
static const uint8_t VIRTUAL_AP_BSSID[6] = { 0x02, 0x00, 0x46, 0x50, 0x04, 0xff };
static const uint8_t VIRTUAL_STA_MAC[6]  = { 0x02, 0x00, 0x46, 0x50, 0x04, 0x01 };

static bool wlog_on(void)
{
    static int on = -1;

    if (on < 0) {
        on = getenv("FP4_WIFI_LOG") != NULL || getenv("FP4_MODEM_LOG") != NULL;
    }
    return on;
}

#define WLOG(fmt, ...) do { \
    if (wlog_on()) { \
        fprintf(stderr, "qcom-wcn3990: " fmt "\n", ##__VA_ARGS__); \
    } \
} while (0)

/* ---- DMA helpers via SMMU stream 0x20 ---- */

static void dma_read(QcomWcn3990State *s, uint64_t iova, void *buf, size_t len)
{
    address_space_read(&s->dma_as, iova, MEMTXATTRS_UNSPECIFIED, buf, len);
}

static void dma_write(QcomWcn3990State *s, uint64_t iova, const void *buf,
                      size_t len)
{
    address_space_write(&s->dma_as, iova, MEMTXATTRS_UNSPECIFIED, buf, len);
}

/* ---- Copy Engine DMA (64-bit descriptors, 16 bytes each) ---- */

static void ce_update_irq(QcomWcn3990State *s, unsigned id)
{
    WcnCeState *ce = &s->ce[id];
    bool pending = (ce->host_is & ce->host_ie) != 0;

    if (pending) {
        s->ce_wrapper_is |= BIT(id);
    } else {
        s->ce_wrapper_is &= ~BIT(id);
    }
    qemu_set_irq(s->ce_irqs[id], pending);
}

static bool ce_send_to_host(QcomWcn3990State *s, unsigned ce_id,
                            const uint8_t *data, size_t len)
{
    WcnCeState *ce = &s->ce[ce_id];
    uint32_t nents = ce->dr_size & 0x0fff;
    uint8_t desc[16];
    uint64_t desc_addr, buf_addr;
    uint16_t flags;

    if (!ce->dr_base || !nents || ce->dr_rd_idx == ce->dr_wr_idx) {
        WLOG("CE%u RX ring empty (base=0x%" PRIx64 " n=%u rd=%u wr=%u)",
             ce_id, ce->dr_base, nents, ce->dr_rd_idx, ce->dr_wr_idx);
        return false;
    }

    desc_addr = ce->dr_base + (uint64_t)ce->dr_rd_idx * 16;
    dma_read(s, desc_addr, desc, sizeof(desc));
    buf_addr = ldq_le_p(desc + 0) & 0x1fffffffffULL;
    flags = lduw_le_p(desc + 10);

    WLOG("CE%u T2H idx=%u desc_addr=0x%" PRIx64 " buf=0x%" PRIx64
         " len=%zu (ie=0x%x is=0x%x)",
         ce_id, ce->dr_rd_idx, desc_addr, buf_addr, len,
         ce->host_ie, ce->host_is);
    if (!buf_addr) {
        return false;
    }

    dma_write(s, buf_addr, data, len);
    stw_le_p(desc + 8, (uint16_t)len);
    stw_le_p(desc + 10, flags);
    dma_write(s, desc_addr + 8, desc + 8, 4);

    ce->dr_rd_idx = (ce->dr_rd_idx + 1) % nents;
    if (s->ce_index_base) {
        uint32_t le = cpu_to_le32(ce->dr_rd_idx);
        /* Shadow index memory: [0..11] SR_RD, [12..23] DR_RD */
        dma_write(s, s->ce_index_base + (WCN3990_NUM_CE + ce_id) * 4, &le, 4);
    }
    ce->host_is |= BIT(0);
    ce_update_irq(s, ce_id);
    return true;
}

/* ---- HTC Protocol ---- */

static bool htc_send_pkt(QcomWcn3990State *s, unsigned ce_id, uint8_t eid,
                         const uint8_t *payload, size_t plen,
                         uint8_t credit_eid, uint8_t credits)
{
    uint8_t trailer[8] = { 0 };
    size_t tlen = 0;
    size_t total;
    g_autofree uint8_t *pkt = NULL;

    if (credits > 0) {
        /* 4-byte HTC_RECORD_HDR + 4-byte HTC_CREDIT_REPORT */
        trailer[0] = 1;                 /* HTC_RECORD_CREDITS */
        trailer[1] = 4;                 /* length = 4 bytes (1 report) */
        trailer[4] = credit_eid;
        trailer[5] = credits;
        tlen = 8;
    }
    total = 8 + plen + tlen;
    pkt = g_malloc0(total);
    pkt[0] = eid;
    pkt[1] = tlen ? 0x02 : 0x00;        /* HTC_FLAGS_RECV_TRAILER */
    stw_le_p(pkt + 2, (uint16_t)(plen + tlen));
    pkt[4] = (uint8_t)tlen;             /* ctrl0 = trailer_len */
    if (plen && payload) {
        memcpy(pkt + 8, payload, plen);
    }
    if (tlen) {
        memcpy(pkt + 8 + plen, trailer, tlen);
    }
    return ce_send_to_host(s, ce_id, pkt, total);
}

static unsigned htc_ctrl_rx_ce(QcomWcn3990State *s)
{
    return 2;
}

static void wmi_append_tlv(GByteArray *arr, uint16_t tag,
                           const void *payload, uint16_t plen)
{
    uint32_t hdr = cpu_to_le32(((uint32_t)tag << 16) | plen);

    g_byte_array_append(arr, (const uint8_t *)&hdr, 4);
    if (plen && payload) {
        g_byte_array_append(arr, payload, plen);
    }
}

static void wmi_send_event(QcomWcn3990State *s, uint32_t evt_id,
                           const uint8_t *tlvs, size_t tlv_len,
                           uint8_t credits)
{
    size_t total = 4 + tlv_len;
    g_autofree uint8_t *buf = g_malloc0(total);

    stl_le_p(buf, evt_id);
    if (tlv_len && tlvs) {
        memcpy(buf + 4, tlvs, tlv_len);
    }
    WLOG("WMI EVT 0x%06x len=%zu (ce=2 eid=%u cred=%u)",
         evt_id, total, s->wmi_eid, credits);
    htc_send_pkt(s, 2, s->wmi_eid, buf, total, s->wmi_eid, credits);
}

static void wmi_send_service_ready(QcomWcn3990State *s)
{
    GByteArray *a = g_byte_array_new();
    /* TLV 0: tag=32, total 132 B -> 128 B payload */
    uint8_t fixed[128] = { 0 };
    /* TLV 1: tag=33, total 60 B -> 56 B payload */
    uint8_t regcap[56] = { 0 };
    /* TLV 2: tag=16, 32 x u32 = 128 B service bitmap */
    uint8_t svc_bmp[128] = { 0 };

    /* Default WMI ABI version */
    s->wmi_abi_ver[0] = 1;
    s->wmi_abi_ver[1] = 0;
    s->wmi_abi_ver[2] = 0x5f414351; /* "QCA_" */
    s->wmi_abi_ver[3] = 0x00004c4d; /* "ML\0\0" */
    s->wmi_abi_ver[4] = 0;
    s->wmi_abi_ver[5] = 0x5f494d57; /* "WMI_" */

    stl_le_p(fixed + 0, 0x01000000);          /* sw_version (+4 in TLV) */
    for (int i = 0; i < 6; i++) {
        stl_le_p(fixed + 4 + i * 4, s->wmi_abi_ver[i]); /* +8..+28 */
    }
    stl_le_p(fixed + 28, 0x0000003f);         /* phy_capability (+32) */
    stl_le_p(fixed + 32, 2);                  /* max_frag_entry (+36) */
    stl_le_p(fixed + 36, 2);                  /* num_rf_chains (+40) */
    stl_le_p(fixed + 40, 0x0000187f);         /* ht_cap_info (+44) */
    stl_le_p(fixed + 44, 0x338001b2);         /* vht_cap_info (+48) */
    stl_le_p(fixed + 48, 0x0000fffa);         /* vht_supp_mcs (+52) */
    stl_le_p(fixed + 52, 0);                  /* hw_min_tx_power (+56) */
    stl_le_p(fixed + 56, 30);                 /* hw_max_tx_power (+60) */
    stl_le_p(fixed + 68, 512);                /* max_bcn_ie_size (+72) */
    stl_le_p(fixed + 76, 64);                 /* max_num_scan_channels (+80) */
    stl_le_p(fixed + 112, 0);                 /* num_dbs_hw_modes (+0x74) */
    stl_le_p(fixed + 116, 1);                 /* max_supported_macs (+0x78) */
    stl_le_p(fixed + 124, 1024);              /* num_msdu_desc (+0x80) -> global TX pool */

    stl_le_p(regcap + 0, 0x00000030);         /* eeprom_rd = FCC */
    stl_le_p(regcap + 16, 0x0000001f);        /* wireless_modes */
    stl_le_p(regcap + 20, 2412);              /* low_2ghz_chan */
    stl_le_p(regcap + 24, 2484);              /* high_2ghz_chan */
    stl_le_p(regcap + 28, 5180);              /* low_5ghz_chan */
    stl_le_p(regcap + 32, 5825);              /* high_5ghz_chan */

    wmi_append_tlv(a, WMITLV_TAG_STRUC_SVC_READY, fixed, sizeof(fixed));
    wmi_append_tlv(a, WMITLV_TAG_STRUC_HAL_REG_CAP, regcap, sizeof(regcap));
    wmi_append_tlv(a, WMITLV_TAG_ARRAY_UINT32, svc_bmp, sizeof(svc_bmp));
    wmi_append_tlv(a, WMITLV_TAG_ARRAY_STRUC, NULL, 0);
    wmi_append_tlv(a, WMITLV_TAG_ARRAY_UINT32, NULL, 0);

    wmi_send_event(s, WMI_SERVICE_READY_EVENTID, a->data, a->len, 0);
    g_byte_array_unref(a);
}

static void wmi_send_ready(QcomWcn3990State *s)
{
    GByteArray *a = g_byte_array_new();
    /* TLV 0: tag=35, total 76 B -> 72 B payload */
    uint8_t fixed[72] = { 0 };
    static const uint8_t mac[6] = { 0x02, 0x00, 0x46, 0x50, 0x04, 0x01 };

    for (int i = 0; i < 6; i++) {
        stl_le_p(fixed + i * 4, s->wmi_abi_ver[i]); /* +4..+24 in TLV */
    }
    /* wmi_mac_addr at +28 in TLV (= +24 in payload) */
    memcpy(fixed + 24, mac, 6);
    stl_le_p(fixed + 32, 0);                  /* status = SUCCESS (+36) */
    stl_le_p(fixed + 36, 0);                  /* num_dscp_table (+40) */
    stl_le_p(fixed + 40, 0);                  /* num_extra_mac_addr (+44) */
    stl_le_p(fixed + 44, 16);                 /* num_total_peers (+48) */
    stl_le_p(fixed + 48, 0);                  /* num_extra_peers (+52) */
    stl_le_p(fixed + 52, 32);                 /* max_ast_index (+56) */

    wmi_append_tlv(a, WMITLV_TAG_STRUC_READY_EVT, fixed, sizeof(fixed));
    wmi_append_tlv(a, WMITLV_TAG_ARRAY_FIXED_STRUC, NULL, 0);

    wmi_send_event(s, WMI_READY_EVENTID, a->data, a->len, 1);
    g_byte_array_unref(a);
}

static void htt_send_peer_map(QcomWcn3990State *s, uint8_t vdev_id,
                              uint16_t peer_id, const uint8_t mac[6])
{
    uint8_t msg[12] = { 0 };

    msg[0] = HTT_T2H_MSG_TYPE_PEER_MAP;
    msg[1] = vdev_id;
    stw_le_p(msg + 2, peer_id);
    memcpy(msg + 4, mac, 6);
    WLOG("HTT TX PEER_MAP vdev=%u peer_id=%u mac=%02x:%02x:%02x:%02x:%02x:%02x",
         vdev_id, peer_id, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    htc_send_pkt(s, 1, s->htt_eid, msg, sizeof(msg), 0, 0);
}

static void htt_send_peer_unmap(QcomWcn3990State *s, uint16_t peer_id)
{
    uint8_t msg[4] = { 0 };

    msg[0] = HTT_T2H_MSG_TYPE_PEER_UNMAP;
    stw_le_p(msg + 2, peer_id);
    WLOG("HTT TX PEER_UNMAP peer_id=%u", peer_id);
    htc_send_pkt(s, 1, s->htt_eid, msg, sizeof(msg), 0, 0);
}

static void wmi_send_scan_event(QcomWcn3990State *s, uint32_t event,
                                uint32_t reason, uint32_t scan_req_id,
                                uint32_t scan_id, uint32_t vdev_id,
                                uint8_t credits)
{
    GByteArray *a = g_byte_array_new();
    uint8_t ev[32] = { 0 };

    stl_le_p(ev + 0, event);                  /* +4 in TLV */
    stl_le_p(ev + 4, reason);                 /* +8 in TLV */
    stl_le_p(ev + 8, VIRTUAL_AP_FREQ);        /* +12 channel_freq */
    stl_le_p(ev + 12, scan_req_id);           /* +16 scan_req_id */
    stl_le_p(ev + 16, scan_id);               /* +20 scan_id */
    stl_le_p(ev + 20, vdev_id);               /* +24 vdev_id */
    stl_le_p(ev + 24, (uint32_t)qemu_clock_get_us(QEMU_CLOCK_VIRTUAL));
    wmi_append_tlv(a, WMITLV_TAG_STRUC_SCAN_EVT, ev, sizeof(ev));
    wmi_send_event(s, WMI_SCAN_EVENTID, a->data, a->len, credits);
    g_byte_array_unref(a);
}

static void wmi_send_mgmt_rx(QcomWcn3990State *s, const uint8_t *frame,
                             size_t flen)
{
    GByteArray *a = g_byte_array_new();
    uint8_t hdr[68] = { 0 };
    uint8_t ext[16] = { 0 };
    size_t padded = QEMU_ALIGN_UP(flen, 4);
    g_autofree uint8_t *fbuf = g_malloc0(padded);

    memcpy(fbuf, frame, flen);
    /* WMI_MGMT_RX_EVENTID (0x007001): 12 TLVs per evt_attr_list */
    stl_le_p(hdr + 0, VIRTUAL_AP_CHAN);       /* +4 channel */
    stl_le_p(hdr + 4, 54);                    /* +8 snr (dB) -> rssi=-42 dBm */
    stl_le_p(hdr + 8, 6000);                  /* +12 rate (kbps) */
    stl_le_p(hdr + 12, 1);                    /* +16 phy_mode (11g) */
    stl_le_p(hdr + 16, (uint32_t)flen);       /* +20 buf_len */
    stl_le_p(hdr + 20, 0);                    /* +24 status = OK */
    stl_le_p(hdr + 24, 54);                   /* +28 rssi_ctl[0] */
    stl_le_p(hdr + 28, 54);                   /* +32 rssi_ctl[1] */
    stl_le_p(hdr + 32, 0);                    /* +36 rssi_ctl[2] */
    stl_le_p(hdr + 36, 0);                    /* +40 rssi_ctl[3] */
    stl_le_p(hdr + 40, 0);                    /* +44 flags */
    stl_le_p(hdr + 44, (uint32_t)-42);        /* +48 rssi */
    stl_le_p(hdr + 48, 0);                    /* +52 tsf_delta */
    stl_le_p(hdr + 60, 0);                    /* +64 pdev_id */
    stl_le_p(hdr + 64, VIRTUAL_AP_FREQ);      /* +68 chan_freq */

    wmi_append_tlv(a, WMITLV_TAG_STRUC_MGMT_RX_HDR, hdr, sizeof(hdr));
    wmi_append_tlv(a, WMITLV_TAG_ARRAY_BYTE, fbuf, (uint16_t)padded);
    wmi_append_tlv(a, WMITLV_TAG_ARRAY_STRUC, NULL, 0);
    wmi_append_tlv(a, WMITLV_TAG_STRUC_MGMT_RX_EXT, ext, sizeof(ext));
    wmi_append_tlv(a, WMITLV_TAG_ARRAY_STRUC, NULL, 0);
    wmi_append_tlv(a, WMITLV_TAG_ARRAY_STRUC, NULL, 0);
    wmi_append_tlv(a, WMITLV_TAG_ARRAY_STRUC, NULL, 0);
    wmi_append_tlv(a, WMITLV_TAG_ARRAY_BYTE, NULL, 0);
    wmi_append_tlv(a, WMITLV_TAG_ARRAY_STRUC, NULL, 0);
    wmi_append_tlv(a, WMITLV_TAG_ARRAY_STRUC, NULL, 0);
    wmi_append_tlv(a, WMITLV_TAG_ARRAY_STRUC, NULL, 0);
    wmi_append_tlv(a, WMITLV_TAG_ARRAY_BYTE, NULL, 0);

    wmi_send_event(s, WMI_MGMT_RX_EVENTID, a->data, a->len, 0);
    g_byte_array_unref(a);
}

static size_t build_ap_ies(uint8_t *out, bool include_ssid)
{
    size_t pos = 0;
    static const uint8_t rates[] = { 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24 };
    static const uint8_t erates[] = { 0x30, 0x48, 0x60, 0x6c };
    uint8_t ht_cap[26] = { 0 };
    uint8_t ht_op[22] = { 0 };

    if (include_ssid) {
        size_t slen = strlen(VIRTUAL_AP_SSID);
        out[pos++] = 0; /* SSID */
        out[pos++] = (uint8_t)slen;
        memcpy(out + pos, VIRTUAL_AP_SSID, slen);
        pos += slen;
    }
    /* Supported Rates */
    out[pos++] = 1;
    out[pos++] = sizeof(rates);
    memcpy(out + pos, rates, sizeof(rates));
    pos += sizeof(rates);
    /* DS Parameter Set */
    out[pos++] = 3;
    out[pos++] = 1;
    out[pos++] = VIRTUAL_AP_CHAN;
    /* Extended Supported Rates */
    out[pos++] = 50;
    out[pos++] = sizeof(erates);
    memcpy(out + pos, erates, sizeof(erates));
    pos += sizeof(erates);
    /* HT Capabilities (802.11n 20 MHz, MCS 0..7) */
    stw_le_p(ht_cap + 0, 0x016c);
    ht_cap[2] = 0x17;
    ht_cap[3] = 0xff; /* MCS 0..7 */
    out[pos++] = 45;
    out[pos++] = sizeof(ht_cap);
    memcpy(out + pos, ht_cap, sizeof(ht_cap));
    pos += sizeof(ht_cap);
    /* HT Operation */
    ht_op[0] = VIRTUAL_AP_CHAN;
    out[pos++] = 61;
    out[pos++] = sizeof(ht_op);
    memcpy(out + pos, ht_op, sizeof(ht_op));
    pos += sizeof(ht_op);

    return pos;
}

static void wmi_send_ap_beacon(QcomWcn3990State *s, uint8_t subtype,
                               const uint8_t dst[6])
{
    uint8_t f[256] = { 0 };
    size_t pos = 0;
    uint16_t fc = (uint16_t)((subtype << 4) | 0x0000);
    uint64_t tsf = qemu_clock_get_us(QEMU_CLOCK_VIRTUAL);

    stw_le_p(f + 0, fc);
    stw_le_p(f + 2, 0);
    memcpy(f + 4, dst, 6);                    /* addr1 = DA */
    memcpy(f + 10, VIRTUAL_AP_BSSID, 6);      /* addr2 = SA */
    memcpy(f + 16, VIRTUAL_AP_BSSID, 6);      /* addr3 = BSSID */
    stw_le_p(f + 22, (uint16_t)((++s->seq_num) << 4));
    pos = 24;
    stq_le_p(f + pos, tsf); pos += 8;         /* timestamp */
    stw_le_p(f + pos, 100); pos += 2;         /* beacon interval (100 TU) */
    stw_le_p(f + pos, 0x0401); pos += 2;      /* cap: ESS | ShortSlot, OPEN */
    pos += build_ap_ies(f + pos, true);
    wmi_send_mgmt_rx(s, f, pos);
}

static void ap_handle_mgmt_frame(QcomWcn3990State *s, const uint8_t *frame,
                                 size_t frame_len)
{
    uint16_t fc;
    uint8_t ftype, subtype;
    const uint8_t *sta_mac;

    if (frame_len < 24) {
        return;
    }
    fc = lduw_le_p(frame);
    ftype = (fc >> 2) & 3;
    subtype = (fc >> 4) & 0xf;
    sta_mac = frame + 10;

    if (ftype != 0) {
        return;
    }
    WLOG("AP RX mgmt subtype=0x%x flen=%zu from %02x:%02x:%02x:%02x:%02x:%02x",
         subtype, frame_len, sta_mac[0], sta_mac[1], sta_mac[2],
         sta_mac[3], sta_mac[4], sta_mac[5]);

    if (subtype == 0x4) {
        /* Probe Request -> Probe Response */
        wmi_send_ap_beacon(s, 0x5, sta_mac);
    } else if (subtype == 0xb) {
        /* Authentication Request (Open System) -> Auth Response (seq=2, ok) */
        uint8_t rsp[30] = { 0 };
        stw_le_p(rsp + 0, 0x00b0);            /* Auth */
        memcpy(rsp + 4, sta_mac, 6);
        memcpy(rsp + 10, VIRTUAL_AP_BSSID, 6);
        memcpy(rsp + 16, VIRTUAL_AP_BSSID, 6);
        stw_le_p(rsp + 22, (uint16_t)((++s->seq_num) << 4));
        stw_le_p(rsp + 24, 0);                /* Open System */
        stw_le_p(rsp + 26, 2);                /* Seq 2 */
        stw_le_p(rsp + 28, 0);                /* Status = SUCCESS */
        WLOG("AP TX Auth Response -> %02x:%02x:%02x:%02x:%02x:%02x",
             sta_mac[0], sta_mac[1], sta_mac[2],
             sta_mac[3], sta_mac[4], sta_mac[5]);
        wmi_send_mgmt_rx(s, rsp, sizeof(rsp));
    } else if (subtype == 0x0 || subtype == 0x2) {
        /* Assoc / Reassoc Request -> Assoc / Reassoc Response (AID=1, ok) */
        uint8_t rsp[256] = { 0 };
        size_t pos = 24;
        uint16_t rsp_fc = (subtype == 0x0) ? 0x0010 : 0x0030;

        memcpy(s->sta_mac, sta_mac, 6);
        stw_le_p(rsp + 0, rsp_fc);
        memcpy(rsp + 4, sta_mac, 6);
        memcpy(rsp + 10, VIRTUAL_AP_BSSID, 6);
        memcpy(rsp + 16, VIRTUAL_AP_BSSID, 6);
        stw_le_p(rsp + 22, (uint16_t)((++s->seq_num) << 4));
        stw_le_p(rsp + pos, 0x0401); pos += 2; /* cap */
        stw_le_p(rsp + pos, 0); pos += 2;      /* status = SUCCESS */
        stw_le_p(rsp + pos, 0xc001); pos += 2; /* AID = 1 */
        pos += build_ap_ies(rsp + pos, false);
        WLOG("AP TX Assoc Response (AID=1) -> %02x:%02x:%02x:%02x:%02x:%02x",
             sta_mac[0], sta_mac[1], sta_mac[2],
             sta_mac[3], sta_mac[4], sta_mac[5]);
        wmi_send_mgmt_rx(s, rsp, pos);
    }
}

static void wmi_handle_mgmt_tx(QcomWcn3990State *s, const uint8_t *buf,
                               size_t len)
{
    uint32_t vdev_id, desc_id, paddr_lo, paddr_hi, frame_len;
    uint64_t paddr;
    uint8_t frame[512] = { 0 };
    GByteArray *a;
    uint8_t compl[16] = { 0 };

    if (len < 36) {
        htc_send_pkt(s, 2, s->wmi_eid, NULL, 0, s->wmi_eid, 1);
        return;
    }
    vdev_id = (uint32_t)ldl_le_p(buf + 8);
    desc_id = (uint32_t)ldl_le_p(buf + 16);
    paddr_lo = (uint32_t)ldl_le_p(buf + 20);
    paddr_hi = (uint32_t)ldl_le_p(buf + 24);
    frame_len = (uint32_t)ldl_le_p(buf + 28);
    paddr = (((uint64_t)(paddr_hi & 0x1f)) << 32) | paddr_lo;
    if (frame_len > sizeof(frame)) {
        frame_len = sizeof(frame);
    }
    if (paddr && frame_len >= 24) {
        dma_read(s, paddr, frame, frame_len);
    }

    WLOG("WMI MGMT_TX vdev=%u desc=%u paddr=0x%" PRIx64 " flen=%u",
         vdev_id, desc_id, paddr, frame_len);

    /* Send WMI_MGMT_TX_COMPLETION_EVENTID (0x007009) */
    a = g_byte_array_new();
    stl_le_p(compl + 0, desc_id);
    stl_le_p(compl + 4, 0); /* status = OK */
    stl_le_p(compl + 8, 0); /* pdev_id */
    stl_le_p(compl + 12, 0); /* ppdu_id */
    wmi_append_tlv(a, WMITLV_TAG_STRUC_MGMT_TX_COMPL, compl, sizeof(compl));
    wmi_send_event(s, WMI_MGMT_TX_COMPLETION_EVENTID, a->data, a->len, 1);
    g_byte_array_unref(a);

    ap_handle_mgmt_frame(s, frame, frame_len);
}

static void wmi_handle_cmd(QcomWcn3990State *s, const uint8_t *buf, size_t len)
{
    uint32_t cmd_id;

    if (len < 4) {
        return;
    }
    cmd_id = ldl_le_p(buf) & 0xffffff;
    WLOG("WMI CMD 0x%06x len=%zu", cmd_id, len);

    switch (cmd_id) {
    case WMI_INIT_CMDID:
        /* Copy host_abi_version from TLV 0 (+8..+31 after 4B cmd + 4B tlv hdr) */
        if (len >= 32) {
            for (int i = 0; i < 6; i++) {
                s->wmi_abi_ver[i] = ldl_le_p(buf + 8 + i * 4);
            }
            WLOG("WMI INIT abi=%u.%u ns=%08x:%08x:%08x:%08x",
                 s->wmi_abi_ver[0], s->wmi_abi_ver[1],
                 s->wmi_abi_ver[2], s->wmi_abi_ver[3],
                 s->wmi_abi_ver[4], s->wmi_abi_ver[5]);
        }
        wmi_send_ready(s);
        break;
    case WMI_START_SCAN_CMDID: {
        static const uint8_t bcast[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
        uint32_t scan_id = (len >= 12) ? ldl_le_p(buf + 8) : 0;
        uint32_t scan_req_id = (len >= 16) ? ldl_le_p(buf + 12) : 0;
        uint32_t vdev_id = (len >= 20) ? ldl_le_p(buf + 16) : 0;

        WLOG("WMI START_SCAN scan_id=%u req_id=%u vdev=%u -> reporting \"%s\"",
             scan_id, scan_req_id, vdev_id, VIRTUAL_AP_SSID);
        wmi_send_scan_event(s, WMI_SCAN_EVENT_STARTED, WMI_SCAN_REASON_NONE,
                            scan_req_id, scan_id, vdev_id, 1);
        wmi_send_ap_beacon(s, 0x8, bcast); /* Beacon */
        wmi_send_ap_beacon(s, 0x5, s->sta_mac[0] ? s->sta_mac : VIRTUAL_STA_MAC);
        wmi_send_scan_event(s, WMI_SCAN_EVENT_COMPLETED,
                            WMI_SCAN_REASON_COMPLETED,
                            scan_req_id, scan_id, vdev_id, 0);
        break;
    }
    case WMI_STOP_SCAN_CMDID: {
        uint32_t scan_req_id = (len >= 12) ? ldl_le_p(buf + 8) : 0;
        uint32_t vdev_id = (len >= 16) ? ldl_le_p(buf + 12) : 0;
        uint32_t scan_id = (len >= 24) ? ldl_le_p(buf + 20) : 0;
        wmi_send_scan_event(s, WMI_SCAN_EVENT_COMPLETED,
                            WMI_SCAN_REASON_COMPLETED,
                            scan_req_id, scan_id, vdev_id, 1);
        break;
    }
    case WMI_VDEV_CREATE_CMDID: {
        uint32_t vdev_id = (len >= 12) ? ldl_le_p(buf + 8) : 0;
        if (len >= 28) {
            memcpy(s->sta_mac, buf + 20, 6);
            WLOG("WMI VDEV_CREATE vdev=%u mac=%02x:%02x:%02x:%02x:%02x:%02x",
                 vdev_id, s->sta_mac[0], s->sta_mac[1], s->sta_mac[2],
                 s->sta_mac[3], s->sta_mac[4], s->sta_mac[5]);
        }
        htc_send_pkt(s, 2, s->wmi_eid, NULL, 0, s->wmi_eid, 1);
        break;
    }
    case WMI_VDEV_DELETE_CMDID: {
        uint32_t vdev_id = (len >= 12) ? ldl_le_p(buf + 8) : 0;
        uint8_t fp_unmap[16] = { 0 };

        htc_send_pkt(s, 2, s->wmi_eid, NULL, 0, s->wmi_eid, 1);
        stl_le_p(fp_unmap + 0, HTT_T2H_MSG_TYPE_FLOW_POOL_UNMAP);
        stl_le_p(fp_unmap + 4, 0);        /* FLOW_TYPE_VDEV */
        stl_le_p(fp_unmap + 8, vdev_id);  /* flow_id */
        stl_le_p(fp_unmap + 12, vdev_id); /* flow_pool_id */
        WLOG("HTT TX FLOW_POOL_UNMAP vdev=%u pool=%u", vdev_id, vdev_id);
        htc_send_pkt(s, 1, s->htt_eid, fp_unmap, sizeof(fp_unmap), 0, 0);
        break;
    }
    case WMI_VDEV_START_REQUEST_CMDID:
    case WMI_VDEV_RESTART_REQUEST_CMDID: {
        GByteArray *a = g_byte_array_new();
        uint8_t rsp[56] = { 0 };
        uint8_t fp_map[24] = { 0 };
        uint32_t vdev_id = (len >= 12) ? ldl_le_p(buf + 8) : 0;
        uint32_t req_id = (len >= 16) ? ldl_le_p(buf + 12) : 0;

        stl_le_p(rsp + 0, vdev_id);
        stl_le_p(rsp + 4, req_id);
        stl_le_p(rsp + 8, (cmd_id == WMI_VDEV_RESTART_REQUEST_CMDID) ? 1 : 0);
        stl_le_p(rsp + 12, 0); /* status = OK */
        wmi_append_tlv(a, WMITLV_TAG_STRUC_VDEV_START_RSP, rsp, sizeof(rsp));
        wmi_send_event(s, WMI_VDEV_START_RESP_EVENTID, a->data, a->len, 1);
        g_byte_array_unref(a);

        /*
         * Map TX descriptor flow pool once ol_txrx_vdev_attach() has run
         * (which completes after WMI_VDEV_CREATE and before VDEV_START).
         */
        stl_le_p(fp_map + 0, (1u << 8) | HTT_T2H_MSG_TYPE_FLOW_POOL_MAP);
        stl_le_p(fp_map + 4, 0);          /* FLOW_TYPE_VDEV */
        stl_le_p(fp_map + 8, vdev_id);    /* flow_id */
        stl_le_p(fp_map + 12, vdev_id);   /* flow_pool_id */
        stl_le_p(fp_map + 16, 512);       /* flow_pool_size */
        WLOG("HTT TX FLOW_POOL_MAP vdev=%u pool=%u size=512", vdev_id, vdev_id);
        htc_send_pkt(s, 1, s->htt_eid, fp_map, sizeof(fp_map), 0, 0);
        break;
    }
    case WMI_VDEV_UP_CMDID:
        s->associated = true;
        WLOG("WMI VDEV_UP vdev=%u -> ASSOCIATED!",
             (len >= 12) ? ldl_le_p(buf + 8) : 0);
        htc_send_pkt(s, 2, s->wmi_eid, NULL, 0, s->wmi_eid, 1);
        break;
    case WMI_VDEV_DOWN_CMDID:
        s->associated = false;
        htc_send_pkt(s, 2, s->wmi_eid, NULL, 0, s->wmi_eid, 1);
        break;
    case WMI_VDEV_STOP_CMDID: {
        GByteArray *a = g_byte_array_new();
        uint8_t rsp[4] = { 0 };
        uint32_t vdev_id = (len >= 12) ? ldl_le_p(buf + 8) : 0;

        s->associated = false;
        stl_le_p(rsp + 0, vdev_id);
        wmi_append_tlv(a, WMITLV_TAG_STRUC_VDEV_STOPPED, rsp, sizeof(rsp));
        wmi_send_event(s, WMI_VDEV_STOPPED_EVENTID, a->data, a->len, 1);
        g_byte_array_unref(a);
        break;
    }
    case WMI_PEER_CREATE_CMDID: {
        uint32_t vdev_id = (len >= 12) ? ldl_le_p(buf + 8) : 0;
        uint8_t mac[6] = { 0 };
        uint16_t pid = 0;

        if (len >= 20) {
            memcpy(mac, buf + 12, 6);
        }
        for (int i = 0; i < 16; i++) {
            if (!s->peers[i].used) {
                s->peers[i].used = true;
                s->peers[i].vdev_id = (uint8_t)vdev_id;
                s->peers[i].peer_id = (uint16_t)(i + 1);
                memcpy(s->peers[i].mac, mac, 6);
                pid = s->peers[i].peer_id;
                break;
            }
        }
        htc_send_pkt(s, 2, s->wmi_eid, NULL, 0, s->wmi_eid, 1);
        if (pid) {
            htt_send_peer_map(s, (uint8_t)vdev_id, pid, mac);
        }
        break;
    }
    case WMI_PEER_DELETE_CMDID: {
        uint8_t mac[6] = { 0 };
        uint16_t pid = 0;

        if (len >= 20) {
            memcpy(mac, buf + 12, 6);
        }
        for (int i = 0; i < 16; i++) {
            if (s->peers[i].used && memcmp(s->peers[i].mac, mac, 6) == 0) {
                pid = s->peers[i].peer_id;
                s->peers[i].used = false;
                break;
            }
        }
        htc_send_pkt(s, 2, s->wmi_eid, NULL, 0, s->wmi_eid, 1);
        if (pid) {
            htt_send_peer_unmap(s, pid);
        }
        break;
    }
    case WMI_MGMT_TX_SEND_CMDID:
        wmi_handle_mgmt_tx(s, buf, len);
        break;
    default:
        /* Return 1 HTC credit so host never stalls */
        htc_send_pkt(s, 2, s->wmi_eid, NULL, 0, s->wmi_eid, 1);
        break;
    }
}

static void htt_handle_h2t(QcomWcn3990State *s, const uint8_t *buf, size_t len)
{
    uint8_t msg_type;

    if (len < 1) {
        return;
    }
    msg_type = buf[0];
    WLOG("HTT H2T type=0x%02x len=%zu", msg_type, len);
    switch (msg_type) {
    case HTT_H2T_MSG_TYPE_VERSION_REQ: {
        uint8_t resp[4] = { HTT_T2H_MSG_TYPE_VERSION_CONF, 0x88, 3, 0 };
        WLOG("HTT TX VERSION_CONF 3.136 on CE1 eid=%u", s->htt_eid);
        htc_send_pkt(s, 1, s->htt_eid, resp, sizeof(resp), s->htt_eid, 1);
        break;
    }
    case HTT_H2T_MSG_TYPE_RX_RING_CFG:
        if (len >= 28) {
            uint64_t fw_lo = (uint32_t)ldl_le_p(buf + 4);
            uint64_t fw_hi = (uint32_t)ldl_le_p(buf + 8) & 0x1f;
            uint64_t base_lo = (uint32_t)ldl_le_p(buf + 12);
            uint64_t base_hi = (uint32_t)ldl_le_p(buf + 16) & 0x1f;
            uint32_t w5 = (uint32_t)ldl_le_p(buf + 20);
            uint32_t w6 = (uint32_t)ldl_le_p(buf + 24);
            uint32_t w7 = (len >= 32) ? (uint32_t)ldl_le_p(buf + 28) : 0x008a004a;

            s->htt_rx_fw_idx_addr = (fw_hi << 32) | fw_lo;
            s->htt_rx_ring_base = (base_hi << 32) | base_lo;
            s->htt_rx_ring_size = w5 & 0xffff;
            s->htt_rx_buf_size = (w6 & 0xffff);
            s->htt_rx_pkt_off = ((w7 >> 16) & 0xffff) * 4;
            if (!s->htt_rx_pkt_off) {
                s->htt_rx_pkt_off = 0x228;
            }
            s->htt_rx_fw_idx = 0;
            WLOG("HTT RX_RING_CFG base=0x%" PRIx64 " fw_idx=0x%" PRIx64
                 " nents=%u pkt_off=0x%x",
                 s->htt_rx_ring_base, s->htt_rx_fw_idx_addr,
                 s->htt_rx_ring_size, s->htt_rx_pkt_off);
        }
        break;
    case HTT_H2T_MSG_TYPE_TX_FRM: {
        uint32_t w0, w1;
        uint8_t pkt_type;
        uint16_t pkt_len, desc_id;
        uint64_t frag_paddr;
        uint8_t pkt[2048];
        size_t total = 0;
        uint8_t compl[8] = { 0 };

        if (len < 20) {
            break;
        }
        w0 = (uint32_t)ldl_le_p(buf + 0);
        w1 = (uint32_t)ldl_le_p(buf + 4);
        pkt_type = (w0 >> 13) & 0x7;
        pkt_len = w1 & 0xffff;
        desc_id = (w1 >> 16) & 0xffff;
        frag_paddr = (((uint64_t)((uint32_t)ldl_le_p(buf + 12) & 0x1f)) << 32) |
                     (uint32_t)ldl_le_p(buf + 8);

        if (frag_paddr && pkt_len > 0 && pkt_len <= sizeof(pkt)) {
            if (frag_paddr == s->last_ce4_pkt_iova || pkt_type == 3) {
                /* Direct linear DMA buffer (802.11 MGMT or single-frag TX) */
                dma_read(s, frag_paddr, pkt, pkt_len);
                total = pkt_len;
            } else {
                uint8_t fdesc[24 + 6 * 8];
                static bool logged_data_fdesc;
                dma_read(s, frag_paddr, fdesc, sizeof(fdesc));
                if (!logged_data_fdesc) {
                    logged_data_fdesc = true;
                    WLOG("HTT DATA fdesc@0x%" PRIx64 " (pkt_type=%u len=%u ce4_pkt=0x%" PRIx64 "): "
                         "%08x %08x %08x %08x %08x %08x | %08x %08x %08x %08x",
                         frag_paddr, pkt_type, pkt_len, s->last_ce4_pkt_iova,
                         ldl_le_p(fdesc + 0), ldl_le_p(fdesc + 4),
                         ldl_le_p(fdesc + 8), ldl_le_p(fdesc + 12),
                         ldl_le_p(fdesc + 16), ldl_le_p(fdesc + 20),
                         ldl_le_p(fdesc + 24), ldl_le_p(fdesc + 28),
                         ldl_le_p(fdesc + 32), ldl_le_p(fdesc + 36));
                }
                /* Standard msdu_ext_desc_64: 24-byte TSO hdr + {paddr_lo, (len<<16)|paddr_hi} */
                for (int i = 0; i < 6 && total < pkt_len; i++) {
                    uint32_t flo = (uint32_t)ldl_le_p(fdesc + 24 + i * 8);
                    uint32_t fhi = (uint32_t)ldl_le_p(fdesc + 24 + i * 8 + 4);
                    uint16_t flen = (fhi >> 16) & 0xffff;
                    uint64_t fp = (((uint64_t)(fhi & 0x1f)) << 32) | flo;

                    if (!flo || !flen) {
                        break;
                    }
                    if (total + flen > pkt_len) {
                        flen = pkt_len - total;
                    }
                    dma_read(s, fp, pkt + total, flen);
                    total += flen;
                }
                /* Fallback: read directly from CE4 2nd gather fragment DMA buffer */
                if (total == 0 && s->last_ce4_pkt_iova) {
                    dma_read(s, s->last_ce4_pkt_iova, pkt, pkt_len);
                    total = pkt_len;
                }
            }
            if (total == 0 && len > 20) {
                total = MIN(len - 20, (size_t)pkt_len);
                memcpy(pkt, buf + 20, total);
            }
        }

        /* Complete TX immediately (odd count needs 0xffff sentinel at +6) */
        compl[0] = HTT_T2H_MSG_TYPE_TX_COMPL_IND;
        compl[1] = 0; /* HTT_TX_COMPL_IND_STAT_OK */
        compl[2] = 1; /* num_msdus = 1 */
        compl[3] = 0;
        stw_le_p(compl + 4, desc_id);
        stw_le_p(compl + 6, 0xffff); /* HTT_TX_COMPL_INV_TX_ID sentinel */
        htc_send_pkt(s, 1, s->htt_eid, compl, sizeof(compl), 0, 0);

        if (pkt_type == 3 || pkt_type == 0) {
            /* 802.11 Management / Raw frame */
            ap_handle_mgmt_frame(s, pkt, total);
        } else if ((pkt_type == 2 || pkt_type == 4) && total >= 14) {
            /* 802.3 / Ethernet II data frame -> finalize HW TX csum -> libslirp */
            uint16_t ethertype = lduw_be_p(pkt + 12);
            if (ethertype == 0x0800) {
                net_checksum_calculate(pkt, total, CSUM_ALL);
            } else if (ethertype == 0x86dd && total >= 54) {
                uint16_t plen = lduw_be_p(pkt + 18);
                uint8_t nh = pkt[20];
                size_t csum_off = (nh == 6) ? 16 : (nh == 17) ? 6 :
                                  (nh == 58) ? 2 : 0;
                if (csum_off && plen >= csum_off + 2 &&
                    54 + (size_t)plen <= total) {
                    uint8_t *l4 = pkt + 54;
                    uint32_t sum = 0;
                    uint16_t csum;
                    stw_be_p(l4 + csum_off, 0);
                    sum += net_checksum_add(32, pkt + 22); /* src+dst IPv6 */
                    sum += (uint32_t)plen + (uint32_t)nh;
                    sum += net_checksum_add(plen, l4);
                    csum = (nh == 17) ? net_checksum_finish_nozero(sum)
                                      : net_checksum_finish(sum);
                    stw_be_p(l4 + csum_off, csum);
                }
            }
            WLOG("HTT DATA TX ethertype=0x%04x len=%zu", ethertype, total);
            if (s->nic) {
                qemu_send_packet(qemu_get_queue(s->nic), pkt, total);
            }
        } else {
            WLOG("HTT TX_FRM pkt_type=%u desc=%u len=%u (got %zu)",
                 pkt_type, desc_id, pkt_len, total);
        }
        break;
    }
    default:
        /* CE1 HTT fastpath does not use HTC credit-only trailer frames. */
        break;
    }
}

static void htc_send_ready(QcomWcn3990State *s)
{
    uint8_t msg[20] = { 0 };
    unsigned rx_ce = htc_ctrl_rx_ce(s);

    if (s->htc_ready_sent) {
        return;
    }
    if (s->ce[rx_ce].dr_wr_idx == 0 || !(s->ce[rx_ce].host_ie & 1)) {
        return;
    }
    /* HTC_MSG_READY_ID (0x0001): credit_cnt=32, credit_sz=1536, max_ep=8 */
    stw_le_p(msg + 0, HTC_MSG_READY_ID);
    stw_le_p(msg + 2, 32);              /* credit_count */
    stw_le_p(msg + 4, 1536);            /* credit_size */
    msg[6] = 8;                         /* max_endpoints */
    msg[7] = 0;                         /* pad */
    msg[8] = 1;                         /* htc_version = 1 */
    msg[9] = 1;                         /* max_msgs_per_htc_bundle */
    WLOG("HTC TX READY on CE%u (CE1 wr=%u ie=%x, CE2 wr=%u ie=%x)",
         rx_ce, s->ce[1].dr_wr_idx, s->ce[1].host_ie,
         s->ce[2].dr_wr_idx, s->ce[2].host_ie);
    if (htc_send_pkt(s, rx_ce, 0, msg, sizeof(msg), 0, 0)) {
        s->htc_ready_sent = true;
    }
}

static void htc_timer_cb(void *opaque)
{
    QcomWcn3990State *s = opaque;

    if (!s->htc_ready_sent) {
        htc_send_ready(s);
    } else if (s->htc_setup_done) {
        WLOG("Timer firing WMI_SERVICE_READY_EVENT (CE2 wr=%u rd=%u ie=%x is=%x)",
             s->ce[2].dr_wr_idx, s->ce[2].dr_rd_idx,
             s->ce[2].host_ie, s->ce[2].host_is);
        wmi_send_service_ready(s);
    }
}

static void htc_handle_ctrl(QcomWcn3990State *s, const uint8_t *buf, size_t len)
{
    uint16_t mid;

    if (len < 2) {
        return;
    }
    mid = lduw_le_p(buf);
    WLOG("HTC CTRL RX mid=0x%04x len=%zu", mid, len);
    switch (mid) {
    case HTC_MSG_CONNECT_SERVICE_ID: {
        uint16_t svc_id = (len >= 4) ? lduw_le_p(buf + 2) : 0;
        uint8_t eid = ++s->next_eid;
        uint8_t resp[12] = { 0 };
        uint16_t max_sz = 2048;

        if (svc_id == HTC_SVC_WMI_CONTROL) {
            s->wmi_eid = eid;
            max_sz = 2048;
        } else if (svc_id == HTC_SVC_HTT_DATA_MSG) {
            s->htt_eid = eid;
            max_sz = 1664;
        }
        WLOG("HTC CONNECT_SERVICE svc=0x%04x -> eid=%u max_sz=%u",
             svc_id, eid, max_sz);
        stw_le_p(resp + 0, HTC_MSG_CONNECT_SERVICE_RESP_ID);
        stw_le_p(resp + 2, svc_id);
        resp[4] = 0;                    /* HTC_SERVICE_SUCCESS */
        resp[5] = eid;
        stw_le_p(resp + 6, max_sz);
        resp[8] = 0;                    /* serv_meta_len */
        htc_send_pkt(s, htc_ctrl_rx_ce(s), 0, resp, sizeof(resp), 0, 0);
        break;
    }
    case HTC_MSG_SETUP_COMPLETE_ID:
    case HTC_MSG_SETUP_COMPLETE_EX_ID:
        s->htc_setup_done = true;
        WLOG("HTC SETUP_COMPLETE! Scheduling WMI_SERVICE_READY_EVENT in 20ms");
        timer_mod(s->htc_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 20);
        break;
    default:
        break;
    }
}

static void htc_handle_rx(QcomWcn3990State *s, unsigned ce_id,
                          const uint8_t *buf, size_t len)
{
    uint8_t eid, flags;
    uint16_t plen;

    if (len < 8) {
        return;
    }
    eid = buf[0];
    flags = buf[1];
    plen = lduw_le_p(buf + 2);
    if (8 + plen > len) {
        plen = len - 8;
    }
    WLOG("HTC H2T CE%u eid=%u flags=0x%02x plen=%u (raw=%zu)",
         ce_id, eid, flags, plen, len);
    if (eid == 0) {
        htc_handle_ctrl(s, buf + 8, plen);
    } else if (eid == s->wmi_eid) {
        wmi_handle_cmd(s, buf + 8, plen);
    } else if (eid == s->htt_eid) {
        htt_handle_h2t(s, buf + 8, plen);
    }
}

static void ce_process_src(QcomWcn3990State *s, unsigned ce_id)
{
    WcnCeState *ce = &s->ce[ce_id];
    uint32_t nents = ce->sr_size & 0x0fff;
    uint8_t *reasm = NULL;
    size_t reasm_len = 0;

    if (!ce->sr_base || !nents) {
        return;
    }
    ce->sr_wr_idx %= nents;
    while (ce->sr_rd_idx != ce->sr_wr_idx) {
        uint8_t desc[16];
        uint64_t desc_addr = ce->sr_base + (uint64_t)ce->sr_rd_idx * 16;
        uint64_t raw0, buf_addr;
        uint16_t nbytes;
        bool gather;

        dma_read(s, desc_addr, desc, sizeof(desc));
        raw0 = ldq_le_p(desc + 0);
        buf_addr = raw0 & 0x1fffffffffULL;
        gather = (raw0 >> 63) & 1;
        nbytes = lduw_le_p(desc + 8);

        WLOG("CE%u H2T idx=%u buf=0x%" PRIx64 " nbytes=%u gather=%d",
             ce_id, ce->sr_rd_idx, buf_addr, nbytes, gather);

        if (buf_addr && nbytes > 0 && nbytes <= 8192) {
            reasm = g_realloc(reasm, reasm_len + nbytes);
            dma_read(s, buf_addr, reasm + reasm_len, nbytes);
            reasm_len += nbytes;
        }

        ce->sr_rd_idx = (ce->sr_rd_idx + 1) % nents;
        if (s->ce_index_base) {
            uint32_t le = cpu_to_le32(ce->sr_rd_idx);
            dma_write(s, s->ce_index_base + ce_id * 4, &le, 4);
        }

        if (!gather) {
            if (ce_id == 4 && reasm_len > nbytes) {
                s->last_ce4_pkt_iova = buf_addr;
            } else if (ce_id == 4) {
                s->last_ce4_pkt_iova = 0;
            }
            if (reasm && reasm_len > 0) {
                htc_handle_rx(s, ce_id, reasm, reasm_len);
            }
            g_free(reasm);
            reasm = NULL;
            reasm_len = 0;
        }
    }
    g_free(reasm);

    ce->host_is |= BIT(0);
    ce_update_irq(s, ce_id);
}

/* ---- QMI TLV helpers ---- */

typedef struct WlfwBuf {
    uint8_t data[512];
    size_t len;
} WlfwBuf;

static void wlfw_add_tlv(WlfwBuf *b, uint8_t type, const void *val,
                         uint16_t vlen)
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

static void wlfw_add_result(WlfwBuf *b, uint16_t res, uint16_t err)
{
    uint8_t v[4];

    stw_le_p(v + 0, res);
    stw_le_p(v + 2, err);
    wlfw_add_tlv(b, 0x02, v, 4);
}

static const uint8_t *wlfw_find_tlv(const uint8_t *tlvs, size_t len,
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

/* ---- QMI WLFW (0x45) Handler ---- */

static void wlfw_send_ind(QcomWcn3990State *s, uint32_t node, uint32_t port,
                          uint16_t mid, const uint8_t *tlvs, size_t len)
{
    WLOG("QMI IND mid=0x%04x -> %u:%u len=%zu", mid, node, port, len);
    qcom_modem_send_qmi(s->modem, QMI_WLFW_PORT, node, port, QMI_TYPE_IND,
                        ++s->ind_txn, mid, tlvs, len);
}

static void wlfw_qmi_handle(QcomModemState *modem, void *opaque,
                            uint32_t src_node, uint32_t src_port,
                            uint32_t service, uint16_t txn, uint16_t mid,
                            const uint8_t *tlvs, size_t tlv_len)
{
    QcomWcn3990State *s = opaque;
    WlfwBuf b = { .len = 0 };
    const uint8_t *v;
    uint16_t l;
    bool send_msa_ready = false;
    bool send_fw_ready = false;

    wlfw_add_result(&b, 0, 0);

    switch (mid) {
    case QMI_WLFW_IND_REGISTER_REQ: {
        uint32_t cid = 0;

        v = wlfw_find_tlv(tlvs, tlv_len, 0x15, &l);
        if (v && l >= 4) {
            cid = ldl_le_p(v);
        }
        WLOG("IND_REGISTER client_id=0x%08x from %u:%u", cid, src_node,
             src_port);
        if (cid == 0x4b4e454c) { /* "LENK" = icnss kernel driver */
            s->kern_node = src_node;
            s->kern_port = src_port;
            s->has_kern_client = true;
            s->fw_ready_sent = false;
        } else {
            s->daemon_node = src_node;
            s->daemon_port = src_port;
            s->has_daemon_client = true;
        }
        break;
    }
    case QMI_WLFW_MSA_INFO_REQ: {
        uint8_t mr[1 + 13] = { 0 };

        v = wlfw_find_tlv(tlvs, tlv_len, 0x01, &l);
        if (v && l >= 8) {
            s->msa_addr = ldq_le_p(v);
        }
        v = wlfw_find_tlv(tlvs, tlv_len, 0x02, &l);
        if (v && l >= 4) {
            s->msa_size = ldl_le_p(v);
        }
        WLOG("MSA_INFO addr=0x%" PRIx64 " size=0x%x", s->msa_addr, s->msa_size);
        mr[0] = 1;
        stq_le_p(mr + 1, s->msa_addr ? s->msa_addr : 0x8b500000ULL);
        stl_le_p(mr + 9, s->msa_size ? s->msa_size : 0x200000u);
        mr[13] = 0;
        wlfw_add_tlv(&b, 0x10, mr, sizeof(mr));
        break;
    }
    case QMI_WLFW_MSA_READY_REQ:
        WLOG("MSA_READY_REQ");
        send_msa_ready = true;
        break;
    case QMI_WLFW_CAP_REQ: {
        uint8_t chip[8] = { 0 };
        uint8_t board[4] = { 0 };
        uint8_t soc[4] = { 0 };
        static const char ts[] = "QEMU-WCN3990";
        uint8_t fwv[4 + 1 + sizeof(ts) - 1] = { 0 };

        WLOG("CAP_REQ");
        stl_le_p(chip + 0, 0x3020);
        stl_le_p(chip + 4, 0x0000);
        wlfw_add_tlv(&b, 0x10, chip, sizeof(chip));
        stl_le_p(board + 0, 0x0000);
        wlfw_add_tlv(&b, 0x11, board, sizeof(board));
        stl_le_p(soc + 0, 0x40050101);
        wlfw_add_tlv(&b, 0x12, soc, sizeof(soc));
        stl_le_p(fwv + 0, 0x01000000);
        fwv[4] = sizeof(ts) - 1;
        memcpy(fwv + 5, ts, sizeof(ts) - 1);
        wlfw_add_tlv(&b, 0x13, fwv, sizeof(fwv));
        break;
    }
    case QMI_WLFW_DYNAMIC_FEATURE_REQ:
        WLOG("DYNAMIC_FEATURE_MASK_REQ");
        send_fw_ready = true;
        break;
    case QMI_WLFW_WLAN_CFG_REQ:
        WLOG("WLAN_CFG_REQ len=%zu", tlv_len);
        break;
    case QMI_WLFW_WLAN_MODE_REQ: {
        v = wlfw_find_tlv(tlvs, tlv_len, 0x01, &l);
        if (v && l >= 4) {
            s->wlan_mode = ldl_le_p(v);
        }
        WLOG("WLAN_MODE_REQ mode=%u", s->wlan_mode);
        if (s->wlan_mode == 4 || s->wlan_mode == 0) {
            timer_del(s->htc_timer);
            s->htc_ready_sent = false;
            s->htc_setup_done = false;
            s->next_eid = 0;
            s->associated = false;
            memset(s->peers, 0, sizeof(s->peers));
            s->htt_rx_ring_base = 0;
            s->htt_rx_fw_idx_addr = 0;
            s->htt_rx_ring_size = 0;
            s->htt_rx_fw_idx = 0;
            if (s->wlan_mode == 4) {
                memset(s->ce, 0, sizeof(s->ce));
                s->ce_wrapper_ie = 0;
                s->ce_wrapper_is = 0;
                for (int i = 0; i < WCN3990_NUM_CE; i++) {
                    qemu_irq_lower(s->ce_irqs[i]);
                }
            }
        }
        break;
    }
    case QMI_WLFW_INI_REQ:
        WLOG("INI_REQ len=%zu", tlv_len);
        break;
    default:
        WLOG("WLFW unhandled mid=0x%04x len=%zu", mid, tlv_len);
        break;
    }

    qcom_modem_send_qmi(s->modem, QMI_WLFW_PORT, src_node, src_port,
                        QMI_TYPE_RESP, txn, mid, b.data, b.len);

    if (send_msa_ready && s->has_kern_client) {
        wlfw_send_ind(s, s->kern_node, s->kern_port, QMI_WLFW_MSA_READY_IND,
                      NULL, 0);
    }
    if (send_fw_ready && s->has_kern_client && !s->fw_ready_sent) {
        s->fw_ready_sent = true;
        wlfw_send_ind(s, s->kern_node, s->kern_port, QMI_WLFW_FW_READY_IND,
                      NULL, 0);
    }
}

/* ---- MMIO (0x18800000, 8 MiB) ---- */

static uint64_t wcn3990_read(void *opaque, hwaddr addr, unsigned size)
{
    QcomWcn3990State *s = opaque;
    uint32_t val = 0;

    if (addr == WCN3990_CE_WRAPPER_BASE) {
        WLOG("RD WRAPPER_IS -> 0x%x", s->ce_wrapper_is);
        return s->ce_wrapper_is;
    }
    if (addr == WCN3990_CE_WRAPPER_BASE + 4) {
        return (uint32_t)s->ce_index_base;
    }
    if (addr == WCN3990_CE_WRAPPER_BASE + 8) {
        return (uint32_t)(s->ce_index_base >> 32);
    }

    if (addr >= WCN3990_CE0_BASE &&
        addr < WCN3990_CE0_BASE + WCN3990_NUM_CE * WCN3990_CE_STRIDE) {
        unsigned id = (addr - WCN3990_CE0_BASE) / WCN3990_CE_STRIDE;
        hwaddr reg = (addr - WCN3990_CE0_BASE) % WCN3990_CE_STRIDE;
        WcnCeState *ce = &s->ce[id];

        switch (reg) {
        case CE_SR_BASE_ADDR_LO: val = (uint32_t)ce->sr_base; break;
        case CE_SR_BASE_ADDR_HI: val = (uint32_t)(ce->sr_base >> 32); break;
        case CE_SR_SIZE:         val = ce->sr_size; break;
        case CE_DR_BASE_ADDR_LO: val = (uint32_t)ce->dr_base; break;
        case CE_DR_BASE_ADDR_HI: val = (uint32_t)(ce->dr_base >> 32); break;
        case CE_DR_SIZE:         val = ce->dr_size; break;
        case CE_CTRL1:           val = ce->ctrl1; break;
        case CE_HOST_IE:         val = ce->host_ie; break;
        case CE_HOST_IS:         val = ce->host_is; break;
        case CE_MISC_IE:         val = ce->misc_ie; break;
        case CE_MISC_IS:         val = ce->misc_is; break;
        case CE_SR_WR_INDEX:     val = ce->sr_wr_idx; break;
        case CE_DR_WR_INDEX:     val = ce->dr_wr_idx; break;
        case CE_SR_RD_INDEX:     val = ce->sr_rd_idx; break;
        case CE_DR_RD_INDEX:     val = ce->dr_rd_idx; break;
        case CE_SR_WATER_MARK:   val = ce->sr_water_mark; break;
        case CE_DR_WATER_MARK:   val = ce->dr_water_mark; break;
        default:
            val = GPOINTER_TO_UINT(g_hash_table_lookup(s->regs,
                                   GUINT_TO_POINTER((uint32_t)addr)));
            break;
        }
        return val;
    }

    val = GPOINTER_TO_UINT(g_hash_table_lookup(s->regs,
                           GUINT_TO_POINTER((uint32_t)addr)));
    return val;
}

static void wcn3990_write(void *opaque, hwaddr addr, uint64_t val64,
                          unsigned size)
{
    QcomWcn3990State *s = opaque;
    uint32_t val = (uint32_t)val64;

    /* Shadow SR_WR_INDEX (0x032000 + ce*4) */
    if (addr >= WCN3990_SHADOW_SR_BASE &&
        addr < WCN3990_SHADOW_SR_BASE + WCN3990_NUM_CE * 4) {
        unsigned id = (addr - WCN3990_SHADOW_SR_BASE) / 4;

        /* war_ce_src_ring_write_idx_set tags CE4 writes with 0xceef0000 */
        s->ce[id].sr_wr_idx = val & 0x0fff;
        ce_process_src(s, id);
        return;
    }
    /* Shadow DR_WR_INDEX (0x032030 + ce*4) */
    if (addr >= WCN3990_SHADOW_DR_BASE &&
        addr < WCN3990_SHADOW_DR_BASE + WCN3990_NUM_CE * 4) {
        unsigned id = (addr - WCN3990_SHADOW_DR_BASE) / 4;

        s->ce[id].dr_wr_idx = val & 0x0fff;
        if (id == 1 && val == 2) {
            uint8_t d[32] = { 0 };
            dma_read(s, s->ce[1].dr_base, d, sizeof(d));
            WLOG("CE1 DR[0]: %016" PRIx64 " %08x %08x | DR[1]: %016" PRIx64 " %08x %08x",
                 ldq_le_p(d + 0), ldl_le_p(d + 8), ldl_le_p(d + 12),
                 ldq_le_p(d + 16), ldl_le_p(d + 24), ldl_le_p(d + 28));
        }
        if (id == 1 && !s->htc_ready_sent && (s->ce[1].host_ie & 1) &&
            val >= 511) {
            timer_mod(s->htc_timer,
                      qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 50);
        }
        return;
    }

    if (addr == WCN3990_CE_WRAPPER_BASE + 4) {
        s->ce_index_base = (s->ce_index_base & ~0xffffffffULL) | val;
        return;
    }
    if (addr == WCN3990_CE_WRAPPER_BASE + 8) {
        s->ce_index_base = (s->ce_index_base & 0xffffffffULL) |
                           ((uint64_t)val << 32);
        return;
    }

    if (addr >= WCN3990_CE0_BASE &&
        addr < WCN3990_CE0_BASE + WCN3990_NUM_CE * WCN3990_CE_STRIDE) {
        unsigned id = (addr - WCN3990_CE0_BASE) / WCN3990_CE_STRIDE;
        hwaddr reg = (addr - WCN3990_CE0_BASE) % WCN3990_CE_STRIDE;
        WcnCeState *ce = &s->ce[id];

        switch (reg) {
        case CE_SR_BASE_ADDR_LO:
            ce->sr_base = (ce->sr_base & ~0xffffffffULL) | val;
            break;
        case CE_SR_BASE_ADDR_HI:
            ce->sr_base = (ce->sr_base & 0xffffffffULL) |
                          ((uint64_t)val << 32);
            break;
        case CE_SR_SIZE:
            ce->sr_size = val;
            ce->sr_wr_idx = 0;
            ce->sr_rd_idx = 0;
            break;
        case CE_DR_BASE_ADDR_LO:
            ce->dr_base = (ce->dr_base & ~0xffffffffULL) | val;
            break;
        case CE_DR_BASE_ADDR_HI:
            ce->dr_base = (ce->dr_base & 0xffffffffULL) |
                          ((uint64_t)val << 32);
            break;
        case CE_DR_SIZE:
            ce->dr_size = val;
            ce->dr_wr_idx = 0;
            ce->dr_rd_idx = 0;
            break;
        case CE_CTRL1:
            ce->ctrl1 = val;
            break;
        case CE_HOST_IE:
            ce->host_ie = val;
            ce_update_irq(s, id);
            if ((id == 1 || id == 2) && !s->htc_ready_sent && (val & 1) &&
                s->ce[2].dr_wr_idx > 0 && (s->ce[2].host_ie & 1)) {
                timer_mod(s->htc_timer,
                          qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 10);
            }
            break;
        case CE_HOST_IS:
            ce->host_is &= ~val;
            ce_update_irq(s, id);
            break;
        case CE_MISC_IE:
            ce->misc_ie = val;
            break;
        case CE_MISC_IS:
            ce->misc_is &= ~val;
            break;
        case CE_SR_WR_INDEX:
            ce->sr_wr_idx = val & 0x0fff;
            ce_process_src(s, id);
            break;
        case CE_DR_WR_INDEX:
            ce->dr_wr_idx = val & 0x0fff;
            break;
        case CE_SR_WATER_MARK:
            ce->sr_water_mark = val;
            break;
        case CE_DR_WATER_MARK:
            ce->dr_water_mark = val;
            break;
        default:
            g_hash_table_insert(s->regs, GUINT_TO_POINTER((uint32_t)addr),
                                GUINT_TO_POINTER(val));
            break;
        }
        return;
    }

    g_hash_table_insert(s->regs, GUINT_TO_POINTER((uint32_t)addr),
                        GUINT_TO_POINTER(val));
}

static const MemoryRegionOps wcn3990_ops = {
    .read = wcn3990_read,
    .write = wcn3990_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

/* ---- NetClient (libslirp bridge -> HTT RX_IN_ORD_PADDR_IND) ---- */

static ssize_t wcn3990_nic_receive(NetClientState *nc, const uint8_t *buf,
                                   size_t size)
{
    QcomWcn3990State *s = qemu_get_nic_opaque(nc);
    uint32_t alloc_idx = 0;
    uint64_t paddr = 0;
    uint16_t peer_id = 1;
    uint8_t zero_desc[0x240] = { 0 };
    uint8_t ind[24] = { 0 };
    uint32_t pkt_off;

    if (!s->associated || !s->htt_rx_ring_base || !s->htt_rx_ring_size ||
        !s->htt_rx_fw_idx_addr || size < 14 || size > 1522) {
        return size;
    }

    for (int i = 0; i < 16; i++) {
        if (s->peers[i].used &&
            memcmp(s->peers[i].mac, VIRTUAL_AP_BSSID, 6) == 0) {
            peer_id = s->peers[i].peer_id;
            break;
        }
    }

    dma_read(s, s->htt_rx_fw_idx_addr, &alloc_idx, 4);
    alloc_idx = (le32_to_cpu(alloc_idx) & 0xffff) % s->htt_rx_ring_size;
    if (s->htt_rx_fw_idx == alloc_idx) {
        WLOG("HTT RX ring empty (idx=%u)", s->htt_rx_fw_idx);
        return size;
    }

    dma_read(s, s->htt_rx_ring_base + (uint64_t)s->htt_rx_fw_idx * 8,
             &paddr, 8);
    paddr = le64_to_cpu(paddr) & 0x1fffffffffULL;
    s->htt_rx_fw_idx = (s->htt_rx_fw_idx + 1) % s->htt_rx_ring_size;
    if (!paddr) {
        return size;
    }

    pkt_off = s->htt_rx_pkt_off ? s->htt_rx_pkt_off : 0x228;
    if (pkt_off > sizeof(zero_desc)) {
        pkt_off = 0x228;
    }
    dma_write(s, paddr, zero_desc, pkt_off);
    dma_write(s, paddr + pkt_off, buf, size);

    /* HTT_T2H_MSG_TYPE_RX_IN_ORD_PADDR_IND (0x11) */
    stl_le_p(ind + 0, ((uint32_t)peer_id << 16) | HTT_T2H_MSG_TYPE_RX_IN_ORD_IND);
    stl_le_p(ind + 4, 1u << 16); /* msdu_count = 1 */
    stl_le_p(ind + 8, (uint32_t)paddr);
    stl_le_p(ind + 12, 0xdead0000u | (uint32_t)((paddr >> 32) & 0x1f));
    stw_le_p(ind + 16, (uint16_t)size); /* msdu_len */
    stw_le_p(ind + 18, 0);

    WLOG("HTT DATA RX ethertype=0x%04x len=%zu peer=%u paddr=0x%" PRIx64,
         lduw_be_p(buf + 12), size, peer_id, paddr);
    htc_send_pkt(s, 1, s->htt_eid, ind, sizeof(ind), 0, 0);
    return size;
}

static NetClientInfo wcn3990_net_info = {
    .type = NET_CLIENT_DRIVER_NIC,
    .size = sizeof(NICState),
    .receive = wcn3990_nic_receive,
};

/* ---- QOM / SysBus boilerplate ---- */

static void wcn3990_reset_hold(Object *obj, ResetType type)
{
    QcomWcn3990State *s = QCOM_WCN3990(obj);

    timer_del(s->htc_timer);
    s->has_kern_client = false;
    s->has_daemon_client = false;
    s->msa_addr = 0;
    s->msa_size = 0;
    s->ind_txn = 0;
    s->fw_ready_sent = false;
    s->wlan_mode = 0;
    s->ce_index_base = 0;
    s->htc_ready_sent = false;
    s->htc_setup_done = false;
    s->next_eid = 0;
    s->wmi_eid = 0;
    s->htt_eid = 0;
    s->associated = false;
    memset(s->peers, 0, sizeof(s->peers));
    s->htt_rx_ring_base = 0;
    s->htt_rx_fw_idx_addr = 0;
    s->htt_rx_ring_size = 0;
    s->htt_rx_fw_idx = 0;
    memset(s->ce, 0, sizeof(s->ce));
    s->ce_wrapper_ie = 0;
    s->ce_wrapper_is = 0;
    if (s->regs) {
        g_hash_table_remove_all(s->regs);
    }
    for (int i = 0; i < WCN3990_NUM_CE; i++) {
        qemu_irq_lower(s->ce_irqs[i]);
    }
}

static void wcn3990_realize(DeviceState *dev, Error **errp)
{
    QcomWcn3990State *s = QCOM_WCN3990(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    if (!s->modem) {
        error_setg(errp, "%s: modem link is required", TYPE_QCOM_WCN3990);
        return;
    }
    s->regs = g_hash_table_new(g_direct_hash, g_direct_equal);
    s->htc_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, htc_timer_cb, s);
    memory_region_init_io(&s->iomem, OBJECT(dev), &wcn3990_ops, s,
                          TYPE_QCOM_WCN3990, WCN3990_MMIO_SIZE);
    sysbus_init_mmio(sbd, &s->iomem);
    for (int i = 0; i < WCN3990_NUM_CE; i++) {
        sysbus_init_irq(sbd, &s->ce_irqs[i]);
    }
    address_space_init(&s->dma_as,
                       s->dma_mr ? s->dma_mr : get_system_memory(),
                       TYPE_QCOM_WCN3990);

    qemu_macaddr_default_if_unset(&s->conf.macaddr);
    s->nic = qemu_new_nic(&wcn3990_net_info, &s->conf,
                          object_get_typename(OBJECT(dev)), dev->id,
                          &dev->mem_reentrancy_guard, s);
    qemu_format_nic_info_str(qemu_get_queue(s->nic), s->conf.macaddr.a);

    qcom_modem_register_service(s->modem, QMI_SVC_WLFW, 1, QMI_WLFW_PORT,
                                wlfw_qmi_handle, s);
}

static const Property wcn3990_properties[] = {
    DEFINE_PROP_LINK("modem", QcomWcn3990State, modem, TYPE_QCOM_MODEM,
                     QcomModemState *),
    DEFINE_PROP_LINK("dma", QcomWcn3990State, dma_mr, TYPE_MEMORY_REGION,
                     MemoryRegion *),
    DEFINE_NIC_PROPERTIES(QcomWcn3990State, conf),
};

static const VMStateDescription wcn3990_vmstate = {
    .name = TYPE_QCOM_WCN3990,
    .unmigratable = 1,
};

static void wcn3990_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    dc->realize = wcn3990_realize;
    dc->vmsd = &wcn3990_vmstate;
    rc->phases.hold = wcn3990_reset_hold;
    device_class_set_props(dc, wcn3990_properties);
}

static const TypeInfo wcn3990_info = {
    .name = TYPE_QCOM_WCN3990,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(QcomWcn3990State),
    .class_init = wcn3990_class_init,
};

static void wcn3990_register_types(void)
{
    type_register_static(&wcn3990_info);
}

type_init(wcn3990_register_types)

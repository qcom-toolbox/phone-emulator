/*
 * Virtual Qualcomm WCN3990 (SNOC / icnss) Wi-Fi device for Fairphone 4.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Emulates the QMI WLANFW (0x45) handshake with Linux's icnss driver and the
 * WCN3990 Copy Engine / HTC / WMI / HTT interfaces, exposing a single open
 * virtual Wi-Fi network ("Fairphone Wi-Fi") bridged to QEMU's user-mode NAT
 * (libslirp) netdev so unmodified Android shares the host's internet.
 */

#ifndef HW_NET_QCOM_WCN3990_H
#define HW_NET_QCOM_WCN3990_H

#include "hw/core/sysbus.h"
#include "hw/misc/qcom_modem.h"
#include "net/net.h"
#include "qemu/timer.h"
#include "qom/object.h"
#include "system/memory.h"

#define TYPE_QCOM_WCN3990 "qcom-wcn3990"
OBJECT_DECLARE_SIMPLE_TYPE(QcomWcn3990State, QCOM_WCN3990)

#define WCN3990_MMIO_SIZE   0x800000
#define WCN3990_NUM_CE      12

typedef struct WcnCeState {
    uint64_t sr_base;
    uint32_t sr_size;
    uint32_t sr_wr_idx;
    uint32_t sr_rd_idx;
    uint64_t dr_base;
    uint32_t dr_size;
    uint32_t dr_wr_idx;
    uint32_t dr_rd_idx;
    uint32_t ctrl1;
    uint32_t host_ie;
    uint32_t host_is;
    uint32_t misc_ie;
    uint32_t misc_is;
    uint32_t dmax;
    uint32_t sr_water_mark;
    uint32_t dr_water_mark;
} WcnCeState;

struct QcomWcn3990State {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    MemoryRegion *dma_mr;
    AddressSpace dma_as;
    qemu_irq ce_irqs[WCN3990_NUM_CE];

    QcomModemState *modem;
    NICState *nic;
    NICConf conf;

    /* QMI WLFW (0x45) state */
    uint32_t kern_node;
    uint32_t kern_port;
    bool has_kern_client;
    uint32_t daemon_node;
    uint32_t daemon_port;
    bool has_daemon_client;
    uint64_t msa_addr;
    uint32_t msa_size;
    uint16_t ind_txn;
    bool fw_ready_sent;
    uint32_t wlan_mode;

    /* Copy Engine state (12 engines at 0x240000 + ce*0x1000) */
    WcnCeState ce[WCN3990_NUM_CE];
    uint64_t ce_index_base;
    uint32_t ce_wrapper_ie;
    uint32_t ce_wrapper_is;

    /* HTC / WMI state */
    bool htc_ready_sent;
    bool htc_setup_done;
    uint8_t next_eid;
    uint8_t wmi_eid;
    uint8_t htt_eid;
    uint32_t wmi_abi_ver[6];
    QEMUTimer *htc_timer;

    /* Virtual STA / AP / Peer state */
    uint8_t sta_mac[6];
    uint16_t seq_num;
    bool associated;
    struct {
        bool used;
        uint8_t vdev_id;
        uint16_t peer_id;
        uint8_t mac[6];
    } peers[16];

    /* HTT RX ring & TX state */
    uint64_t htt_rx_ring_base;
    uint64_t htt_rx_fw_idx_addr;
    uint32_t htt_rx_ring_size;
    uint32_t htt_rx_fw_idx;
    uint32_t htt_rx_buf_size;
    uint32_t htt_rx_pkt_off;
    uint64_t last_ce4_pkt_iova;

    /* Generic scratch registers for unmodeled MMIO offsets */
    GHashTable *regs;
};

#endif

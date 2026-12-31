/*
 * Virtual Qualcomm SM7225 modem subsystem: SMEM, SMP2P, GLINK-SMEM, QRTR
 * and a minimal QMI responder (test IMEI, virtual USIM, and fake LTE cell).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_QCOM_MODEM_H
#define HW_MISC_QCOM_MODEM_H

#include "hw/core/sysbus.h"
#include "hw/misc/qcom_ipcc.h"
#include "qemu/timer.h"
#include "qom/object.h"

#define TYPE_QCOM_MODEM "qcom-modem"
OBJECT_DECLARE_SIMPLE_TYPE(QcomModemState, QCOM_MODEM)

#define QCOM_MODEM_MAX_CHANS    16
#define QCOM_MODEM_MAX_INTENTS  32
#define QCOM_MODEM_MAX_TXQ      512
#define QCOM_MODEM_MAX_SVCS     48
#define QCOM_MODEM_MAX_SUBS     16

typedef struct QcomQrtrPeer {
    uint32_t node;
    uint32_t port;
} QcomQrtrPeer;

typedef struct QcomModemState QcomModemState;

typedef void (*QcomQmiHandler)(QcomModemState *s, void *opaque,
                               uint32_t src_node, uint32_t src_port,
                               uint32_t service, uint16_t txn_id,
                               uint16_t msg_id, const uint8_t *tlvs,
                               size_t tlv_len);

typedef struct QcomGlinkIntent {
    uint32_t id;
    uint32_t size;
} QcomGlinkIntent;

typedef struct QcomGlinkChan {
    bool used;
    char name[32];
    uint16_t rcid;              /* Channel ID assigned by APPS */
    uint16_t lcid;              /* Channel ID assigned by MPSS */
    bool remote_open;
    bool local_open;
    QcomGlinkIntent intents[QCOM_MODEM_MAX_INTENTS];
    unsigned num_intents;
    QcomGlinkIntent known_intents[QCOM_MODEM_MAX_INTENTS];
    unsigned num_known;
    /* Reassembly buffer for multi-chunk RX from APPS */
    uint8_t *rx_buf;
    size_t rx_len;
    size_t rx_cap;
    uint32_t rx_liid;
} QcomGlinkChan;

typedef struct QcomTxQueued {
    uint16_t lcid;
    uint8_t *data;
    size_t len;
} QcomTxQueued;

typedef struct QcomQrtrService {
    uint32_t service;
    uint32_t instance;
    uint32_t port;
    QcomQmiHandler handler;
    void *opaque;
} QcomQrtrService;

struct QcomModemState {
    SysBusDevice parent_obj;

    QcomIpccState *ipcc;
    uint64_t smem_base;
    uint64_t smem_size;

    /* Resolved SMEM partition for APPS (0) <-> MPSS (1) */
    bool smem_ready;
    uint64_t part_addr;
    uint32_t part_size;

    /* Boot & SMP2P state */
    bool started;
    QEMUTimer *boot_timer;
    uint64_t smp2p_in_addr;     /* MPSS -> APPS (item 428) */
    uint64_t smp2p_out_addr;    /* APPS -> MPSS (item 435) */
    uint32_t smp2p_flags;
    uint32_t smp2p_slave_bits;

    /* GLINK-SMEM state */
    bool glink_ready;
    bool glink_version_sent;
    uint64_t desc_addr;         /* Item 478 (32 bytes) */
    uint64_t apps_tx_addr;      /* Item 479 (APPS -> MPSS FIFO) */
    uint32_t apps_tx_size;
    uint64_t apps_rx_addr;      /* Item 480 (MPSS -> APPS FIFO) */
    uint32_t apps_rx_size;
    QcomGlinkChan chans[QCOM_MODEM_MAX_CHANS];
    uint16_t next_lcid;
    QcomTxQueued txq[QCOM_MODEM_MAX_TXQ];
    unsigned txq_head;
    unsigned txq_tail;

    /* QRTR state */
    bool qrtr_hello_sent;
    uint16_t ipcrtr_lcid;
    QcomQrtrService svcs[QCOM_MODEM_MAX_SVCS];
    unsigned num_svcs;

    /* Virtual modem state */
    uint8_t op_mode;            /* 0 = ONLINE, 1 = LOW_POWER */
    uint16_t ind_txn;
    QcomQrtrPeer dms_subs[QCOM_MODEM_MAX_SUBS];
    unsigned num_dms_subs;
    QcomQrtrPeer nas_subs[QCOM_MODEM_MAX_SUBS];
    unsigned num_nas_subs;
};

/* Register an additional QRTR/QMI service on the virtual MPSS node */
void qcom_modem_register_service(QcomModemState *s, uint32_t service,
                                 uint32_t instance, uint32_t port,
                                 QcomQmiHandler handler, void *opaque);

/* Send a QMI response or indication back to a QRTR client */
void qcom_modem_send_qmi(QcomModemState *s, uint32_t src_port,
                         uint32_t dst_node, uint32_t dst_port,
                         uint8_t qmi_type, uint16_t txn_id,
                         uint16_t msg_id, const uint8_t *tlvs,
                         size_t tlv_len);

#endif

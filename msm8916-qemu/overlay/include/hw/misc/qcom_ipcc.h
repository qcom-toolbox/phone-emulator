/*
 * Qualcomm IPCC: signals between the processors of a chip
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_QCOM_IPCC_H
#define HW_MISC_QCOM_IPCC_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_QCOM_IPCC "qcom-ipcc"
OBJECT_DECLARE_SIMPLE_TYPE(QcomIpccState, QCOM_IPCC)

#define QCOM_IPCC_NUM_CLIENTS   16

/* Clients: include/dt-bindings/mailbox/qcom-ipcc.h in Linux */
#define QCOM_IPCC_AOP           0
#define QCOM_IPCC_MPSS          2
#define QCOM_IPCC_APPS          8

/* One interrupt for each client */
struct QcomIpccState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    qemu_irq irq[QCOM_IPCC_NUM_CLIENTS];
    uint32_t config[QCOM_IPCC_NUM_CLIENTS];
    /* By receiver and sender: a bit for each signal */
    uint32_t enabled[QCOM_IPCC_NUM_CLIENTS * QCOM_IPCC_NUM_CLIENTS];
    uint32_t pending[QCOM_IPCC_NUM_CLIENTS * QCOM_IPCC_NUM_CLIENTS];
};

void qcom_ipcc_enable(QcomIpccState *s, unsigned receiver, unsigned sender,
                      uint32_t mask);
void qcom_ipcc_send(QcomIpccState *s, unsigned sender, unsigned receiver,
                    unsigned signal);
uint32_t qcom_ipcc_take(QcomIpccState *s, unsigned receiver, unsigned sender);

#endif

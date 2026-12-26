/*
 * Qualcomm UARTDM v1.4 serial controller
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_CHAR_MSM_UARTDM_H
#define HW_CHAR_MSM_UARTDM_H

#include "chardev/char-fe.h"
#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_MSM_UARTDM "msm-uartdm"
OBJECT_DECLARE_SIMPLE_TYPE(MsmUartdmState, MSM_UARTDM)

#define MSM_UARTDM_MMIO_SIZE    0x200
#define MSM_UARTDM_RX_WORDS     64

struct MsmUartdmState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    CharFrontend chr;
    qemu_irq irq;
    QEMUTimer *stale_timer;

    /* Plain storage registers */
    uint32_t mr1;
    uint32_t mr2;
    uint32_t csr;
    uint32_t imr;
    uint32_t ipr;
    uint32_t tfwr;
    uint32_t rfwr;
    uint32_t hcr;
    uint32_t dmrx;
    uint32_t irda;
    uint32_t dmen;
    uint32_t badr;

    uint32_t isr_latched;       /* events cleared by a CR command */
    uint32_t tx_remaining;      /* characters left of NCF_TX */
    bool tx_enabled;
    bool rx_enabled;
    bool stale_enabled;

    /* Receive FIFO of 32-bit words, plus the word being packed */
    uint32_t rx_fifo[MSM_UARTDM_RX_WORDS];
    uint32_t rx_head;
    uint32_t rx_count;
    uint32_t pack_word;
    uint32_t pack_chars;
    uint32_t rx_total;          /* characters since transfer init */
    uint32_t rx_snap;           /* UARTDM_RX_TOTAL_SNAP */
};

#endif

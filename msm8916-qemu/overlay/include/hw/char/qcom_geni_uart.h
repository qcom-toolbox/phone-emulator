/*
 * Qualcomm GENI serial engine, programmed as a UART
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_CHAR_QCOM_GENI_UART_H
#define HW_CHAR_QCOM_GENI_UART_H

#include "chardev/char-fe.h"
#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_QCOM_GENI_UART "qcom-geni-uart"
OBJECT_DECLARE_SIMPLE_TYPE(QcomGeniUartState, QCOM_GENI_UART)

#define QCOM_GENI_UART_MMIO_SIZE    0x4000
#define QCOM_GENI_UART_FIFO_WORDS   16

struct QcomGeniUartState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    CharFrontend chr;
    qemu_irq irq;

    /* Registers that only keep what software writes, and those below */
    uint32_t regs[QCOM_GENI_UART_MMIO_SIZE / 4];
    uint32_t m_status;          /* latched events of the main sequencer */
    uint32_t s_status;          /* and of the secondary one */
    uint32_t tx_left;           /* bytes left of the running command */
    bool m_active;
    bool s_active;

    /* One burst of characters; the next is taken once this one is read */
    uint8_t rx[QCOM_GENI_UART_FIFO_WORDS * 4];
    uint32_t rx_pos;
    uint32_t rx_len;
};

#endif

/*
 * Registers of Qualcomm's GENI serial engine, whatever it is programmed for
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * From include/linux/soc/qcom/geni-se.h in Linux.
 */

#ifndef HW_MISC_QCOM_GENI_REGS_H
#define HW_MISC_QCOM_GENI_REGS_H

#include "hw/core/registerfields.h"

REG32(STATUS, 0x40)
    FIELD(STATUS, M_ACTIVE, 0, 1)
    FIELD(STATUS, S_ACTIVE, 12, 1)
REG32(FW_REVISION, 0x68)
    FIELD(FW_REVISION, PROTOCOL, 8, 8)
#define PROTOCOL_UART       2
#define PROTOCOL_I2C        3
REG32(DMA_MODE_EN, 0x258)
REG32(I2C_TX_TRANS_LEN, 0x26c)
REG32(TX_TRANS_LEN, 0x270)      /* Also what an I2C engine receives */
REG32(M_CMD0, 0x600)
    FIELD(M_CMD0, OPCODE, 27, 5)
REG32(M_CMD_CTRL, 0x604)
    FIELD(M_CMD_CTRL, ABORT, 1, 1)
    FIELD(M_CMD_CTRL, CANCEL, 2, 1)
REG32(M_IRQ_STATUS, 0x610)
REG32(M_IRQ_EN, 0x614)
REG32(M_IRQ_CLEAR, 0x618)
REG32(M_IRQ_EN_SET, 0x61c)
REG32(M_IRQ_EN_CLEAR, 0x620)
REG32(S_CMD0, 0x630)
REG32(S_CMD_CTRL, 0x634)
REG32(S_IRQ_STATUS, 0x640)
REG32(S_IRQ_EN, 0x644)
REG32(S_IRQ_CLEAR, 0x648)
REG32(S_IRQ_EN_SET, 0x64c)
REG32(S_IRQ_EN_CLEAR, 0x650)
REG32(TX_FIFO, 0x700)
#define TX_FIFO_LAST 0x73c
REG32(RX_FIFO, 0x780)
#define RX_FIFO_LAST 0x7bc
REG32(TX_FIFO_STATUS, 0x800)
REG32(RX_FIFO_STATUS, 0x804)
    FIELD(RX_FIFO_STATUS, WORDS, 0, 25)
    FIELD(RX_FIFO_STATUS, LAST_VALID, 28, 3)
    FIELD(RX_FIFO_STATUS, LAST, 31, 1)
REG32(TX_WATERMARK, 0x80c)
REG32(RX_WATERMARK, 0x810)
REG32(HW_PARAM_0, 0xe24)
REG32(HW_PARAM_1, 0xe28)
    FIELD(HW_PARAM, DEPTH, 16, 8)
    FIELD(HW_PARAM, WIDTH, 24, 6)

/* The engine's own DMA; the same registers for each direction */
#define GENI_DMA_TX         0xc30
#define GENI_DMA_RX         0xd30
#define GENI_DMA_PTR_LOW    0x00
#define GENI_DMA_PTR_HIGH   0x04
#define GENI_DMA_LEN        0x0c
#define GENI_DMA_IRQ_STATUS 0x10
#define GENI_DMA_IRQ_CLEAR  0x14
#define GENI_DMA_IRQ_EN     0x18
#define GENI_DMA_IRQ_EN_SET 0x1c
#define GENI_DMA_IRQ_EN_CLEAR 0x20
#define GENI_DMA_RESET      0x28
#define GENI_DMA_SIZE       0x30
#define GENI_DMA_DONE       BIT(0)
#define GENI_DMA_RESET_DONE BIT(3)

/* The same for both sequencers */
#define IRQ_CMD_DONE        BIT(0)
#define IRQ_ILLEGAL_CMD     BIT(2)
#define IRQ_CMD_CANCEL      BIT(4)
#define IRQ_CMD_ABORT       BIT(5)
#define IRQ_I2C_NACK        BIT(10)
#define IRQ_RX_WATERMARK    BIT(26)
#define IRQ_RX_LAST         BIT(27)
#define IRQ_TX_WATERMARK    BIT(30)

#endif

/*
 * Qualcomm GENI serial engine, programmed as a UART
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Register layout and behaviour derived from Linux
 * (include/linux/soc/qcom/geni-se.h, drivers/tty/serial/qcom_geni_serial.c).
 *
 * On hardware the engine runs a small program that an earlier boot stage
 * loads. Here it behaves as if the program for UARTs were always loaded.
 *
 * Known simplifications:
 *  - characters are transmitted instantly, so the TX FIFO is always empty;
 *  - a burst of received characters ends at once, not after a stale time;
 *  - DMA, flow control, parity, breaks and the baud rate are not implemented.
 */

#include "qemu/osdep.h"
#include "hw/char/qcom_geni_uart.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/core/registerfields.h"
#include "migration/vmstate.h"
#include "qemu/bitops.h"
#include "qemu/log.h"
#include "qemu/module.h"

REG32(STATUS, 0x40)
    FIELD(STATUS, M_ACTIVE, 0, 1)
    FIELD(STATUS, S_ACTIVE, 12, 1)
REG32(FW_REVISION, 0x68)
    FIELD(FW_REVISION, PROTOCOL, 8, 8)
#define PROTOCOL_UART 2
REG32(DMA_MODE_EN, 0x258)
REG32(TX_TRANS_LEN, 0x270)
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

/* The same for both sequencers */
#define IRQ_CMD_DONE        BIT(0)
#define IRQ_ILLEGAL_CMD     BIT(2)
#define IRQ_CMD_CANCEL      BIT(4)
#define IRQ_CMD_ABORT       BIT(5)
#define IRQ_RX_WATERMARK    BIT(26)
#define IRQ_RX_LAST         BIT(27)
#define IRQ_TX_WATERMARK    BIT(30)

#define UART_OPCODE_START   1

static uint32_t geni_rx_words(QcomGeniUartState *s)
{
    return DIV_ROUND_UP(s->rx_len - s->rx_pos, 4);
}

/* Latched events, and FIFO levels that come back until software acts */
static uint32_t geni_m_status(QcomGeniUartState *s)
{
    return s->m_status |
           (s->regs[R_TX_WATERMARK] ? IRQ_TX_WATERMARK : 0);
}

static uint32_t geni_s_status(QcomGeniUartState *s)
{
    uint32_t words = geni_rx_words(s);

    return s->s_status |
           (words && words >= s->regs[R_RX_WATERMARK] ? IRQ_RX_WATERMARK : 0);
}

static void geni_update_irq(QcomGeniUartState *s)
{
    qemu_set_irq(s->irq, (geni_m_status(s) & s->regs[R_M_IRQ_EN]) ||
                         (geni_s_status(s) & s->regs[R_S_IRQ_EN]));
}

static int geni_can_receive(void *opaque)
{
    QcomGeniUartState *s = opaque;

    return s->s_active && s->rx_pos == s->rx_len ? sizeof(s->rx) : 0;
}

static void geni_receive(void *opaque, const uint8_t *buf, int size)
{
    QcomGeniUartState *s = opaque;

    memset(s->rx, 0, sizeof(s->rx));
    memcpy(s->rx, buf, size);
    s->rx_pos = 0;
    s->rx_len = size;
    s->s_status |= IRQ_RX_LAST;
    geni_update_irq(s);
}

static uint32_t geni_read_fifo(QcomGeniUartState *s)
{
    uint32_t word;

    if (s->rx_pos == s->rx_len) {
        return 0;
    }
    word = ldl_le_p(s->rx + s->rx_pos);
    s->rx_pos = MIN(s->rx_pos + 4, s->rx_len);
    if (s->rx_pos == s->rx_len) {
        qemu_chr_fe_accept_input(&s->chr);
    }
    return word;
}

static void geni_write_fifo(QcomGeniUartState *s, uint32_t word)
{
    uint8_t buf[4];
    uint32_t len = MIN(s->tx_left, 4);

    if (!len) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "%s: data without a command to send it\n", __func__);
        return;
    }
    stl_le_p(buf, word);
    qemu_chr_fe_write_all(&s->chr, buf, len);
    s->tx_left -= len;
    if (!s->tx_left) {
        s->m_active = false;
        s->m_status |= IRQ_CMD_DONE;
    }
}

static void geni_main_command(QcomGeniUartState *s, uint32_t val)
{
    if (FIELD_EX32(val, M_CMD0, OPCODE) != UART_OPCODE_START) {
        qemu_log_mask(LOG_UNIMP, "%s: command 0x%x\n", __func__, val);
        s->m_status |= IRQ_ILLEGAL_CMD;
        return;
    }
    if (s->regs[R_DMA_MODE_EN]) {
        qemu_log_mask(LOG_UNIMP, "%s: DMA\n", __func__);
    }
    s->tx_left = s->regs[R_TX_TRANS_LEN];
    s->m_active = s->tx_left;
    if (!s->m_active) {
        s->m_status |= IRQ_CMD_DONE;
    }
}

static void geni_secondary_command(QcomGeniUartState *s, uint32_t val)
{
    if (FIELD_EX32(val, M_CMD0, OPCODE) != UART_OPCODE_START) {
        qemu_log_mask(LOG_UNIMP, "%s: command 0x%x\n", __func__, val);
        s->s_status |= IRQ_ILLEGAL_CMD;
        return;
    }
    s->s_active = true;
    qemu_chr_fe_accept_input(&s->chr);
}

static uint32_t geni_stop(bool *active, uint32_t val)
{
    uint32_t events = 0;

    if (FIELD_EX32(val, M_CMD_CTRL, CANCEL)) {
        events |= IRQ_CMD_CANCEL;
    }
    if (FIELD_EX32(val, M_CMD_CTRL, ABORT)) {
        events |= IRQ_CMD_ABORT;
    }
    if (events) {
        *active = false;
    }
    return events;
}

static uint64_t geni_read(void *opaque, hwaddr addr, unsigned size)
{
    QcomGeniUartState *s = opaque;
    uint32_t val, len;

    switch (addr) {
    case A_STATUS:
        val = FIELD_DP32(0, STATUS, M_ACTIVE, s->m_active);
        return FIELD_DP32(val, STATUS, S_ACTIVE, s->s_active);
    case A_FW_REVISION:
        return FIELD_DP32(0, FW_REVISION, PROTOCOL, PROTOCOL_UART);
    case A_M_IRQ_STATUS:
        return geni_m_status(s);
    case A_S_IRQ_STATUS:
        return geni_s_status(s);
    case A_RX_FIFO ... RX_FIFO_LAST:
        val = geni_read_fifo(s);
        geni_update_irq(s);
        return val;
    case A_TX_FIFO_STATUS:
        return 0;
    case A_RX_FIFO_STATUS:
        len = s->rx_len - s->rx_pos;
        val = FIELD_DP32(0, RX_FIFO_STATUS, WORDS, geni_rx_words(s));
        val = FIELD_DP32(val, RX_FIFO_STATUS, LAST_VALID, len % 4);
        return FIELD_DP32(val, RX_FIFO_STATUS, LAST, len > 0);
    case A_HW_PARAM_0:
    case A_HW_PARAM_1:
        val = FIELD_DP32(0, HW_PARAM, DEPTH, QCOM_GENI_UART_FIFO_WORDS);
        return FIELD_DP32(val, HW_PARAM, WIDTH, 32);
    default:
        return s->regs[addr / 4];
    }
}

static void geni_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    QcomGeniUartState *s = opaque;

    switch (addr) {
    case A_M_CMD0:
        geni_main_command(s, val);
        break;
    case A_M_CMD_CTRL:
        s->m_status |= geni_stop(&s->m_active, val);
        s->tx_left = s->m_active ? s->tx_left : 0;
        break;
    case A_M_IRQ_CLEAR:
        s->m_status &= ~val;
        break;
    case A_M_IRQ_EN_SET:
        s->regs[R_M_IRQ_EN] |= val;
        break;
    case A_M_IRQ_EN_CLEAR:
        s->regs[R_M_IRQ_EN] &= ~val;
        break;
    case A_S_CMD0:
        geni_secondary_command(s, val);
        break;
    case A_S_CMD_CTRL:
        s->s_status |= geni_stop(&s->s_active, val);
        break;
    case A_S_IRQ_CLEAR:
        s->s_status &= ~val;
        break;
    case A_S_IRQ_EN_SET:
        s->regs[R_S_IRQ_EN] |= val;
        break;
    case A_S_IRQ_EN_CLEAR:
        s->regs[R_S_IRQ_EN] &= ~val;
        break;
    case A_TX_FIFO ... TX_FIFO_LAST:
        geni_write_fifo(s, val);
        break;
    case A_STATUS:
    case A_FW_REVISION:
    case A_M_IRQ_STATUS:
    case A_S_IRQ_STATUS:
    case A_RX_FIFO ... RX_FIFO_LAST:
    case A_TX_FIFO_STATUS:
    case A_RX_FIFO_STATUS:
    case A_HW_PARAM_0:
    case A_HW_PARAM_1:
        qemu_log_mask(LOG_GUEST_ERROR, "%s: read-only register 0x%x\n",
                      __func__, (unsigned)addr);
        break;
    default:
        s->regs[addr / 4] = val;
        break;
    }
    geni_update_irq(s);
}

static const MemoryRegionOps geni_ops = {
    .read = geni_read,
    .write = geni_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void geni_reset(DeviceState *dev)
{
    QcomGeniUartState *s = QCOM_GENI_UART(dev);

    memset(s->regs, 0, sizeof(s->regs));
    memset(s->rx, 0, sizeof(s->rx));
    s->m_status = s->s_status = 0;
    s->m_active = s->s_active = false;
    s->tx_left = s->rx_pos = s->rx_len = 0;
}

static void geni_init(Object *obj)
{
    QcomGeniUartState *s = QCOM_GENI_UART(obj);

    memory_region_init_io(&s->iomem, obj, &geni_ops, s, TYPE_QCOM_GENI_UART,
                          QCOM_GENI_UART_MMIO_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

static void geni_realize(DeviceState *dev, Error **errp)
{
    QcomGeniUartState *s = QCOM_GENI_UART(dev);

    qemu_chr_fe_set_handlers(&s->chr, geni_can_receive, geni_receive, NULL,
                             NULL, s, NULL, true);
}

static int geni_post_load(void *opaque, int version_id)
{
    QcomGeniUartState *s = opaque;

    return s->rx_pos <= s->rx_len && s->rx_len <= sizeof(s->rx) ? 0 : -EINVAL;
}

static const VMStateDescription geni_vmstate = {
    .name = TYPE_QCOM_GENI_UART,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = geni_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, QcomGeniUartState,
                             QCOM_GENI_UART_MMIO_SIZE / 4),
        VMSTATE_UINT32(m_status, QcomGeniUartState),
        VMSTATE_UINT32(s_status, QcomGeniUartState),
        VMSTATE_UINT32(tx_left, QcomGeniUartState),
        VMSTATE_BOOL(m_active, QcomGeniUartState),
        VMSTATE_BOOL(s_active, QcomGeniUartState),
        VMSTATE_UINT8_ARRAY(rx, QcomGeniUartState,
                            QCOM_GENI_UART_FIFO_WORDS * 4),
        VMSTATE_UINT32(rx_pos, QcomGeniUartState),
        VMSTATE_UINT32(rx_len, QcomGeniUartState),
        VMSTATE_END_OF_LIST()
    },
};

static const Property geni_properties[] = {
    DEFINE_PROP_CHR("chardev", QcomGeniUartState, chr),
};

static void geni_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "Qualcomm GENI UART";
    dc->realize = geni_realize;
    dc->vmsd = &geni_vmstate;
    device_class_set_legacy_reset(dc, geni_reset);
    device_class_set_props(dc, geni_properties);
    set_bit(DEVICE_CATEGORY_INPUT, dc->categories);
}

static const TypeInfo geni_types[] = {
    {
        .name = TYPE_QCOM_GENI_UART,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(QcomGeniUartState),
        .instance_init = geni_init,
        .class_init = geni_class_init,
    },
};

DEFINE_TYPES(geni_types)

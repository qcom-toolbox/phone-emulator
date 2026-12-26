/*
 * Qualcomm UARTDM v1.4 serial controller
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Register layout and behaviour derived from the open source drivers in
 * Little Kernel (platform/msm_shared/uart_dm.c) and U-Boot
 * (drivers/serial/serial_msm.c).
 *
 * Known simplifications:
 *  - characters are transmitted instantly, so the TX FIFO is always empty;
 *  - the baud rate is not modelled; the RX stale timeout assumes 115200;
 *  - BAM/data mover DMA, IrDA, flow control, break and parity/framing errors
 *    are not implemented.
 */

#include "qemu/osdep.h"
#include "hw/char/msm_uartdm.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/core/registerfields.h"
#include "migration/vmstate.h"
#include "qemu/host-utils.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"

REG32(MR1, 0x00)
REG32(MR2, 0x04)
REG32(IPR, 0x18)
    FIELD(IPR, STALE_LSB, 0, 5)
REG32(TFWR, 0x1c)
REG32(RFWR, 0x20)
REG32(HCR, 0x24)
REG32(DMRX, 0x34)
REG32(DMEN, 0x3c)
    FIELD(DMEN, TX_SC, 4, 1)
    FIELD(DMEN, RX_SC, 5, 1)
REG32(NCF_TX, 0x40)
REG32(BADR, 0x44)
REG32(TXFS, 0x4c)
REG32(RXFS, 0x50)
    FIELD(RXFS, WORDS, 0, 7)
    FIELD(RXFS, PACK_CHARS, 7, 3)
REG32(CSR, 0xa0)
REG32(SR, 0xa4)
    FIELD(SR, RXRDY, 0, 1)
    FIELD(SR, RXFULL, 1, 1)
    FIELD(SR, TXRDY, 2, 1)
    FIELD(SR, TXEMT, 3, 1)
REG32(CR, 0xa8)
    FIELD(CR, RX_ENABLE, 0, 1)
    FIELD(CR, RX_DISABLE, 1, 1)
    FIELD(CR, TX_ENABLE, 2, 1)
    FIELD(CR, TX_DISABLE, 3, 1)
    FIELD(CR, CHAN_CMD, 4, 4)
    FIELD(CR, GENERAL_CMD, 8, 3)
    FIELD(CR, CHAN_CMD_MSB, 11, 1)
REG32(MISR, 0xac)
REG32(IMR, 0xb0)
REG32(ISR, 0xb4)
    FIELD(ISR, TXLEV, 0, 1)
    FIELD(ISR, RXSTALE, 3, 1)
    FIELD(ISR, RXLEV, 4, 1)
    FIELD(ISR, TX_READY, 7, 1)
REG32(IRDA, 0xb8)
REG32(RX_TOTAL_SNAP, 0xbc)
/* The Redmi 2's SBL1 reads the size of the FIFO memory here */
REG32(GENERICS, 0xdc)
    FIELD(GENERICS, LOG2_WORDS, 0, 4)
REG32(TF, 0x100)
#define TF_LAST 0x13c
REG32(RF, 0x140)
#define RF_LAST 0x17c

enum {
    CHAN_CMD_NULL = 0,
    CHAN_CMD_RESET_RX = 1,
    CHAN_CMD_RESET_TX = 2,
    CHAN_CMD_RESET_ERR = 3,
    CHAN_CMD_RESET_STALE = 8,
};

enum {
    GENERAL_CMD_NULL = 0,
    GENERAL_CMD_CR_PROT_EN = 1,
    GENERAL_CMD_CR_PROT_DIS = 2,
    GENERAL_CMD_RESET_TX_READY = 3,
    GENERAL_CMD_FORCE_STALE = 4,
    GENERAL_CMD_ENABLE_STALE = 5,
    GENERAL_CMD_DISABLE_STALE = 6,
};

static uint32_t uartdm_isr(MsmUartdmState *s)
{
    /* The TX FIFO is always empty, i.e. at or below any watermark */
    uint32_t isr = s->isr_latched | R_ISR_TXLEV_MASK;

    if (s->rx_count > s->rfwr) {
        isr |= R_ISR_RXLEV_MASK;
    }
    return isr;
}

static void uartdm_update_irq(MsmUartdmState *s)
{
    qemu_set_irq(s->irq, (uartdm_isr(s) & s->imr) != 0);
}

static void uartdm_rx_push_word(MsmUartdmState *s)
{
    uint32_t tail = (s->rx_head + s->rx_count) % MSM_UARTDM_RX_WORDS;

    assert(s->rx_count < MSM_UARTDM_RX_WORDS);
    s->rx_fifo[tail] = s->pack_word;
    s->rx_count++;
    s->pack_word = 0;
    s->pack_chars = 0;
}

static void uartdm_rx_stale(MsmUartdmState *s)
{
    timer_del(s->stale_timer);
    /* can_receive() guarantees room for the partially packed word */
    if (s->pack_chars) {
        uartdm_rx_push_word(s);
    }
    s->rx_snap = s->rx_total;
    s->isr_latched |= R_ISR_RXSTALE_MASK;
    uartdm_update_irq(s);
}

static void uartdm_stale_timeout(void *opaque)
{
    uartdm_rx_stale(opaque);
}

static void uartdm_arm_stale(MsmUartdmState *s)
{
    uint32_t chars = MAX(FIELD_EX32(s->ipr, IPR, STALE_LSB), 1);

    if (s->stale_enabled) {
        /* 10 bits per 8n1 character at 115200 baud */
        timer_mod(s->stale_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  chars * (NANOSECONDS_PER_SECOND * 10 / 115200));
    }
}

static int uartdm_can_receive(void *opaque)
{
    MsmUartdmState *s = opaque;

    if (!s->rx_enabled || s->rx_count >= MSM_UARTDM_RX_WORDS) {
        return 0;
    }
    if (FIELD_EX32(s->dmen, DMEN, RX_SC)) {
        return MSM_UARTDM_RX_WORDS - s->rx_count;
    }
    return (MSM_UARTDM_RX_WORDS - s->rx_count) * 4 - s->pack_chars;
}

static void uartdm_receive(void *opaque, const uint8_t *buf, int size)
{
    MsmUartdmState *s = opaque;
    int per_word = FIELD_EX32(s->dmen, DMEN, RX_SC) ? 1 : 4;

    for (int i = 0; i < size; i++) {
        s->pack_word |= (uint32_t)buf[i] << (s->pack_chars * 8);
        s->pack_chars++;
        s->rx_total++;
        if (s->pack_chars >= per_word) {
            uartdm_rx_push_word(s);
        }
        if (s->rx_total == s->dmrx) {
            s->rx_snap = s->rx_total;
        }
    }
    uartdm_arm_stale(s);
    uartdm_update_irq(s);
}

static uint32_t uartdm_rx_pop(MsmUartdmState *s)
{
    uint32_t word;

    if (!s->rx_count) {
        qemu_log_mask(LOG_GUEST_ERROR, "%s: RX FIFO is empty\n", __func__);
        return 0;
    }
    word = s->rx_fifo[s->rx_head];
    s->rx_head = (s->rx_head + 1) % MSM_UARTDM_RX_WORDS;
    s->rx_count--;
    uartdm_update_irq(s);
    qemu_chr_fe_accept_input(&s->chr);
    return word;
}

static void uartdm_tx_word(MsmUartdmState *s, uint32_t word)
{
    uint8_t buf[4];
    unsigned int len;

    if (!s->tx_enabled) {
        qemu_log_mask(LOG_GUEST_ERROR, "%s: transmitter is disabled\n",
                      __func__);
        return;
    }

    stl_le_p(buf, word);
    if (FIELD_EX32(s->dmen, DMEN, TX_SC)) {
        len = 1;
    } else {
        len = MIN(s->tx_remaining, 4);
        if (!len) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "%s: TF write beyond NCF_TX characters\n", __func__);
            return;
        }
        s->tx_remaining -= len;
        if (!s->tx_remaining) {
            s->isr_latched |= R_ISR_TX_READY_MASK;
        }
    }

    /*
     * XXX this blocks the whole thread. Rewrite to use
     * qemu_chr_fe_write and background I/O callbacks.
     */
    qemu_chr_fe_write_all(&s->chr, buf, len);
    uartdm_update_irq(s);
}

static void uartdm_reset_rx(MsmUartdmState *s)
{
    timer_del(s->stale_timer);
    s->rx_head = 0;
    s->rx_count = 0;
    s->pack_word = 0;
    s->pack_chars = 0;
    s->rx_total = 0;
    s->rx_snap = 0;
    s->isr_latched &= ~R_ISR_RXSTALE_MASK;
}

static void uartdm_command(MsmUartdmState *s, uint32_t value)
{
    uint32_t chan = FIELD_EX32(value, CR, CHAN_CMD) |
                    FIELD_EX32(value, CR, CHAN_CMD_MSB) << 4;
    uint32_t general = FIELD_EX32(value, CR, GENERAL_CMD);

    if (FIELD_EX32(value, CR, RX_DISABLE)) {
        s->rx_enabled = false;
    } else if (FIELD_EX32(value, CR, RX_ENABLE)) {
        s->rx_enabled = true;
    }
    if (FIELD_EX32(value, CR, TX_DISABLE)) {
        s->tx_enabled = false;
    } else if (FIELD_EX32(value, CR, TX_ENABLE)) {
        s->tx_enabled = true;
    }

    switch (chan) {
    case CHAN_CMD_NULL:
    case CHAN_CMD_RESET_ERR:
        break;
    case CHAN_CMD_RESET_RX:
        uartdm_reset_rx(s);
        break;
    case CHAN_CMD_RESET_TX:
        s->tx_remaining = 0;
        s->isr_latched &= ~R_ISR_TX_READY_MASK;
        break;
    case CHAN_CMD_RESET_STALE:
        s->isr_latched &= ~R_ISR_RXSTALE_MASK;
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "%s: channel command 0x%x\n", __func__, chan);
        break;
    }

    switch (general) {
    case GENERAL_CMD_NULL:
    case GENERAL_CMD_CR_PROT_EN:
    case GENERAL_CMD_CR_PROT_DIS:
        break;
    case GENERAL_CMD_RESET_TX_READY:
        s->isr_latched &= ~R_ISR_TX_READY_MASK;
        break;
    case GENERAL_CMD_FORCE_STALE:
        uartdm_rx_stale(s);
        break;
    case GENERAL_CMD_ENABLE_STALE:
        s->stale_enabled = true;
        if (s->pack_chars || s->rx_count) {
            uartdm_arm_stale(s);
        }
        break;
    case GENERAL_CMD_DISABLE_STALE:
        s->stale_enabled = false;
        timer_del(s->stale_timer);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "%s: general command 0x%x\n", __func__,
                      general);
        break;
    }

    uartdm_update_irq(s);
    qemu_chr_fe_accept_input(&s->chr);
}

static uint64_t uartdm_read(void *opaque, hwaddr addr, unsigned size)
{
    MsmUartdmState *s = opaque;
    uint32_t val = 0;

    switch (addr) {
    case A_MR1:
        return s->mr1;
    case A_MR2:
        return s->mr2;
    case A_IPR:
        return s->ipr;
    case A_TFWR:
        return s->tfwr;
    case A_RFWR:
        return s->rfwr;
    case A_HCR:
        return s->hcr;
    case A_DMRX:
        return s->dmrx;
    case A_DMEN:
        return s->dmen;
    case A_NCF_TX:
        return s->tx_remaining;
    case A_BADR:
        return s->badr;
    case A_TXFS:
        return 0;
    case A_RXFS:
        val = FIELD_DP32(val, RXFS, WORDS, s->rx_count);
        return FIELD_DP32(val, RXFS, PACK_CHARS, s->pack_chars);
    case A_CSR:
        return s->csr;
    case A_SR:
        val = R_SR_TXRDY_MASK | R_SR_TXEMT_MASK;
        val = FIELD_DP32(val, SR, RXRDY, s->rx_count > 0);
        return FIELD_DP32(val, SR, RXFULL, s->rx_count == MSM_UARTDM_RX_WORDS);
    case A_MISR:
        return uartdm_isr(s) & s->imr;
    case A_IMR:
        return s->imr;
    case A_ISR:
        return uartdm_isr(s);
    case A_IRDA:
        return s->irda;
    case A_RX_TOTAL_SNAP:
        return s->rx_snap;
    case A_GENERICS:
        return ctz32(MSM_UARTDM_RX_WORDS * 2);
    case A_RF ... RF_LAST:
        return uartdm_rx_pop(s);
    default:
        qemu_log_mask(LOG_UNIMP, "%s: unknown register 0x%" HWADDR_PRIx "\n",
                      __func__, addr);
        return 0;
    }
}

static void uartdm_write(void *opaque, hwaddr addr, uint64_t value,
                         unsigned size)
{
    MsmUartdmState *s = opaque;

    switch (addr) {
    case A_MR1:
        s->mr1 = value;
        break;
    case A_MR2:
        s->mr2 = value;
        break;
    case A_IPR:
        s->ipr = value;
        break;
    case A_TFWR:
        s->tfwr = value;
        break;
    case A_RFWR:
        s->rfwr = value;
        uartdm_update_irq(s);
        break;
    case A_HCR:
        s->hcr = value;
        break;
    case A_DMRX:
        /*
         * Starts a new receive transfer. Characters that software has not
         * read yet belong to the new transfer; they are counted as full words.
         */
        s->dmrx = value;
        s->rx_total = s->pack_chars +
                      s->rx_count * (FIELD_EX32(s->dmen, DMEN, RX_SC) ? 1 : 4);
        s->rx_snap = 0;
        break;
    case A_DMEN:
        s->dmen = value;
        break;
    case A_NCF_TX:
        s->tx_remaining = value;
        break;
    case A_BADR:
        s->badr = value;
        break;
    case A_CSR:
        s->csr = value;
        break;
    case A_CR:
        uartdm_command(s, value);
        break;
    case A_IMR:
        s->imr = value;
        uartdm_update_irq(s);
        break;
    case A_IRDA:
        s->irda = value;
        break;
    case A_TF ... TF_LAST:
        uartdm_tx_word(s, value);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "%s: unknown register 0x%" HWADDR_PRIx
                      " = 0x%" PRIx64 "\n", __func__, addr, value);
        break;
    }
}

static const MemoryRegionOps uartdm_ops = {
    .read = uartdm_read,
    .write = uartdm_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
    .impl = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static void uartdm_reset_hold(Object *obj, ResetType type)
{
    MsmUartdmState *s = MSM_UARTDM(obj);

    s->mr1 = 0;
    s->mr2 = 0;
    s->csr = 0;
    s->imr = 0;
    s->ipr = 0;
    s->tfwr = 0;
    s->rfwr = 0;
    s->hcr = 0;
    s->dmrx = 0;
    s->irda = 0;
    s->dmen = 0;
    /* Where the RX half of the FIFO memory starts, i.e. the TX FIFO size */
    s->badr = MSM_UARTDM_RX_WORDS;
    s->isr_latched = 0;
    s->tx_remaining = 0;
    s->tx_enabled = false;
    s->rx_enabled = false;
    s->stale_enabled = false;
    memset(s->rx_fifo, 0, sizeof(s->rx_fifo));
    uartdm_reset_rx(s);
    qemu_set_irq(s->irq, 0);
}

static void uartdm_realize(DeviceState *dev, Error **errp)
{
    MsmUartdmState *s = MSM_UARTDM(dev);

    s->stale_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, uartdm_stale_timeout, s);
    qemu_chr_fe_set_handlers(&s->chr, uartdm_can_receive, uartdm_receive,
                             NULL, NULL, s, NULL, true);
}

static void uartdm_init(Object *obj)
{
    MsmUartdmState *s = MSM_UARTDM(obj);

    memory_region_init_io(&s->iomem, obj, &uartdm_ops, s, TYPE_MSM_UARTDM,
                          MSM_UARTDM_MMIO_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

static const VMStateDescription vmstate_uartdm = {
    .name = TYPE_MSM_UARTDM,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_TIMER_PTR(stale_timer, MsmUartdmState),
        VMSTATE_UINT32(mr1, MsmUartdmState),
        VMSTATE_UINT32(mr2, MsmUartdmState),
        VMSTATE_UINT32(csr, MsmUartdmState),
        VMSTATE_UINT32(imr, MsmUartdmState),
        VMSTATE_UINT32(ipr, MsmUartdmState),
        VMSTATE_UINT32(tfwr, MsmUartdmState),
        VMSTATE_UINT32(rfwr, MsmUartdmState),
        VMSTATE_UINT32(hcr, MsmUartdmState),
        VMSTATE_UINT32(dmrx, MsmUartdmState),
        VMSTATE_UINT32(irda, MsmUartdmState),
        VMSTATE_UINT32(dmen, MsmUartdmState),
        VMSTATE_UINT32(badr, MsmUartdmState),
        VMSTATE_UINT32(isr_latched, MsmUartdmState),
        VMSTATE_UINT32(tx_remaining, MsmUartdmState),
        VMSTATE_BOOL(tx_enabled, MsmUartdmState),
        VMSTATE_BOOL(rx_enabled, MsmUartdmState),
        VMSTATE_BOOL(stale_enabled, MsmUartdmState),
        VMSTATE_UINT32_ARRAY(rx_fifo, MsmUartdmState, MSM_UARTDM_RX_WORDS),
        VMSTATE_UINT32(rx_head, MsmUartdmState),
        VMSTATE_UINT32(rx_count, MsmUartdmState),
        VMSTATE_UINT32(pack_word, MsmUartdmState),
        VMSTATE_UINT32(pack_chars, MsmUartdmState),
        VMSTATE_UINT32(rx_total, MsmUartdmState),
        VMSTATE_UINT32(rx_snap, MsmUartdmState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property uartdm_properties[] = {
    DEFINE_PROP_CHR("chardev", MsmUartdmState, chr),
};

static void uartdm_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->realize = uartdm_realize;
    dc->vmsd = &vmstate_uartdm;
    dc->desc = "Qualcomm UARTDM v1.4";
    rc->phases.hold = uartdm_reset_hold;
    device_class_set_props(dc, uartdm_properties);
    set_bit(DEVICE_CATEGORY_INPUT, dc->categories);
}

static const TypeInfo uartdm_types[] = {
    {
        .name = TYPE_MSM_UARTDM,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(MsmUartdmState),
        .instance_init = uartdm_init,
        .class_init = uartdm_class_init,
    },
};

DEFINE_TYPES(uartdm_types)

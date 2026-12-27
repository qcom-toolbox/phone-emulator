/*
 * Qualcomm GENI serial engine, programmed as an I2C controller
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Behaviour derived from Linux (drivers/i2c/busses/i2c-qcom-geni.c). Like
 * qcom_geni_uart.c, it behaves as if its program were always loaded. Bytes
 * take no time. The separate DMA controller "GPI" is not implemented: Linux
 * only uses it where the FIFO is not available.
 */

#include "qemu/osdep.h"
#include "hw/i2c/qcom_geni_i2c.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/misc/qcom_geni_regs.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "qemu/bitops.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "system/dma.h"

#define FIFO_WORDS          16

#define I2C_WRITE           1
#define I2C_READ            2
#define I2C_HOLD            BIT(2)
#define I2C_ADDRESS(cmd)    extract32(cmd, 9, 7)

enum { DMA_TX, DMA_RX };
static const hwaddr geni_dma_base[] = { GENI_DMA_TX, GENI_DMA_RX };

static uint32_t *geni_dma_reg(QcomGeniI2cState *s, int dir, hwaddr offset)
{
    return &s->regs[(geni_dma_base[dir] + offset) / 4];
}

static uint32_t geni_rx_words(QcomGeniI2cState *s)
{
    return s->active && s->receives && !s->regs[R_DMA_MODE_EN] ?
           MIN(DIV_ROUND_UP(s->left, 4), FIFO_WORDS) : 0;
}

/* Latched events, and FIFO levels that come back until software acts */
static uint32_t geni_status(QcomGeniI2cState *s)
{
    uint32_t val = s->m_status, words = geni_rx_words(s);

    if (s->active && !s->receives && s->regs[R_TX_WATERMARK]) {
        val |= IRQ_TX_WATERMARK;
    }
    if (words && words >= s->regs[R_RX_WATERMARK]) {
        val |= IRQ_RX_WATERMARK;
    }
    if (words && s->left <= FIFO_WORDS * 4) {
        val |= IRQ_RX_LAST;
    }
    return val;
}

static void geni_update_irq(QcomGeniI2cState *s)
{
    bool level = geni_status(s) & s->regs[R_M_IRQ_EN];

    for (int i = 0; i < ARRAY_SIZE(s->dma_status); i++) {
        level |= s->dma_status[i] & *geni_dma_reg(s, i, GENI_DMA_IRQ_EN);
    }
    qemu_set_irq(s->irq, level);
}

static void geni_finish(QcomGeniI2cState *s, uint32_t events)
{
    if (!s->held || events != IRQ_CMD_DONE) {
        i2c_end_transfer(s->bus);
        s->held = false;
    }
    s->active = false;
    s->left = 0;
    s->m_status |= events;
}

static void geni_send(QcomGeniI2cState *s, uint8_t byte)
{
    if (i2c_send(s->bus, byte)) {
        geni_finish(s, IRQ_I2C_NACK | IRQ_CMD_DONE);
    } else if (!--s->left) {
        geni_finish(s, IRQ_CMD_DONE);
    }
}

static uint8_t geni_receive(QcomGeniI2cState *s)
{
    uint8_t byte = i2c_recv(s->bus);

    if (!--s->left) {
        geni_finish(s, IRQ_CMD_DONE);
    }
    return byte;
}

/* Runs a command once software has also said where in memory the data is */
static void geni_run_dma(QcomGeniI2cState *s)
{
    int dir = s->receives ? DMA_RX : DMA_TX;
    uint32_t *len = geni_dma_reg(s, dir, GENI_DMA_LEN);
    dma_addr_t addr = *geni_dma_reg(s, dir, GENI_DMA_PTR_LOW) |
        (dma_addr_t)*geni_dma_reg(s, dir, GENI_DMA_PTR_HIGH) << 32;

    if (!s->active || !s->regs[R_DMA_MODE_EN] || !*len) {
        return;
    }
    for (uint32_t i = 0; i < *len && s->active; i++) {
        uint8_t byte = 0;

        if (s->receives) {
            byte = geni_receive(s);
            dma_memory_write(&s->dma_as, addr + i, &byte, 1,
                             MEMTXATTRS_UNSPECIFIED);
        } else {
            dma_memory_read(&s->dma_as, addr + i, &byte, 1,
                            MEMTXATTRS_UNSPECIFIED);
            geni_send(s, byte);
        }
    }
    *len = 0;
    s->dma_status[dir] |= GENI_DMA_DONE;
}

static void geni_command(QcomGeniI2cState *s, uint32_t val)
{
    uint32_t opcode = FIELD_EX32(val, M_CMD0, OPCODE);

    if (opcode != I2C_WRITE && opcode != I2C_READ) {
        qemu_log_mask(LOG_UNIMP, "%s: command 0x%x\n", TYPE_QCOM_GENI_I2C, val);
        s->m_status |= IRQ_ILLEGAL_CMD;
        return;
    }
    s->receives = opcode == I2C_READ;
    s->left = s->regs[s->receives ? R_TX_TRANS_LEN : R_I2C_TX_TRANS_LEN];
    s->active = true;
    s->held = val & I2C_HOLD;
    if (i2c_start_transfer(s->bus, I2C_ADDRESS(val), s->receives)) {
        geni_finish(s, IRQ_I2C_NACK | IRQ_CMD_DONE);
    } else if (!s->left) {
        geni_finish(s, IRQ_CMD_DONE);
    } else {
        geni_run_dma(s);
    }
}

static uint32_t geni_read_fifo(QcomGeniI2cState *s)
{
    uint32_t val = 0;

    for (int i = 0; i < 4 && geni_rx_words(s); i++) {
        val |= geni_receive(s) << (i * 8);
    }
    return val;
}

static void geni_write_fifo(QcomGeniI2cState *s, uint32_t val)
{
    for (int i = 0; i < 4 && s->active && !s->receives; i++) {
        geni_send(s, extract32(val, i * 8, 8));
    }
}

static uint64_t geni_read(void *opaque, hwaddr addr, unsigned size)
{
    QcomGeniI2cState *s = opaque;
    uint32_t val;

    switch (addr) {
    case A_STATUS:
        return FIELD_DP32(0, STATUS, M_ACTIVE, s->active);
    case A_FW_REVISION:
        return FIELD_DP32(0, FW_REVISION, PROTOCOL, PROTOCOL_I2C);
    case A_M_IRQ_STATUS:
        return geni_status(s);
    case A_RX_FIFO ... RX_FIFO_LAST:
        val = geni_read_fifo(s);
        geni_update_irq(s);
        return val;
    case A_TX_FIFO_STATUS:
        return 0;
    case A_RX_FIFO_STATUS:
        val = FIELD_DP32(0, RX_FIFO_STATUS, WORDS, geni_rx_words(s));
        if (geni_rx_words(s) && s->left <= FIFO_WORDS * 4) {
            val = FIELD_DP32(val, RX_FIFO_STATUS, LAST_VALID, s->left % 4);
            val = FIELD_DP32(val, RX_FIFO_STATUS, LAST, 1);
        }
        return val;
    case A_HW_PARAM_0:
    case A_HW_PARAM_1:
        val = FIELD_DP32(0, HW_PARAM, DEPTH, FIFO_WORDS);
        return FIELD_DP32(val, HW_PARAM, WIDTH, 32);
    }
    for (int i = 0; i < ARRAY_SIZE(geni_dma_base); i++) {
        if (addr == geni_dma_base[i] + GENI_DMA_IRQ_STATUS) {
            return s->dma_status[i];
        }
    }
    return s->regs[addr / 4];
}

static bool geni_write_dma(QcomGeniI2cState *s, hwaddr addr, uint32_t val)
{
    for (int i = 0; i < ARRAY_SIZE(geni_dma_base); i++) {
        if (addr < geni_dma_base[i] ||
            addr >= geni_dma_base[i] + GENI_DMA_SIZE) {
            continue;
        }
        switch (addr - geni_dma_base[i]) {
        case GENI_DMA_LEN:
            s->regs[addr / 4] = val;
            if (i == (s->receives ? DMA_RX : DMA_TX)) {
                geni_run_dma(s);
            }
            return true;
        case GENI_DMA_IRQ_CLEAR:
            s->dma_status[i] &= ~val;
            return true;
        case GENI_DMA_IRQ_EN_SET:
            *geni_dma_reg(s, i, GENI_DMA_IRQ_EN) |= val;
            return true;
        case GENI_DMA_IRQ_EN_CLEAR:
            *geni_dma_reg(s, i, GENI_DMA_IRQ_EN) &= ~val;
            return true;
        case GENI_DMA_RESET:
            if (val & 1) {
                *geni_dma_reg(s, i, GENI_DMA_LEN) = 0;
                s->dma_status[i] |= GENI_DMA_RESET_DONE;
            }
            return true;
        }
    }
    return false;
}

static void geni_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    QcomGeniI2cState *s = opaque;
    uint32_t events = 0;

    switch (addr) {
    case A_M_CMD0:
        geni_command(s, val);
        break;
    case A_M_CMD_CTRL:
        events |= FIELD_EX32(val, M_CMD_CTRL, CANCEL) ? IRQ_CMD_CANCEL : 0;
        events |= FIELD_EX32(val, M_CMD_CTRL, ABORT) ? IRQ_CMD_ABORT : 0;
        if (events) {
            geni_finish(s, events);
        }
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
    case A_TX_FIFO ... TX_FIFO_LAST:
        geni_write_fifo(s, val);
        break;
    default:
        if (!geni_write_dma(s, addr, val)) {
            s->regs[addr / 4] = val;
        }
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

static void geni_reset_hold(Object *obj, ResetType type)
{
    QcomGeniI2cState *s = QCOM_GENI_I2C(obj);

    memset(s->regs, 0, sizeof(s->regs));
    memset(s->dma_status, 0, sizeof(s->dma_status));
    s->m_status = s->left = 0;
    s->active = s->receives = s->held = false;
}

static void geni_realize(DeviceState *dev, Error **errp)
{
    QcomGeniI2cState *s = QCOM_GENI_I2C(dev);

    if (!s->dma) {
        error_setg(errp, "%s: no memory", TYPE_QCOM_GENI_I2C);
        return;
    }
    address_space_init(&s->dma_as, s->dma, "qcom-geni-i2c-dma");
}

static void geni_init(Object *obj)
{
    QcomGeniI2cState *s = QCOM_GENI_I2C(obj);

    memory_region_init_io(&s->iomem, obj, &geni_ops, s, TYPE_QCOM_GENI_I2C,
                          QCOM_GENI_I2C_MMIO_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    s->bus = i2c_init_bus(DEVICE(obj), "i2c");
}

static const Property geni_properties[] = {
    DEFINE_PROP_LINK("dma", QcomGeniI2cState, dma, TYPE_MEMORY_REGION,
                     MemoryRegion *),
};

static const VMStateDescription geni_vmstate = {
    .name = TYPE_QCOM_GENI_I2C,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, QcomGeniI2cState,
                             QCOM_GENI_I2C_MMIO_SIZE / 4),
        VMSTATE_UINT32(m_status, QcomGeniI2cState),
        VMSTATE_UINT32_ARRAY(dma_status, QcomGeniI2cState, 2),
        VMSTATE_UINT32(left, QcomGeniI2cState),
        VMSTATE_BOOL(active, QcomGeniI2cState),
        VMSTATE_BOOL(receives, QcomGeniI2cState),
        VMSTATE_BOOL(held, QcomGeniI2cState),
        VMSTATE_END_OF_LIST()
    },
};

static void geni_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "Qualcomm GENI I2C controller";
    dc->realize = geni_realize;
    dc->vmsd = &geni_vmstate;
    dc->user_creatable = false;
    device_class_set_props(dc, geni_properties);
    RESETTABLE_CLASS(klass)->phases.hold = geni_reset_hold;
}

static const TypeInfo geni_types[] = {
    {
        .name = TYPE_QCOM_GENI_I2C,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(QcomGeniI2cState),
        .instance_init = geni_init,
        .class_init = geni_class_init,
    },
};

DEFINE_TYPES(geni_types)

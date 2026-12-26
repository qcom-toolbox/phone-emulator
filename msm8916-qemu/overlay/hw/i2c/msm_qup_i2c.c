/*
 * Qualcomm Universal Peripheral (QUP) v2, I2C mode
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The guest writes a stream of tags (start, write n bytes, read n bytes...)
 * with the data in between, through a FIFO or through the BAM. Transfers
 * complete at once. Only version 2 tags are supported, and not SPI.
 *
 * Registers and tags from the mainline Linux driver
 * (drivers/i2c/busses/i2c-qup.c).
 */

#include "qemu/osdep.h"
#include "hw/i2c/msm_qup_i2c.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "qemu/bitops.h"
#include "qemu/log.h"
#include "qemu/module.h"

#define QUP_CONFIG              0x000
#define CONFIG_NO_OUTPUT        BIT(6)
#define CONFIG_NO_INPUT         BIT(7)
#define QUP_STATE               0x004
#define STATE_MASK              3
#define STATE_RESET             0
#define STATE_RUN               1
#define STATE_CLEAR             2
#define STATE_VALID             BIT(2)
#define STATE_I2C_MAST_GEN      BIT(4)
#define QUP_IO_MODES            0x008
/* 16 byte blocks and 64 byte FIFOs in both directions */
#define IO_MODES_SIZES          0x0a5
#define IO_MODES_OUTPUT(v)      extract32(v, 10, 2)
#define IO_MODES_INPUT(v)       extract32(v, 12, 2)
#define IO_MODE_BLOCK           1
#define IO_MODE_BAM             3
#define QUP_SW_RESET            0x00c
#define QUP_OPERATIONAL         0x018
#define OP_IN_NOT_EMPTY         BIT(5)
#define OP_OUT_SERVICE          BIT(8)
#define OP_IN_SERVICE           BIT(9)
#define OP_MX_OUTPUT_DONE       BIT(10)
#define OP_MX_INPUT_DONE        BIT(11)
#define OP_OUT_BLOCK_WRITE      BIT(12)
#define OP_IN_BLOCK_READ        BIT(13)
#define QUP_OPERATIONAL_MASK    0x028
#define QUP_HW_VERSION          0x030
#define HW_VERSION              0x20020001
#define QUP_MX_OUTPUT_CNT       0x100
#define QUP_OUT_FIFO            0x110
#define QUP_MX_WRITE_CNT        0x150
#define QUP_MX_INPUT_CNT        0x200
#define QUP_MX_READ_CNT         0x208
#define QUP_IN_FIFO             0x218
#define FIFO_WINDOW             0x40
#define QUP_I2C_STATUS          0x404
#define I2C_STATUS_NACK         BIT(3)
#define I2C_STATUS_ERRORS       0xfc

#define TAG_NONE                0
#define TAG_START               0x81
#define TAG_WRITE               0x82
#define TAG_WRITE_STOP          0x83
#define TAG_READ                0x85
#define TAG_READ_NACK           0x86
#define TAG_READ_STOP           0x87
#define TAG_INPUT_EOT           0x93
#define TAG_FLUSH_STOP          0x96

#define BLOCK_SIZE              16
#define BUFFER_SIZE             (64 * 1024)

static bool qup_running(MsmQupI2cState *s)
{
    return s->state == STATE_RUN;
}

static void qup_update_irq(MsmQupI2cState *s)
{
    uint32_t op = s->operational & (OP_OUT_SERVICE | OP_IN_SERVICE) &
                  ~s->regs[QUP_OPERATIONAL_MASK / 4];

    qemu_set_irq(s->irq, op || (s->i2c_status & I2C_STATUS_ERRORS));
}

static void qup_push(MsmQupI2cState *s, uint8_t byte)
{
    if (!fifo8_is_full(&s->in)) {
        fifo8_push(&s->in, byte);
    }
}

static void qup_nack(MsmQupI2cState *s)
{
    s->nacked = true;
    s->i2c_status |= I2C_STATUS_NACK;
    i2c_end_transfer(s->bus);
}

/* One byte of the stream of tags and data */
static void qup_consume(MsmQupI2cState *s, uint8_t byte)
{
    if (s->nacked) {
        return;             /* The rest is flushed */
    }
    if (s->left) {
        if (i2c_send(s->bus, byte)) {
            qup_nack(s);
            return;
        }
        if (--s->left == 0) {
            if (s->tag == TAG_WRITE_STOP) {
                i2c_end_transfer(s->bus);
            }
            s->tag = TAG_NONE;
        }
        return;
    }
    switch (s->tag) {
    case TAG_NONE:
        switch (byte) {
        case TAG_INPUT_EOT:
            qup_push(s, byte);
            break;
        case TAG_FLUSH_STOP:
            qup_push(s, byte);
            s->eot = true;
            break;
        default:
            s->tag = byte;
            break;
        }
        break;
    case TAG_START:
        s->tag = TAG_NONE;
        if (i2c_start_transfer(s->bus, byte >> 1, byte & 1)) {
            qup_nack(s);
        }
        break;
    case TAG_WRITE:
    case TAG_WRITE_STOP:
        s->left = byte ? byte : 256;
        break;
    case TAG_READ:
    case TAG_READ_NACK:
    case TAG_READ_STOP:
        qup_push(s, s->tag);
        qup_push(s, byte);
        for (unsigned n = byte ? byte : 256; n; n--) {
            qup_push(s, i2c_recv(s->bus));
        }
        if (s->tag != TAG_READ) {
            i2c_nack(s->bus);
        }
        if (s->tag == TAG_READ_STOP) {
            i2c_end_transfer(s->bus);
        }
        s->tag = TAG_NONE;
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "%s: unknown tag 0x%02x\n",
                      TYPE_MSM_QUP_I2C, s->tag);
        s->tag = TAG_NONE;
        break;
    }
}

/* Tell the guest that input is waiting; it takes blocks or all at once */
static void qup_input_ready(MsmQupI2cState *s)
{
    uint32_t mode = IO_MODES_INPUT(s->regs[QUP_IO_MODES / 4]);

    if (mode == IO_MODE_BAM || fifo8_is_empty(&s->in)) {
        return;
    }
    s->in_block = 0;
    s->operational |= OP_IN_SERVICE | OP_MX_INPUT_DONE;
    if (mode == IO_MODE_BLOCK) {
        s->operational |= OP_IN_BLOCK_READ;
    }
}

/* Take what the guest put in the output FIFO */
static void qup_run_fifo(MsmQupI2cState *s)
{
    uint32_t mode = IO_MODES_OUTPUT(s->regs[QUP_IO_MODES / 4]);
    uint32_t reg = mode == IO_MODE_BLOCK ? QUP_MX_OUTPUT_CNT :
                                           QUP_MX_WRITE_CNT;
    uint32_t *count = &s->regs[reg / 4];

    if (!qup_running(s) || mode == IO_MODE_BAM ||
        (s->regs[QUP_CONFIG / 4] & CONFIG_NO_OUTPUT)) {
        return;
    }
    if (!*count) {
        return;
    }
    while (*count && !fifo8_is_empty(&s->out)) {
        qup_consume(s, fifo8_pop(&s->out));
        --*count;
    }
    if (*count && !s->nacked) {
        s->operational |= OP_OUT_SERVICE;
        if (mode == IO_MODE_BLOCK) {
            s->operational |= OP_OUT_BLOCK_WRITE;
        }
    } else {
        *count = 0;
        fifo8_reset(&s->out);       /* Padding of the last word */
        s->operational |= OP_OUT_SERVICE | OP_MX_OUTPUT_DONE;
        qup_input_ready(s);
    }
}

static bool qup_bam_write(void *opaque, unsigned pipe, const uint8_t *buf,
                          uint32_t len, uint8_t flags)
{
    MsmQupI2cState *s = opaque;

    if (!qup_running(s)) {
        return false;
    }
    for (uint32_t i = 0; i < len; i++) {
        qup_consume(s, buf[i]);
    }
    qup_update_irq(s);
    return true;
}

static int qup_bam_read(void *opaque, unsigned pipe, uint8_t *buf,
                        uint32_t len, bool *eot)
{
    MsmQupI2cState *s = opaque;
    uint32_t used = fifo8_num_used(&s->in);

    if (!qup_running(s) || !used || (used < len && !s->eot)) {
        return -1;
    }
    len = MIN(len, used);
    fifo8_pop_buf(&s->in, buf, len);
    if (s->eot && fifo8_is_empty(&s->in)) {
        s->eot = false;
        *eot = true;
    }
    return len;
}

static const QcomBamClient qup_bam_client = {
    .write = qup_bam_write,
    .read = qup_bam_read,
};

static void qup_stop(MsmQupI2cState *s)
{
    if (i2c_bus_busy(s->bus)) {
        i2c_end_transfer(s->bus);
    }
    s->state = STATE_RESET;
    s->operational = 0;
    s->tag = TAG_NONE;
    s->left = 0;
    s->nacked = false;
    s->eot = false;
    s->in_block = 0;
    fifo8_reset(&s->in);
    fifo8_reset(&s->out);
}

static uint32_t qup_pop_word(MsmQupI2cState *s)
{
    uint32_t value = 0;

    for (int i = 0; i < 4 && !fifo8_is_empty(&s->in); i++) {
        value |= fifo8_pop(&s->in) << i * 8;
    }
    s->in_block += 4;
    if (s->in_block >= BLOCK_SIZE) {
        qup_input_ready(s);
    }
    qup_update_irq(s);
    return value;
}

static uint64_t qup_read(void *opaque, hwaddr addr, unsigned size)
{
    MsmQupI2cState *s = opaque;

    switch (addr) {
    case QUP_STATE:
        return s->state | STATE_VALID | STATE_I2C_MAST_GEN;
    case QUP_IO_MODES:
        return (s->regs[addr / 4] & ~0x3ff) | IO_MODES_SIZES;
    case QUP_OPERATIONAL:
        return s->operational |
               (fifo8_is_empty(&s->in) ? 0 : OP_IN_NOT_EMPTY);
    case QUP_HW_VERSION:
        return HW_VERSION;
    case QUP_IN_FIFO ... QUP_IN_FIFO + FIFO_WINDOW - 1:
        return qup_pop_word(s);
    case QUP_I2C_STATUS:
        return s->i2c_status;
    }
    return addr / 4 < MSM_QUP_NUM_REGS ? s->regs[addr / 4] : 0;
}

static void qup_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    MsmQupI2cState *s = opaque;

    switch (addr) {
    case QUP_STATE:
        value &= STATE_MASK;
        if (value == STATE_RESET || value == STATE_CLEAR) {
            qup_stop(s);
        } else {
            s->state = value;
            qup_run_fifo(s);
            if (qup_running(s)) {
                qcom_bam_kick(s->bam);
            }
        }
        break;
    case QUP_SW_RESET:
        qup_stop(s);
        s->i2c_status = 0;
        memset(s->regs, 0, sizeof(s->regs));
        break;
    case QUP_OPERATIONAL:
        s->operational &= ~value;
        break;
    case QUP_OUT_FIFO ... QUP_OUT_FIFO + FIFO_WINDOW - 1:
        for (int i = 0; i < 4 && !fifo8_is_full(&s->out); i++) {
            fifo8_push(&s->out, value >> i * 8);
        }
        qup_run_fifo(s);
        break;
    case QUP_I2C_STATUS:
        s->i2c_status = 0;
        break;
    default:
        if (addr / 4 < MSM_QUP_NUM_REGS) {
            s->regs[addr / 4] = value;
        }
        break;
    }
    qup_update_irq(s);
}

static const MemoryRegionOps qup_ops = {
    .read = qup_read,
    .write = qup_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static void qup_reset_hold(Object *obj, ResetType type)
{
    MsmQupI2cState *s = MSM_QUP_I2C(obj);

    qup_stop(s);
    s->i2c_status = 0;
    memset(s->regs, 0, sizeof(s->regs));
    qup_update_irq(s);
}

static void qup_init(Object *obj)
{
    MsmQupI2cState *s = MSM_QUP_I2C(obj);

    memory_region_init_io(&s->iomem, obj, &qup_ops, s, TYPE_MSM_QUP_I2C,
                          0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    s->bus = i2c_init_bus(DEVICE(obj), "i2c");
    fifo8_create(&s->in, BUFFER_SIZE);
    fifo8_create(&s->out, BUFFER_SIZE);
}

static void qup_finalize(Object *obj)
{
    MsmQupI2cState *s = MSM_QUP_I2C(obj);

    fifo8_destroy(&s->in);
    fifo8_destroy(&s->out);
}

static void qup_realize(DeviceState *dev, Error **errp)
{
    MsmQupI2cState *s = MSM_QUP_I2C(dev);

    if (!s->bam) {
        error_setg(errp, "%s: the 'bam' link is not set", TYPE_MSM_QUP_I2C);
        return;
    }
    if (s->first_pipe + 2 > QCOM_BAM_MAX_PIPES) {
        error_setg(errp, "%s: no such pipe", TYPE_MSM_QUP_I2C);
        return;
    }
    qcom_bam_set_pipe_client(s->bam, s->first_pipe, 2, &qup_bam_client, s);
}

static const Property qup_properties[] = {
    DEFINE_PROP_LINK("bam", MsmQupI2cState, bam, TYPE_QCOM_BAM,
                     QcomBamState *),
    /* Output; input is the next one */
    DEFINE_PROP_UINT32("first-pipe", MsmQupI2cState, first_pipe, 0),
};

static const VMStateDescription vmstate_qup = {
    .name = TYPE_MSM_QUP_I2C,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, MsmQupI2cState, MSM_QUP_NUM_REGS),
        VMSTATE_UINT32(state, MsmQupI2cState),
        VMSTATE_UINT32(operational, MsmQupI2cState),
        VMSTATE_UINT32(i2c_status, MsmQupI2cState),
        VMSTATE_FIFO8(out, MsmQupI2cState),
        VMSTATE_FIFO8(in, MsmQupI2cState),
        VMSTATE_UINT32(in_block, MsmQupI2cState),
        VMSTATE_UINT8(tag, MsmQupI2cState),
        VMSTATE_UINT32(left, MsmQupI2cState),
        VMSTATE_BOOL(nacked, MsmQupI2cState),
        VMSTATE_BOOL(eot, MsmQupI2cState),
        VMSTATE_END_OF_LIST()
    }
};

static void qup_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->desc = "Qualcomm QUP I2C controller";
    dc->realize = qup_realize;
    dc->vmsd = &vmstate_qup;
    device_class_set_props(dc, qup_properties);
    rc->phases.hold = qup_reset_hold;
}

static const TypeInfo qup_types[] = {
    {
        .name = TYPE_MSM_QUP_I2C,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(MsmQupI2cState),
        .instance_init = qup_init,
        .instance_finalize = qup_finalize,
        .class_init = qup_class_init,
    },
};

DEFINE_TYPES(qup_types)

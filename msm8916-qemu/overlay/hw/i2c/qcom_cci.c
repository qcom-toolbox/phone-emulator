/*
 * Qualcomm camera control interface (CCI)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * An I2C controller with two masters, for camera chips. Each master has two
 * queues of commands: software loads words, says how many to run, and starts
 * the queue. A queue here is done at once when it starts.
 */

#include "qemu/osdep.h"
#include "hw/i2c/qcom_cci.h"
#include "hw/core/irq.h"
#include "hw/core/sysbus.h"
#include "hw/i2c/i2c.h"
#include "migration/vmstate.h"
#include "qemu/bitops.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qom/object.h"

OBJECT_DECLARE_SIMPLE_TYPE(QcomCciState, QCOM_CCI)

#define NUM_MASTERS             2
#define NUM_QUEUES              2
#define QUEUE_WORDS             256
#define FIFO_WORDS              4100    /* For the longest read, and more */

#define CCI_VERSION             0x000
#define   VERSION               0x10060000
#define CCI_RESET               0x004
#define   RESET_MASTER(m)       ((m) ? 0x3f000 : 0x3f0)
#define CCI_START               0x008
#define CCI_HALT                0x034
/* 0x100 bytes for each master */
#define CCI_READ_DATA           0x118
#define CCI_READ_LEVEL          0x11c
#define CCI_READ_THRESHOLD      0x120
/* 0x200 bytes for each master, 0x100 for each of its queues */
#define CCI_QUEUES              0x300
#define CCI_QUEUES_END          0x700
#define   QUEUE_RUN             0x00
#define   QUEUE_LEVEL           0x04
#define   QUEUE_LOAD            0x10
#define CCI_IRQ_APPLY           0xc00
#define CCI_IRQ_MASK(n)         (0xc04 + (n) * 0xc)
#define CCI_IRQ_CLEAR(n)        (0xc08 + (n) * 0xc)
#define CCI_IRQ_STATUS(n)       (0xc0c + (n) * 0xc)

/* Interrupts of register 0, then of register 1 */
#define IRQ0_READ_DONE(m)       BIT((m) * 12)
#define IRQ0_REPORT(m, q)       BIT((m) * 12 + 4 + (q) * 4)
#define IRQ0_RESET_DONE         BIT(24)
#define IRQ0_HALTED(m)          BIT(25 + (m))
#define IRQ0_NO_ANSWER(m, q)    BIT(27 + (m) * 2 + (q))
#define IRQ1_READ_THRESHOLD(m)  BIT(16 + (m) * 4)

/* The lowest 4 bits of a command, and what is above */
#define CMD(x)                  ((x) & 0xf)
#define CMD_VALUE(x)            ((x) >> 4)
#define CMD_SET_ADDRESS         0x1
#define CMD_REPORT              0x8
#define CMD_WRITE               0x9
#define CMD_READ                0xa
#define CMD_WRITE_NO_STOP       0xb
#define   WRITE_LEN(x)          extract32(x, 4, 4)

typedef struct CciQueue {
    uint32_t word[QUEUE_WORDS];
    uint32_t len;
    uint32_t run;
    uint32_t address;
} CciQueue;

typedef struct CciMaster {
    CciQueue queue[NUM_QUEUES];
    uint32_t fifo[FIFO_WORDS];
    uint32_t fifo_pos;
    uint32_t fifo_len;
} CciMaster;

struct QcomCciState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    qemu_irq irq;
    I2CBus *bus[NUM_MASTERS];

    uint32_t regs[QCOM_CCI_SIZE / 4];
    uint32_t status[2];
    CciMaster master[NUM_MASTERS];
};

/* Edge triggered: this makes a new edge if anything is left */
static void cci_update_irq(QcomCciState *s)
{
    qemu_irq_lower(s->irq);
    if ((s->status[0] & s->regs[CCI_IRQ_MASK(0) / 4]) ||
        (s->status[1] & s->regs[CCI_IRQ_MASK(1) / 4])) {
        qemu_irq_raise(s->irq);
    }
}

static void cci_reset_master(QcomCciState *s, int m)
{
    CciMaster *master = &s->master[m];

    for (int q = 0; q < NUM_QUEUES; q++) {
        master->queue[q].len = 0;
    }
    master->fifo_pos = master->fifo_len = 0;
}

/* The first byte in the FIFO is the address of the chip */
static void cci_do_read(QcomCciState *s, int m, uint32_t address, uint32_t len)
{
    CciMaster *master = &s->master[m];

    len = MIN(len, FIFO_WORDS * 4 - 1);
    memset(master->fifo, 0, sizeof(master->fifo));
    master->fifo[0] = address << 1 | 1;
    for (uint32_t i = 1; i <= len; i++) {
        master->fifo[i / 4] |= (uint32_t)i2c_recv(s->bus[m]) << i % 4 * 8;
    }
    i2c_nack(s->bus[m]);
    master->fifo_pos = 0;
    master->fifo_len = len / 4 + 1;
    s->status[0] |= IRQ0_READ_DONE(m);
    if (master->fifo_len >=
        s->regs[(CCI_READ_THRESHOLD + m * 0x100) / 4]) {
        s->status[1] |= IRQ1_READ_THRESHOLD(m);
    }
}

/* Returns the number of words of the command, or 0 if no chip answered */
static uint32_t cci_do_command(QcomCciState *s, int m, int q, uint32_t pos,
                               uint32_t end)
{
    CciQueue *queue = &s->master[m].queue[q];
    uint32_t cmd = queue->word[pos];
    uint32_t len;
    bool ok;

    switch (CMD(cmd)) {
    case CMD_SET_ADDRESS:
        queue->address = extract32(cmd, 4, 7);
        return 1;
    case CMD_REPORT:
        s->status[0] |= IRQ0_REPORT(m, q);
        return 1;
    case CMD_WRITE:
    case CMD_WRITE_NO_STOP:
        len = WRITE_LEN(cmd);
        ok = !i2c_start_send(s->bus[m], queue->address);
        for (uint32_t i = 1; ok && i <= len && pos + i / 4 < end; i++) {
            ok = !i2c_send(s->bus[m],
                           queue->word[pos + i / 4] >> i % 4 * 8);
        }
        if (!ok || CMD(cmd) == CMD_WRITE) {
            i2c_end_transfer(s->bus[m]);
        }
        return ok ? len / 4 + 1 : 0;
    case CMD_READ:
        ok = !i2c_start_recv(s->bus[m], queue->address);
        if (ok) {
            cci_do_read(s, m, queue->address, CMD_VALUE(cmd));
        }
        i2c_end_transfer(s->bus[m]);
        return ok ? 1 : 0;
    default:
        return 1;                       /* Pauses and locks */
    }
}

static void cci_run(QcomCciState *s, int m, int q)
{
    CciQueue *queue = &s->master[m].queue[q];
    uint32_t end = MIN(queue->run, queue->len);
    uint32_t pos = 0;

    while (pos < end) {
        uint32_t words = cci_do_command(s, m, q, pos, end);

        if (!words) {
            qemu_log_mask(LOG_UNIMP, "%s: no chip 0x%02x at master %d\n",
                          TYPE_QCOM_CCI, queue->address, m);
            s->status[0] |= IRQ0_NO_ANSWER(m, q);
            pos = queue->len;
            break;
        }
        pos += words;
    }
    pos = MIN(pos, queue->len);
    queue->len -= pos;
    memmove(queue->word, queue->word + pos, queue->len * sizeof(uint32_t));
}

static uint64_t cci_queue_read(CciQueue *queue, hwaddr addr)
{
    switch (addr) {
    case QUEUE_RUN:
        return queue->run;
    case QUEUE_LEVEL:
        return queue->len;
    default:
        return 0;
    }
}

static void cci_queue_write(CciQueue *queue, hwaddr addr, uint32_t val)
{
    switch (addr) {
    case QUEUE_RUN:
        queue->run = val;
        break;
    case QUEUE_LOAD:
        if (queue->len < QUEUE_WORDS) {
            queue->word[queue->len++] = val;
        } else {
            qemu_log_mask(LOG_GUEST_ERROR, "%s: queue is full\n",
                          TYPE_QCOM_CCI);
        }
        break;
    default:
        break;
    }
}

static uint64_t cci_read(void *opaque, hwaddr addr, unsigned size)
{
    QcomCciState *s = opaque;
    int m = addr >= CCI_READ_DATA + 0x100;
    CciMaster *master = &s->master[m];

    switch (addr) {
    case CCI_VERSION:
        return VERSION;
    case CCI_READ_DATA:
    case CCI_READ_DATA + 0x100:
        return master->fifo_pos < master->fifo_len ?
               master->fifo[master->fifo_pos++] : 0;
    case CCI_READ_LEVEL:
    case CCI_READ_LEVEL + 0x100:
        return master->fifo_len - master->fifo_pos;
    case CCI_QUEUES ... CCI_QUEUES_END - 1:
        return cci_queue_read(&s->master[extract32(addr - CCI_QUEUES, 9, 1)]
                              .queue[extract32(addr, 8, 1) ^ 1], addr & 0xff);
    case CCI_IRQ_STATUS(0):
        return s->status[0];
    case CCI_IRQ_STATUS(1):
        return s->status[1];
    default:
        return s->regs[addr / 4];
    }
}

static void cci_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    QcomCciState *s = opaque;

    switch (addr) {
    case CCI_QUEUES ... CCI_QUEUES_END - 1:
        cci_queue_write(&s->master[extract32(addr - CCI_QUEUES, 9, 1)]
                        .queue[extract32(addr, 8, 1) ^ 1], addr & 0xff, val);
        return;
    case CCI_RESET:
        for (int m = 0; m < NUM_MASTERS; m++) {
            if (val & RESET_MASTER(m)) {
                cci_reset_master(s, m);
            }
        }
        s->status[0] |= IRQ0_RESET_DONE;
        break;
    case CCI_HALT:
        for (int m = 0; m < NUM_MASTERS; m++) {
            if (val & BIT(m)) {
                s->status[0] |= IRQ0_HALTED(m);
            }
        }
        break;
    case CCI_START:
        for (int i = 0; i < NUM_MASTERS * NUM_QUEUES; i++) {
            if (val & BIT(i)) {
                cci_run(s, i / NUM_QUEUES, i % NUM_QUEUES);
            }
        }
        break;
    case CCI_IRQ_APPLY:
        if (val & 1) {
            for (int i = 0; i < 2; i++) {
                s->status[i] &= ~s->regs[CCI_IRQ_CLEAR(i) / 4];
                s->regs[CCI_IRQ_CLEAR(i) / 4] = 0;
            }
        }
        break;
    case CCI_IRQ_MASK(0):
    case CCI_IRQ_MASK(1):
        s->regs[addr / 4] = val;
        break;
    default:
        s->regs[addr / 4] = val;
        return;
    }
    cci_update_irq(s);
}

static const MemoryRegionOps cci_ops = {
    .read = cci_read,
    .write = cci_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
};

static void cci_reset_hold(Object *obj, ResetType type)
{
    QcomCciState *s = QCOM_CCI(obj);

    memset(s->regs, 0, sizeof(s->regs));
    /* Linux waits for the end of a reset before it allows any interrupt */
    s->regs[CCI_IRQ_MASK(0) / 4] = IRQ0_RESET_DONE;
    memset(s->status, 0, sizeof(s->status));
    memset(s->master, 0, sizeof(s->master));
}

static void cci_init(Object *obj)
{
    QcomCciState *s = QCOM_CCI(obj);

    memory_region_init_io(&s->iomem, obj, &cci_ops, s, TYPE_QCOM_CCI,
                          QCOM_CCI_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    s->bus[0] = i2c_init_bus(DEVICE(obj), "i2c0");
    s->bus[1] = i2c_init_bus(DEVICE(obj), "i2c1");
}

static const VMStateDescription cci_queue_vmstate = {
    .name = TYPE_QCOM_CCI "/queue",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(word, CciQueue, QUEUE_WORDS),
        VMSTATE_UINT32(len, CciQueue),
        VMSTATE_UINT32(run, CciQueue),
        VMSTATE_UINT32(address, CciQueue),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription cci_master_vmstate = {
    .name = TYPE_QCOM_CCI "/master",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(queue, CciMaster, NUM_QUEUES, 1,
                             cci_queue_vmstate, CciQueue),
        VMSTATE_UINT32_ARRAY(fifo, CciMaster, FIFO_WORDS),
        VMSTATE_UINT32(fifo_pos, CciMaster),
        VMSTATE_UINT32(fifo_len, CciMaster),
        VMSTATE_END_OF_LIST()
    },
};

static bool cci_lengths_ok(void *opaque, int version_id)
{
    QcomCciState *s = opaque;

    for (int m = 0; m < NUM_MASTERS; m++) {
        CciMaster *master = &s->master[m];

        if (master->fifo_len > FIFO_WORDS ||
            master->fifo_pos > master->fifo_len ||
            master->queue[0].len > QUEUE_WORDS ||
            master->queue[1].len > QUEUE_WORDS) {
            return false;
        }
    }
    return true;
}

static const VMStateDescription cci_vmstate = {
    .name = TYPE_QCOM_CCI,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, QcomCciState, QCOM_CCI_SIZE / 4),
        VMSTATE_UINT32_ARRAY(status, QcomCciState, 2),
        VMSTATE_STRUCT_ARRAY(master, QcomCciState, NUM_MASTERS, 1,
                             cci_master_vmstate, CciMaster),
        VMSTATE_VALIDATE("lengths", cci_lengths_ok),
        VMSTATE_END_OF_LIST()
    },
};

static void cci_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "Qualcomm camera control interface";
    dc->vmsd = &cci_vmstate;
    RESETTABLE_CLASS(klass)->phases.hold = cci_reset_hold;
}

static const TypeInfo cci_types[] = {
    {
        .name = TYPE_QCOM_CCI,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(QcomCciState),
        .instance_init = cci_init,
        .class_init = cci_class_init,
    },
};

DEFINE_TYPES(cci_types)

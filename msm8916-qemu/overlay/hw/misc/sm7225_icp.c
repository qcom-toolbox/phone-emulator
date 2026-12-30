/*
 * Camera processor (ICP) of the Qualcomm SM7225
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * On the phone, a Cortex-A5 with a program from Qualcomm plans the work of the
 * units that turn raw pictures into good ones. Here nothing runs that program:
 * this model answers in its place.
 *
 * Linux and the program talk over queues in memory: one for commands, one for
 * messages and one for the program's log. A queue is a ring of 32-bit words.
 * Every packet starts with its size in bytes and its type. All of this was
 * found out from what the phone's own Linux does.
 */

#include "qemu/osdep.h"
#include "hw/misc/sm7225_icp.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/units.h"
#include "qom/object.h"
#include "system/dma.h"

OBJECT_DECLARE_SIMPLE_TYPE(Sm7225IcpState, SM7225_ICP)

/* Registers */
#define ICP_CSR                 0x10000
#define ICP_CONTROL             (ICP_CSR + 0x08)
#define   CONTROL_RUN           BIT(9)
#define ICP_INT_CLEAR           (ICP_CSR + 0x18)
#define ICP_INT_STATUS          (ICP_CSR + 0x1c)
#define   INT_MESSAGE           BIT(0)
#define ICP_DOORBELL            (ICP_CSR + 0x30)
#define ICP_VERSION             (ICP_CSR + 0x44)
#define ICP_START               (ICP_CSR + 0x48)
#define ICP_STARTED             (ICP_CSR + 0x4c)
#define ICP_QUEUES              (ICP_CSR + 0x58)

#define PROGRAM_VERSION         0x01000000

/*
 * The table of the queues has a header, then for each queue a header in which
 * every field is 64 bytes from the next.
 */
#define QUEUE_TABLE_SIZE        0x18
#define QUEUE_HEADER_SIZE       0x3bc
#define QUEUE_ADDRESS           0x7c
#define QUEUE_WORDS             0xfc
#define QUEUE_READ              0x33c
#define QUEUE_WRITE             0x37c
enum { QUEUE_COMMANDS, QUEUE_MESSAGES };
#define QUEUE_MAX_WORDS         (1 * MiB / 4)

#define PACKET_WORDS            256     /* Largest one that is understood */

/* Types of packets, commands and answers */
#define CMD_INIT                0x00010001
#define CMD_PREPARE_SLEEP       0x00010002
#define CMD_SET_PROPERTY        0x00010003
#define CMD_PING                0x00010005
#define CMD_CREATE_HANDLE       0x01010008
#define CMD_DIRECT              0x0101000a
#define CMD_INDIRECT            0x0101000e
#define MSG_INIT_DONE           0x00020001
#define MSG_SLEEP_READY         0x00020002
#define MSG_PING_ACK            0x00020006
#define MSG_CREATE_HANDLE_ACK   0x01020008
#define MSG_DIRECT_ACK          0x0102000a
#define MSG_INDIRECT_ACK        0x0102000e

/*
 * Work of the picture processor (IPE). Software first describes the pictures
 * of a handle, and is told how much memory the work needs besides them.
 * Then each frame has the addresses of its pictures. All of those have the
 * same order; only the ones for the screen and for a video are filled here.
 */
#define WORK_IPE_CONFIGURE      5
#define WORK_IPE_FRAME          6
#define IPE_WORK_MEMORY         (4 * KiB)       /* What it "needs" */
#define IPE_FIRST_OUTPUT        8
#define IPE_OUTPUTS             2
#define IPE_PICTURE(n)          ((n) * 0x5c)
#define   PICTURE_FORMAT        0x00
#define     FORMAT_NV12         0x14    /* Brightness, then colour; 8 bits */
#define   PICTURE_PLANES        0x3c    /* Bytes in a line, lines; of each */
#define IPE_FRAME_PICTURE(n)    (0x6c + (n) * 0x10)     /* Plane addresses */
#define PLANES                  2
#define MAX_PLANE_BYTES         (64 * MiB)

#define NUM_HANDLES             64      /* Whose pictures are remembered */

struct Sm7225IcpState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    MemoryRegion *dma;
    AddressSpace dma_as;
    qemu_irq irq;

    uint32_t regs[SM7225_ICP_SIZE / 4];
    uint32_t next_handle;
    bool asleep;                        /* The program goes on where it was */
    /* Bytes of each plane, 0 if it is not known how to fill it */
    uint32_t planes[NUM_HANDLES][IPE_OUTPUTS][PLANES];
};

typedef struct Queue {
    dma_addr_t header;
    uint32_t address;
    uint32_t words;
    uint32_t read;
    uint32_t write;
} Queue;

static uint32_t icp_load(Sm7225IcpState *s, dma_addr_t addr)
{
    uint32_t val = 0;

    ldl_le_dma(&s->dma_as, addr, &val, MEMTXATTRS_UNSPECIFIED);
    return val;
}

static void icp_store(Sm7225IcpState *s, dma_addr_t addr, uint32_t val)
{
    stl_le_dma(&s->dma_as, addr, val, MEMTXATTRS_UNSPECIFIED);
}

static bool icp_queue(Sm7225IcpState *s, int n, Queue *q)
{
    q->header = s->regs[ICP_QUEUES / 4] + QUEUE_TABLE_SIZE +
                n * QUEUE_HEADER_SIZE;
    q->address = icp_load(s, q->header + QUEUE_ADDRESS);
    q->words = icp_load(s, q->header + QUEUE_WORDS);
    q->read = icp_load(s, q->header + QUEUE_READ);
    q->write = icp_load(s, q->header + QUEUE_WRITE);
    if (!q->words || q->words > QUEUE_MAX_WORDS || q->read >= q->words ||
        q->write >= q->words) {
        qemu_log_mask(LOG_GUEST_ERROR, "%s: queue %d is damaged\n",
                      TYPE_SM7225_ICP, n);
        return false;
    }
    return true;
}

static void icp_send(Sm7225IcpState *s, const uint32_t *packet)
{
    uint32_t words = packet[0] / 4;
    Queue q;

    if (!icp_queue(s, QUEUE_MESSAGES, &q)) {
        return;
    }
    if ((q.read + q.words - q.write - 1) % q.words < words) {
        qemu_log_mask(LOG_GUEST_ERROR, "%s: software does not read\n",
                      TYPE_SM7225_ICP);
        return;
    }
    for (uint32_t i = 0; i < words; i++) {
        icp_store(s, q.address + (q.write + i) % q.words * 4ULL, packet[i]);
    }
    icp_store(s, q.header + QUEUE_WRITE, (q.write + words) % q.words);
    /* The interrupt is edge triggered */
    qemu_irq_lower(s->irq);
    s->regs[ICP_INT_STATUS / 4] |= INT_MESSAGE;
    qemu_irq_raise(s->irq);
}

static void icp_ipe_configure(Sm7225IcpState *s, uint32_t handle,
                              uint32_t addr)
{
    for (int i = 0; i < IPE_OUTPUTS; i++) {
        dma_addr_t picture = addr + IPE_PICTURE(IPE_FIRST_OUTPUT + i);
        uint32_t format = icp_load(s, picture + PICTURE_FORMAT);

        for (int j = 0; j < PLANES; j++) {
            uint32_t line = icp_load(s, picture + PICTURE_PLANES + j * 8);
            uint32_t lines = icp_load(s, picture + PICTURE_PLANES + j * 8 + 4);
            uint64_t bytes = (uint64_t)line * lines;

            if (format != FORMAT_NV12 || bytes > MAX_PLANE_BYTES) {
                bytes = 0;
            }
            s->planes[handle % NUM_HANDLES][i][j] = bytes;
        }
        if (format && format != FORMAT_NV12) {
            qemu_log_mask(LOG_UNIMP, "%s: output of format %u\n",
                          TYPE_SM7225_ICP, format);
        }
    }
}

/* No sensor sends anything, so that all pictures are black */
static void icp_ipe_frame(Sm7225IcpState *s, uint32_t handle, uint32_t addr)
{
    static const uint8_t black[PLANES] = { 0, 0x80 };

    for (int i = 0; i < IPE_OUTPUTS; i++) {
        for (int j = 0; j < PLANES; j++) {
            uint32_t plane = icp_load(s, addr + j * 4 +
                                      IPE_FRAME_PICTURE(IPE_FIRST_OUTPUT + i));
            uint32_t bytes = s->planes[handle % NUM_HANDLES][i][j];

            if (plane && bytes) {
                dma_memory_set(&s->dma_as, plane, black[j], bytes,
                               MEMTXATTRS_UNSPECIFIED);
            }
        }
    }
}

static void icp_command(Sm7225IcpState *s, const uint32_t *p, uint32_t words)
{
    /* Commands to a unit: type of work at 2, then what Linux wants back */
    uint32_t ack[10] = { 0 };

    ack[0] = 8;
    switch (p[1]) {
    case CMD_INIT:
        ack[0] = 12;                    /* No properties */
        ack[1] = MSG_INIT_DONE;
        break;
    case CMD_PREPARE_SLEEP:
        ack[0] = 12;
        ack[1] = MSG_SLEEP_READY;
        s->asleep = true;
        break;
    case CMD_SET_PROPERTY:
        return;
    case CMD_PING:
        ack[0] = 16;
        ack[1] = MSG_PING_ACK;
        ack[2] = p[2];
        ack[3] = p[3];
        break;
    case CMD_CREATE_HANDLE:
        ack[0] = 32;
        ack[1] = MSG_CREATE_HANDLE_ACK;
        ack[3] = ++s->next_handle;
        ack[4] = p[3];
        ack[5] = p[4];
        break;
    case CMD_DIRECT:
    case CMD_INDIRECT:
        ack[0] = 36;
        if (p[1] == CMD_INDIRECT && p[2] == WORK_IPE_CONFIGURE) {
            icp_ipe_configure(s, p[8], p[9]);
            ack[0] = 40;
            ack[9] = IPE_WORK_MEMORY;
        } else if (p[1] == CMD_INDIRECT && p[2] == WORK_IPE_FRAME) {
            icp_ipe_frame(s, p[8], p[9]);
        }
        ack[1] = p[1] == CMD_DIRECT ? MSG_DIRECT_ACK : MSG_INDIRECT_ACK;
        memcpy(ack + 2, p + 2, 5 * sizeof(*ack));
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "%s: command 0x%08x\n", TYPE_SM7225_ICP,
                      p[1]);
        return;
    }
    icp_send(s, ack);
}

static void icp_run(Sm7225IcpState *s)
{
    uint32_t packet[PACKET_WORDS];
    Queue q;

    if (!s->regs[ICP_STARTED / 4] || !icp_queue(s, QUEUE_COMMANDS, &q)) {
        return;
    }
    while (q.read != q.write) {
        uint32_t words = icp_load(s, q.address + q.read * 4ULL) / 4;

        if (words < 2 || words > (q.write + q.words - q.read) % q.words) {
            qemu_log_mask(LOG_GUEST_ERROR, "%s: packet of %u words\n",
                          TYPE_SM7225_ICP, words);
            q.read = q.write;
            break;
        }
        memset(packet, 0, sizeof(packet));
        for (uint32_t i = 0; i < MIN(words, PACKET_WORDS); i++) {
            packet[i] = icp_load(s, q.address +
                                 (q.read + i) % q.words * 4ULL);
        }
        q.read = (q.read + words) % q.words;
        icp_store(s, q.header + QUEUE_READ, q.read);
        icp_command(s, packet, words);
    }
    icp_store(s, q.header + QUEUE_READ, q.read);
}

static uint64_t icp_read(void *opaque, hwaddr addr, unsigned size)
{
    Sm7225IcpState *s = opaque;

    return s->regs[addr / 4];
}

static void icp_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    Sm7225IcpState *s = opaque;

    switch (addr) {
    case ICP_INT_STATUS:
    case ICP_VERSION:
    case ICP_STARTED:
        break;
    case ICP_INT_CLEAR:
        s->regs[ICP_INT_STATUS / 4] &= ~val;
        if (!s->regs[ICP_INT_STATUS / 4]) {
            qemu_irq_lower(s->irq);
        }
        break;
    case ICP_START:
        s->regs[addr / 4] = val;
        s->regs[ICP_STARTED / 4] = val & 1;
        break;
    case ICP_CONTROL:
        s->regs[addr / 4] = val;
        if ((val & CONTROL_RUN) && s->asleep) {
            /* Linux does not ask for a start then, only waits for it */
            s->asleep = false;
            s->regs[ICP_STARTED / 4] = 1;
        }
        break;
    case ICP_DOORBELL:
        icp_run(s);
        break;
    default:
        s->regs[addr / 4] = val;
        break;
    }
}

static const MemoryRegionOps icp_ops = {
    .read = icp_read,
    .write = icp_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    /* Linux waits for ICP_STARTED with reads of 16 bits */
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
};

static void icp_reset_hold(Object *obj, ResetType type)
{
    Sm7225IcpState *s = SM7225_ICP(obj);

    memset(s->regs, 0, sizeof(s->regs));
    s->regs[ICP_VERSION / 4] = PROGRAM_VERSION;
    s->next_handle = 0;
    s->asleep = false;
    memset(s->planes, 0, sizeof(s->planes));
}

static void icp_realize(DeviceState *dev, Error **errp)
{
    Sm7225IcpState *s = SM7225_ICP(dev);

    if (!s->dma) {
        error_setg(errp, "%s: needs its memory", TYPE_SM7225_ICP);
        return;
    }
    address_space_init(&s->dma_as, s->dma, "sm7225-icp-dma");
}

static void icp_init(Object *obj)
{
    Sm7225IcpState *s = SM7225_ICP(obj);

    memory_region_init_io(&s->iomem, obj, &icp_ops, s, TYPE_SM7225_ICP,
                          SM7225_ICP_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

static const Property icp_properties[] = {
    DEFINE_PROP_LINK("dma", Sm7225IcpState, dma, TYPE_MEMORY_REGION,
                     MemoryRegion *),
};

static const VMStateDescription icp_vmstate = {
    .name = TYPE_SM7225_ICP,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, Sm7225IcpState, SM7225_ICP_SIZE / 4),
        VMSTATE_UINT32(next_handle, Sm7225IcpState),
        VMSTATE_BOOL(asleep, Sm7225IcpState),
        VMSTATE_UINT32_SUB_ARRAY(planes[0][0], Sm7225IcpState, 0,
                                 NUM_HANDLES * IPE_OUTPUTS * PLANES),
        VMSTATE_END_OF_LIST()
    },
};

static void icp_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "SM7225 camera processor";
    dc->realize = icp_realize;
    dc->vmsd = &icp_vmstate;
    dc->user_creatable = false;
    device_class_set_props(dc, icp_properties);
    RESETTABLE_CLASS(klass)->phases.hold = icp_reset_hold;
}

static const TypeInfo icp_types[] = {
    {
        .name = TYPE_SM7225_ICP,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Sm7225IcpState),
        .instance_init = icp_init,
        .class_init = icp_class_init,
    },
};

DEFINE_TYPES(icp_types)

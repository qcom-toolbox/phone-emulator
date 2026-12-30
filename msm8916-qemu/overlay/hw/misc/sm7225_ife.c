/*
 * Front end for pictures (IFE) of the camera of the Qualcomm SM7225
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * On the phone it takes what a sensor sends, and puts pictures and numbers
 * about them (brightness, sharpness) into memory. Here no sensor sends
 * anything: this model only reports pictures as long as software listens to a
 * sensor. Sensors send 30 in a second, but Android's camera gives up if it falls
 * behind for half a second, and an emulated phone does. So here it is half.
 *
 * Registers, and the order of what is reported, are those that the phone's own
 * Linux expects.
 */

#include "qemu/osdep.h"
#include "hw/misc/sm7225_ife.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "qemu/bitops.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qom/object.h"
#include "system/dma.h"

OBJECT_DECLARE_SIMPLE_TYPE(Sm7225IfeState, SM7225_IFE)

/* Front end: registers */
#define IFE_RESET               0x018
#define IFE_CLEAR_NOW           0x058
#define IFE_MASK                0x05c   /* Two of each */
#define IFE_CLEAR               0x064
#define IFE_STATUS              0x06c
#define   IFE_START_OF_PICTURE  BIT(0)
#define   IFE_END_OF_PICTURE    BIT(1)
#define   IFE_IN_PICTURE        BIT(2)
#define   IFE_UPDATED(path)     BIT(4 + (path))
#define   IFE_WRITER            BIT(9)
#define   IFE_START_OF_RAW(n)   BIT(27 + (n))
#define   IFE_RESET_DONE        BIT(31)
#define IFE_UPDATE              0x4ac   /* A bit for each path */
#define IFE_WRITER_MASK         0x2044  /* Three of each */
#define IFE_WRITER_CLEAR        0x2050
#define IFE_WRITER_STATUS       0x205c
#define IFE_WRITER_CLEAR_NOW    0x2068

/*
 * The writer has a client for each kind of output. Software can put clients
 * into groups, which are reported once all of a group are in memory.
 */
#define NUM_CLIENTS             20
#define CLIENT_REGS             0x2200
#define CLIENT_SIZE             0x100
#define CLIENT_CONFIG           0x08
#define   CLIENT_ENABLED        BIT(0)
#define CLIENT_ADDRESS          0x14
#define NUM_GROUPS              6
#define IFE_GROUPS              0x2010  /* The clients of each group */
#define   GROUP_DONE(n)         BIT(5 + (n))    /* In the first status */
#define IFE_PAIR_GROUPS         0x202c  /* Same, for two front ends at once */
#define   PAIR_GROUP_DONE(n)    BIT(n)          /* In the third status */

/* Decoder: registers */
#define CSID_VERSION            0x000
#define CSID_RESET              0x010
#define CSID_STATUS             0x070
#define CSID_MASK               0x074
#define CSID_CLEAR              0x078
#define CSID_CLEAR_NOW          0x080
#define   CSID_RESET_DONE       BIT(0)
/* Linux only clears the report of the last reset after it asks for another */
#define CSID_RESET_NS           (100 * SCALE_US)

/* Paths through both: pictures, then three for raw data */
#define NUM_PATHS               4
#define PATH_CONTROL_MASK       3
#define PATH_CONTROL_RUN        1
#define PATH_HALTED             BIT(0)
#define PATH_RESET_DONE         BIT(1)
static const struct {
    uint32_t irq;               /* Status, mask and clear follow each other */
    uint32_t control;
    uint32_t reset;
    uint32_t status;
    uint32_t time;              /* Of the last picture, 64 bits */
} paths[NUM_PATHS] = {
    { 0x30, 0x208, 0x240, 0x254, 0x290 },
    { 0x40, 0x308, 0x340, 0x350, 0x390 },
    { 0x50, 0x408, 0x440, 0x450, 0x490 },
    { 0x60, 0x508, 0x540, 0x550, 0x590 },
};
/* Reports of what comes in, and of phase detection pixels, have no path here */
static const uint32_t csid_irqs[] = { 0x20, 0x30, 0x40, 0x50, 0x60, 0xa0 };
#define CSID_IRQ_MASK           0x4
#define CSID_IRQ_CLEAR          0x8

/* A picture takes this long; its parts begin after so many thousandths */
#define PICTURE_NS              (NANOSECONDS_PER_SECOND / 15)
enum { PART_START, PART_MIDDLE, PART_END, NUM_PARTS };
static const uint16_t part_start[NUM_PARTS + 1] = { 0, 300, 850, 1000 };

#define CLOCK_HZ                19200000

struct Sm7225IfeState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    MemoryRegion csid;
    MemoryRegion *dma;
    AddressSpace dma_as;
    qemu_irq irq;
    qemu_irq csid_irq;
    QEMUTimer timer;
    QEMUTimer reset_timer;

    uint32_t regs[SM7225_IFE_SIZE / 4];
    uint32_t csid_regs[SM7225_IFE_CSID_SIZE / 4];
    uint32_t updates;           /* Asked for, a bit for each path */
    uint32_t given;             /* Clients that have a new place to write to */
    uint8_t part;
};

static void ife_update_irq(Sm7225IfeState *s)
{
    /* The interrupts are edge triggered */
    qemu_irq_lower(s->irq);
    for (int i = 0; i < 2; i++) {
        if (s->regs[IFE_STATUS / 4 + i] & s->regs[IFE_MASK / 4 + i]) {
            qemu_irq_raise(s->irq);
        }
    }
}

static void csid_update_irq(Sm7225IfeState *s)
{
    bool pending = s->csid_regs[CSID_STATUS / 4] & s->csid_regs[CSID_MASK / 4];

    for (int i = 0; i < ARRAY_SIZE(csid_irqs); i++) {
        pending |= s->csid_regs[csid_irqs[i] / 4] &
                   s->csid_regs[(csid_irqs[i] + CSID_IRQ_MASK) / 4];
    }
    qemu_irq_lower(s->csid_irq);
    qemu_set_irq(s->csid_irq, pending);
}

/* The paths that software listens to, a bit for each */
static uint32_t csid_running(Sm7225IfeState *s)
{
    uint32_t running = 0;

    for (int i = 0; i < NUM_PATHS; i++) {
        if ((s->csid_regs[paths[i].control / 4] & PATH_CONTROL_MASK) ==
            PATH_CONTROL_RUN) {
            running |= BIT(i);
        }
    }
    return running;
}

static void ife_schedule(Sm7225IfeState *s, int part)
{
    int64_t length = part_start[part + 1] - part_start[part];

    s->part = (part + 1) % NUM_PARTS;
    timer_mod(&s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              PICTURE_NS * length / 1000);
}

/* The clients that have been given a place to write to are done with it */
static void ife_report_written(Sm7225IfeState *s)
{
    uint32_t *writer = &s->regs[IFE_WRITER_STATUS / 4];
    uint32_t done = 0;

    for (int i = 0; i < NUM_CLIENTS; i++) {
        uint32_t client = (CLIENT_REGS + i * CLIENT_SIZE) / 4;

        if (s->regs[client + CLIENT_CONFIG / 4] & CLIENT_ENABLED) {
            done |= s->given & BIT(i);
        }
    }
    if (!done) {
        return;
    }
    s->given &= ~done;
    writer[1] |= done;
    for (int i = 0; i < NUM_GROUPS; i++) {
        if (s->regs[IFE_GROUPS / 4 + i] & done) {
            writer[0] |= GROUP_DONE(i);
        }
        if (s->regs[IFE_PAIR_GROUPS / 4 + i] & done) {
            writer[2] |= PAIR_GROUP_DONE(i);
        }
    }
    for (int i = 0; i < 3; i++) {
        if (writer[i] & s->regs[IFE_WRITER_MASK / 4 + i]) {
            s->regs[IFE_STATUS / 4] |= IFE_WRITER;
        }
    }
}

static void csid_reset_done(void *opaque)
{
    Sm7225IfeState *s = opaque;

    s->csid_regs[CSID_STATUS / 4] |= CSID_RESET_DONE;
    csid_update_irq(s);
}

static void ife_tick(void *opaque)
{
    Sm7225IfeState *s = opaque;
    uint32_t *status = &s->regs[IFE_STATUS / 4];
    uint32_t running = csid_running(s);
    int part = s->part;

    if (!running) {
        return;
    }
    switch (part) {
    case PART_START: {
        uint64_t now = muldiv64(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL),
                                CLOCK_HZ, NANOSECONDS_PER_SECOND);

        for (int i = 0; i < NUM_PATHS; i++) {
            if (!(running & BIT(i))) {
                continue;
            }
            s->csid_regs[paths[i].time / 4] = now;
            s->csid_regs[paths[i].time / 4 + 1] = now >> 32;
            *status |= i ? IFE_START_OF_RAW(i - 1) : IFE_START_OF_PICTURE;
            /* Settings that software has sent count from here on */
            if (s->updates & BIT(i)) {
                *status |= IFE_UPDATED(i);
            }
        }
        s->updates = 0;
        break;
    }
    case PART_MIDDLE:
        if (running & BIT(0)) {
            *status |= IFE_IN_PICTURE;
        }
        break;
    case PART_END:
        if (running & BIT(0)) {
            *status |= IFE_END_OF_PICTURE;
        }
        ife_report_written(s);
        break;
    }
    ife_update_irq(s);
    ife_schedule(s, part);
}

static uint64_t ife_read(void *opaque, hwaddr addr, unsigned size)
{
    Sm7225IfeState *s = opaque;

    return s->regs[addr / 4];
}

static void ife_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    Sm7225IfeState *s = opaque;

    switch (addr) {
    case IFE_STATUS:
    case IFE_STATUS + 4:
    case IFE_WRITER_STATUS:
    case IFE_WRITER_STATUS + 4:
    case IFE_WRITER_STATUS + 8:
        return;
    case IFE_RESET:
        s->regs[IFE_STATUS / 4] |= IFE_RESET_DONE;
        break;
    case IFE_CLEAR_NOW:
        for (int i = 0; i < 2; i++) {
            s->regs[IFE_STATUS / 4 + i] &= ~s->regs[IFE_CLEAR / 4 + i];
        }
        break;
    case IFE_WRITER_CLEAR_NOW:
        for (int i = 0; i < 3; i++) {
            s->regs[IFE_WRITER_STATUS / 4 + i] &=
                ~s->regs[IFE_WRITER_CLEAR / 4 + i];
        }
        return;
    case IFE_UPDATE:
        s->updates |= val;
        s->regs[addr / 4] = val;
        return;
    default:
        s->regs[addr / 4] = val;
        if (addr >= CLIENT_REGS &&
            addr < CLIENT_REGS + NUM_CLIENTS * CLIENT_SIZE &&
            addr % CLIENT_SIZE == CLIENT_ADDRESS) {
            s->given |= BIT((addr - CLIENT_REGS) / CLIENT_SIZE);
        }
        if (addr != IFE_MASK && addr != IFE_MASK + 4) {
            return;
        }
        break;
    }
    ife_update_irq(s);
}

static uint64_t csid_read(void *opaque, hwaddr addr, unsigned size)
{
    Sm7225IfeState *s = opaque;

    for (int i = 0; i < NUM_PATHS; i++) {
        if (addr == paths[i].status) {
            return csid_running(s) & BIT(i) ? 0 : PATH_HALTED;
        }
    }
    return s->csid_regs[addr / 4];
}

static void csid_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    Sm7225IfeState *s = opaque;
    uint32_t before = csid_running(s);

    if (addr == CSID_STATUS) {
        return;
    }
    for (int i = 0; i < ARRAY_SIZE(csid_irqs); i++) {
        if (addr == csid_irqs[i]) {
            return;
        }
    }
    s->csid_regs[addr / 4] = val;
    if (addr == CSID_RESET) {
        timer_mod(&s->reset_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + CSID_RESET_NS);
    } else if (addr == CSID_CLEAR_NOW) {
        s->csid_regs[CSID_STATUS / 4] &= ~s->csid_regs[CSID_CLEAR / 4];
        for (int i = 0; i < ARRAY_SIZE(csid_irqs); i++) {
            s->csid_regs[csid_irqs[i] / 4] &=
                ~s->csid_regs[(csid_irqs[i] + CSID_IRQ_CLEAR) / 4];
        }
    }
    for (int i = 0; i < NUM_PATHS; i++) {
        if (addr == paths[i].reset) {
            s->csid_regs[paths[i].irq / 4] |= PATH_RESET_DONE;
        }
    }
    if (!before && csid_running(s)) {
        ife_schedule(s, PART_END);      /* Then a picture begins */
    }
    csid_update_irq(s);
}

static const MemoryRegionOps ife_ops = {
    .read = ife_read,
    .write = ife_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static const MemoryRegionOps csid_ops = {
    .read = csid_read,
    .write = csid_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void ife_reset_hold(Object *obj, ResetType type)
{
    Sm7225IfeState *s = SM7225_IFE(obj);

    timer_del(&s->timer);
    timer_del(&s->reset_timer);
    memset(s->regs, 0, sizeof(s->regs));
    memset(s->csid_regs, 0, sizeof(s->csid_regs));
    s->updates = 0;
    s->given = 0;
    s->part = PART_START;
}

static void ife_realize(DeviceState *dev, Error **errp)
{
    Sm7225IfeState *s = SM7225_IFE(dev);

    if (!s->dma) {
        error_setg(errp, "%s: needs its memory", TYPE_SM7225_IFE);
        return;
    }
    address_space_init(&s->dma_as, s->dma, "sm7225-ife-dma");
}

static void ife_init(Object *obj)
{
    Sm7225IfeState *s = SM7225_IFE(obj);

    memory_region_init_io(&s->iomem, obj, &ife_ops, s, TYPE_SM7225_IFE,
                          SM7225_IFE_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    memory_region_init_io(&s->csid, obj, &csid_ops, s, "sm7225-csid",
                          SM7225_IFE_CSID_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->csid);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->csid_irq);
    timer_init_ns(&s->timer, QEMU_CLOCK_VIRTUAL, ife_tick, s);
    timer_init_ns(&s->reset_timer, QEMU_CLOCK_VIRTUAL, csid_reset_done, s);
}

static const Property ife_properties[] = {
    DEFINE_PROP_LINK("dma", Sm7225IfeState, dma, TYPE_MEMORY_REGION,
                     MemoryRegion *),
};

static const VMStateDescription ife_vmstate = {
    .name = TYPE_SM7225_IFE,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, Sm7225IfeState, SM7225_IFE_SIZE / 4),
        VMSTATE_UINT32_ARRAY(csid_regs, Sm7225IfeState,
                             SM7225_IFE_CSID_SIZE / 4),
        VMSTATE_UINT32(updates, Sm7225IfeState),
        VMSTATE_UINT32(given, Sm7225IfeState),
        VMSTATE_UINT8(part, Sm7225IfeState),
        VMSTATE_TIMER(timer, Sm7225IfeState),
        VMSTATE_TIMER(reset_timer, Sm7225IfeState),
        VMSTATE_END_OF_LIST()
    },
};

static void ife_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "SM7225 camera front end";
    dc->realize = ife_realize;
    dc->vmsd = &ife_vmstate;
    dc->user_creatable = false;
    device_class_set_props(dc, ife_properties);
    RESETTABLE_CLASS(klass)->phases.hold = ife_reset_hold;
}

static const TypeInfo ife_types[] = {
    {
        .name = TYPE_SM7225_IFE,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Sm7225IfeState),
        .instance_init = ife_init,
        .class_init = ife_class_init,
    },
};

DEFINE_TYPES(ife_types)

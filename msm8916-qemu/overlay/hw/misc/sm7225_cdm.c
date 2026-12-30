/*
 * Command reader of the camera (CDM) of the Qualcomm SM7225
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * It writes the registers of the camera's other units, as told by lists in
 * memory. Linux hands it the address and the length of a list. Here, a list
 * has been carried out by the time that Linux goes on.
 *
 * Registers and commands are those that the phone's own Linux uses.
 */

#include "qemu/osdep.h"
#include "hw/misc/sm7225_cdm.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "qemu/bitops.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qom/object.h"
#include "system/address-spaces.h"
#include "system/dma.h"

OBJECT_DECLARE_SIMPLE_TYPE(Sm7225CdmState, SM7225_CDM)

/* Registers */
#define CDM_VERSION             0x00
#define   CDM_VERSION_VALUE     0x10000000
#define CDM_RESET               0x10
#define CDM_IRQ_MASK            0x30
#define CDM_IRQ_CLEAR           0x34
#define CDM_IRQ_CLEAR_NOW       0x38
#define CDM_IRQ_SET             0x3c
#define CDM_IRQ_SET_NOW         0x40
#define CDM_IRQ_STATUS          0x44
#define   IRQ_RESET_DONE        BIT(0)
#define   IRQ_ASKED             BIT(1)  /* Because a command said so */
#define   IRQ_LIST_DONE         BIT(2)
#define   IRQ_BAD_COMMAND       BIT(16)
#define CDM_LIST_ADDRESS        0x50
#define CDM_LIST_LENGTH         0x54    /* In bytes, less 1 */
#define   LIST_LENGTH_MASK      0xfffff
#define CDM_LIST_RUN            0x58
#define CDM_LISTS_WAITING       0x6c
#define CDM_IRQ_DATA            0x80

/* Commands: number in bits 24 to 31 of the first word */
enum {
    CMD_TABLE = 1,              /* Fill a table (DMI) of 8, 32 or 64 bits */
    CMD_REGS = 3,               /* Registers that follow each other */
    CMD_ANY_REGS = 4,           /* Pairs of a register and its value */
    CMD_LIST = 5,               /* Go on with another list */
    CMD_IRQ = 6,
    CMD_WAIT = 7,
    CMD_UNIT = 8,               /* What the registers after it belong to */
    CMD_PERFORMANCE = 9,
    CMD_TABLE_32 = 10,
    CMD_TABLE_64 = 11,
};
#define CMD_ADDRESS_MASK        0xffffff
#define CMD_COUNT_MASK          0xffff

#define CAMERA_BASE             0x0ac00000
#define MAX_DEPTH               4       /* Lists within lists */

struct Sm7225CdmState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    MemoryRegion *dma;
    AddressSpace dma_as;
    qemu_irq irq;

    uint32_t regs[SM7225_CDM_SIZE / 4];
    uint32_t unit;
};

static void cdm_update_irq(Sm7225CdmState *s)
{
    /* The interrupt is edge triggered */
    qemu_irq_lower(s->irq);
    if (s->regs[CDM_IRQ_STATUS / 4] & s->regs[CDM_IRQ_MASK / 4]) {
        qemu_irq_raise(s->irq);
    }
}

static uint32_t cdm_load(Sm7225CdmState *s, dma_addr_t addr)
{
    uint32_t val = 0;

    ldl_le_dma(&s->dma_as, addr, &val, MEMTXATTRS_UNSPECIFIED);
    return val;
}

static void cdm_store_reg(Sm7225CdmState *s, uint32_t reg, uint32_t val)
{
    address_space_stl_le(&address_space_memory,
                         CAMERA_BASE + s->unit + (reg & CMD_ADDRESS_MASK), val,
                         MEMTXATTRS_UNSPECIFIED, NULL);
}

static void cdm_run(Sm7225CdmState *s, uint32_t addr, uint32_t bytes,
                    int depth)
{
    uint32_t words = bytes / 4;

    for (uint32_t i = 0; i < words; ) {
        dma_addr_t at = addr + i * 4ULL;
        uint32_t cmd = cdm_load(s, at);
        uint32_t count = cmd & CMD_COUNT_MASK;

        switch (cmd >> 24) {
        case CMD_TABLE:
        case CMD_TABLE_32:
        case CMD_TABLE_64:
        case CMD_WAIT:
            i += 3;             /* Nothing here reads these tables */
            break;
        case CMD_REGS: {
            uint32_t reg = cdm_load(s, at + 4);

            for (uint32_t n = 0; n < count; n++) {
                cdm_store_reg(s, reg + n * 4, cdm_load(s, at + 8 + n * 4ULL));
            }
            i += 2 + count;
            break;
        }
        case CMD_ANY_REGS:
            for (uint32_t n = 0; n < count; n++) {
                cdm_store_reg(s, cdm_load(s, at + 4 + n * 8ULL),
                              cdm_load(s, at + 8 + n * 8ULL));
            }
            i += 1 + 2 * count;
            break;
        case CMD_LIST:
            if (depth < MAX_DEPTH) {
                cdm_run(s, cdm_load(s, at + 4), cmd & LIST_LENGTH_MASK,
                        depth + 1);
            }
            i += 2;
            break;
        case CMD_IRQ:
            s->regs[CDM_IRQ_DATA / 4] = cdm_load(s, at + 4);
            s->regs[CDM_IRQ_STATUS / 4] |= IRQ_ASKED;
            i += 2;
            break;
        case CMD_UNIT:
            s->unit = cmd & CMD_ADDRESS_MASK;
            i++;
            break;
        case CMD_PERFORMANCE:
            i += 2;
            break;
        default:
            qemu_log_mask(LOG_GUEST_ERROR, "%s: command 0x%08x\n",
                          TYPE_SM7225_CDM, cmd);
            s->regs[CDM_IRQ_STATUS / 4] |= IRQ_BAD_COMMAND;
            return;
        }
    }
}

static uint64_t cdm_read(void *opaque, hwaddr addr, unsigned size)
{
    Sm7225CdmState *s = opaque;

    switch (addr) {
    case CDM_VERSION:
        return CDM_VERSION_VALUE;
    case CDM_LISTS_WAITING:
        return 0;
    default:
        return s->regs[addr / 4];
    }
}

static void cdm_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    Sm7225CdmState *s = opaque;
    uint32_t *status = &s->regs[CDM_IRQ_STATUS / 4];

    switch (addr) {
    case CDM_IRQ_STATUS:
    case CDM_IRQ_DATA:
        return;
    case CDM_RESET:
        *status = IRQ_RESET_DONE;
        break;
    case CDM_IRQ_CLEAR_NOW:
        *status &= ~s->regs[CDM_IRQ_CLEAR / 4];
        break;
    case CDM_IRQ_SET_NOW:
        *status |= s->regs[CDM_IRQ_SET / 4];
        break;
    case CDM_LIST_RUN:
        cdm_run(s, s->regs[CDM_LIST_ADDRESS / 4],
                (s->regs[CDM_LIST_LENGTH / 4] & LIST_LENGTH_MASK) + 1, 0);
        *status |= IRQ_LIST_DONE;
        break;
    default:
        s->regs[addr / 4] = val;
        if (addr != CDM_IRQ_MASK) {
            return;
        }
        break;
    }
    cdm_update_irq(s);
}

static const MemoryRegionOps cdm_ops = {
    .read = cdm_read,
    .write = cdm_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void cdm_reset_hold(Object *obj, ResetType type)
{
    Sm7225CdmState *s = SM7225_CDM(obj);

    memset(s->regs, 0, sizeof(s->regs));
    s->unit = 0;
}

static void cdm_realize(DeviceState *dev, Error **errp)
{
    Sm7225CdmState *s = SM7225_CDM(dev);

    if (!s->dma) {
        error_setg(errp, "%s: needs its memory", TYPE_SM7225_CDM);
        return;
    }
    address_space_init(&s->dma_as, s->dma, "sm7225-cdm-dma");
}

static void cdm_init(Object *obj)
{
    Sm7225CdmState *s = SM7225_CDM(obj);

    memory_region_init_io(&s->iomem, obj, &cdm_ops, s, TYPE_SM7225_CDM,
                          SM7225_CDM_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

static const Property cdm_properties[] = {
    DEFINE_PROP_LINK("dma", Sm7225CdmState, dma, TYPE_MEMORY_REGION,
                     MemoryRegion *),
};

static const VMStateDescription cdm_vmstate = {
    .name = TYPE_SM7225_CDM,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, Sm7225CdmState, SM7225_CDM_SIZE / 4),
        VMSTATE_UINT32(unit, Sm7225CdmState),
        VMSTATE_END_OF_LIST()
    },
};

static void cdm_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "SM7225 camera command reader";
    dc->realize = cdm_realize;
    dc->vmsd = &cdm_vmstate;
    dc->user_creatable = false;
    device_class_set_props(dc, cdm_properties);
    RESETTABLE_CLASS(klass)->phases.hold = cdm_reset_hold;
}

static const TypeInfo cdm_types[] = {
    {
        .name = TYPE_SM7225_CDM,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Sm7225CdmState),
        .instance_init = cdm_init,
        .class_init = cdm_class_init,
    },
};

DEFINE_TYPES(cdm_types)

/*
 * Camera units of the Qualcomm SM7225 that need little modelling
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The light picture unit (IFE lite) is only reset when Linux starts, which
 * waits for an interrupt that says that it is done; without it, Linux waits
 * for seconds and then its driver damages memory. The motion unit (LRME) also
 * gets work for each frame and reports it done at once.
 *
 * The registers were found by watching the phone's own Linux.
 */

#include "qemu/osdep.h"
#include "hw/misc/sm7225_camera.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "qemu/bitops.h"
#include "qemu/module.h"

static const struct {
    uint32_t reset;
    uint32_t mask;
    uint32_t clear;
    uint32_t apply_clear;
    uint32_t status;
    uint32_t reset_done;
} camera_units[SM7225_CAMERA_NUM_KINDS] = {
    [SM7225_CAMERA_PICTURES] = { 0x18, 0x5c, 0x64, 0x58, 0x6c, BIT(31) },
    [SM7225_CAMERA_MOTION] = { 0x908, 0x910, 0x914, 0x91c, 0x90c, BIT(0) },
};

/*
 * The motion unit also gets work, about 30 times in a second. It is done at
 * once, and what it should have found is left as it was in memory.
 */
#define MOTION_WRITER_CLEAR     0x550
#define MOTION_WRITER_CLEAR_NOW 0x568
#define MOTION_WRITER_STATUS    0x55c
#define   WRITER_TOOK_SETTINGS  BIT(1)
#define MOTION_START            0x220
#define MOTION_IDLE             BIT(4)  /* In the unit's own status */

static void camera_update_irq(Sm7225CameraState *s)
{
    /* The interrupt is edge triggered */
    qemu_irq_lower(s->irq);
    qemu_set_irq(s->irq, s->status & s->regs[camera_units[s->unit].mask / 4]);
}

static uint64_t camera_read(void *opaque, hwaddr addr, unsigned size)
{
    Sm7225CameraState *s = opaque;

    return addr == camera_units[s->unit].status ? s->status :
                                                  s->regs[addr / 4];
}

static void camera_write(void *opaque, hwaddr addr, uint64_t val,
                         unsigned size)
{
    Sm7225CameraState *s = opaque;

    s->regs[addr / 4] = val;
    if (addr == camera_units[s->unit].reset && val) {
        s->status |= camera_units[s->unit].reset_done;
    } else if (addr == camera_units[s->unit].apply_clear && val) {
        s->status &= ~s->regs[camera_units[s->unit].clear / 4];
    } else if (s->unit == SM7225_CAMERA_MOTION) {
        uint32_t *writer = &s->regs[MOTION_WRITER_STATUS / 4];

        if (addr == MOTION_START && val) {
            *writer |= WRITER_TOOK_SETTINGS;
            s->status |= MOTION_IDLE;
        } else if (addr == MOTION_WRITER_CLEAR_NOW && val) {
            *writer &= ~s->regs[MOTION_WRITER_CLEAR / 4];
            return;
        } else if (addr != camera_units[s->unit].mask) {
            return;
        }
    } else if (addr != camera_units[s->unit].mask) {
        return;
    }
    camera_update_irq(s);
}

static const MemoryRegionOps camera_ops = {
    .read = camera_read,
    .write = camera_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void camera_reset_hold(Object *obj, ResetType type)
{
    Sm7225CameraState *s = SM7225_CAMERA(obj);

    memset(s->regs, 0, sizeof(s->regs));
    s->status = 0;
}

static void camera_realize(DeviceState *dev, Error **errp)
{
    if (SM7225_CAMERA(dev)->unit >= SM7225_CAMERA_NUM_KINDS) {
        error_setg(errp, "%s: unknown unit", TYPE_SM7225_CAMERA);
    }
}

static void camera_init(Object *obj)
{
    Sm7225CameraState *s = SM7225_CAMERA(obj);

    memory_region_init_io(&s->iomem, obj, &camera_ops, s, TYPE_SM7225_CAMERA,
                          SM7225_CAMERA_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

static const Property camera_properties[] = {
    DEFINE_PROP_UINT8("unit", Sm7225CameraState, unit, 0),
};

static const VMStateDescription camera_vmstate = {
    .name = TYPE_SM7225_CAMERA,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, Sm7225CameraState, SM7225_CAMERA_SIZE / 4),
        VMSTATE_UINT32(status, Sm7225CameraState),
        VMSTATE_END_OF_LIST()
    },
};

static void camera_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "SM7225 camera unit";
    dc->realize = camera_realize;
    dc->vmsd = &camera_vmstate;
    device_class_set_props(dc, camera_properties);
    RESETTABLE_CLASS(klass)->phases.hold = camera_reset_hold;
}

static const TypeInfo camera_types[] = {
    {
        .name = TYPE_SM7225_CAMERA,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Sm7225CameraState),
        .instance_init = camera_init,
        .class_init = camera_class_init,
    },
};

DEFINE_TYPES(camera_types)

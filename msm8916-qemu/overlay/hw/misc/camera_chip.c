/*
 * Chip of a camera module, only its registers
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * An image sensor, or a chip that moves a lens or has the data of a module.
 * Registers have addresses of 16 bits and keep what is written to them. That
 * is enough for software to find the chip and to set it up.
 */

#include "qemu/osdep.h"
#include "hw/misc/camera_chip.h"
#include "hw/core/qdev-properties.h"
#include "hw/i2c/i2c.h"
#include "migration/vmstate.h"
#include "qemu/module.h"
#include "qom/object.h"

OBJECT_DECLARE_SIMPLE_TYPE(CameraChipState, CAMERA_CHIP)

#define NUM_REGS                0x10000
#define REG_ID                  0x0016

struct CameraChipState {
    I2CSlave parent_obj;

    uint16_t id;
    uint8_t regs[NUM_REGS];
    uint16_t addr;
    uint8_t addr_len;
};

static int camera_chip_event(I2CSlave *i2c, enum i2c_event event)
{
    if (event == I2C_START_SEND) {
        CAMERA_CHIP(i2c)->addr_len = 0;
    }
    return 0;
}

static int camera_chip_send(I2CSlave *i2c, uint8_t data)
{
    CameraChipState *s = CAMERA_CHIP(i2c);

    if (s->addr_len < 2) {
        s->addr = s->addr << 8 | data;
        s->addr_len++;
    } else {
        s->regs[s->addr++] = data;
    }
    return 0;
}

static uint8_t camera_chip_recv(I2CSlave *i2c)
{
    CameraChipState *s = CAMERA_CHIP(i2c);

    return s->regs[s->addr++];
}

static void camera_chip_reset_hold(Object *obj, ResetType type)
{
    CameraChipState *s = CAMERA_CHIP(obj);

    memset(s->regs, 0, sizeof(s->regs));
    s->regs[REG_ID] = s->id >> 8;
    s->regs[REG_ID + 1] = s->id;
    s->addr = s->addr_len = 0;
}

static const Property camera_chip_properties[] = {
    DEFINE_PROP_UINT16("id", CameraChipState, id, 0),
};

static const VMStateDescription camera_chip_vmstate = {
    .name = TYPE_CAMERA_CHIP,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_I2C_SLAVE(parent_obj, CameraChipState),
        VMSTATE_UINT8_ARRAY(regs, CameraChipState, NUM_REGS),
        VMSTATE_UINT16(addr, CameraChipState),
        VMSTATE_UINT8(addr_len, CameraChipState),
        VMSTATE_END_OF_LIST()
    },
};

static void camera_chip_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *ic = I2C_SLAVE_CLASS(klass);

    dc->desc = "Chip of a camera module";
    dc->vmsd = &camera_chip_vmstate;
    device_class_set_props(dc, camera_chip_properties);
    ic->event = camera_chip_event;
    ic->send = camera_chip_send;
    ic->recv = camera_chip_recv;
    RESETTABLE_CLASS(klass)->phases.hold = camera_chip_reset_hold;
}

static const TypeInfo camera_chip_types[] = {
    {
        .name = TYPE_CAMERA_CHIP,
        .parent = TYPE_I2C_SLAVE,
        .instance_size = sizeof(CameraChipState),
        .class_init = camera_chip_class_init,
    },
};

DEFINE_TYPES(camera_chip_types)

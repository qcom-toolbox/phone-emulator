/*
 * Qualcomm PM8008 power chip
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * It has seven regulators, for the cameras, and two GPIOs. Software sees units
 * of 256 registers each. The registers keep what is written to them, and
 * whatever is switched on is ready at once.
 */

#include "qemu/osdep.h"
#include "hw/misc/pm8008.h"
#include "hw/i2c/i2c.h"
#include "migration/vmstate.h"
#include "qemu/bitops.h"
#include "qemu/module.h"
#include "qom/object.h"

OBJECT_DECLARE_SIMPLE_TYPE(Pm8008State, PM8008)

#define NUM_REGS                0x10000
#define REG(x)                  ((x) & 0xff)

/* Registers of every unit */
#define REG_TYPE                0x04
#define REG_SUBTYPE             0x05
#define REG_STATUS              0x08
#define   STATUS_READY          BIT(7)
#define REG_ENABLE              0x46
#define   ENABLE                BIT(7)

#define UNIT_ID                 0x01
#define   TYPE_QUALCOMM         0x51
#define   SUBTYPE_PM8008        0x2c
#define UNIT_GPIOS              0xc0
#define NUM_GPIOS               2
#define   TYPE_GPIO             0x10
#define   SUBTYPE_GPIO_MV       0x11    /* Two sources of power */

struct Pm8008State {
    I2CSlave parent_obj;

    uint8_t regs[NUM_REGS];
    uint16_t addr;
    uint8_t addr_len;
};

static int pm8008_event(I2CSlave *i2c, enum i2c_event event)
{
    if (event == I2C_START_SEND) {
        PM8008(i2c)->addr_len = 0;
    }
    return 0;
}

static int pm8008_send(I2CSlave *i2c, uint8_t data)
{
    Pm8008State *s = PM8008(i2c);

    if (s->addr_len < 2) {
        s->addr = s->addr << 8 | data;
        s->addr_len++;
        return 0;
    }
    if (REG(s->addr) > REG_STATUS) {
        s->regs[s->addr] = data;
    }
    s->addr++;
    return 0;
}

static uint8_t pm8008_recv(I2CSlave *i2c)
{
    Pm8008State *s = PM8008(i2c);
    uint16_t addr = s->addr++;

    if (REG(addr) == REG_STATUS &&
        s->regs[addr - REG_STATUS + REG_ENABLE] & ENABLE) {
        return s->regs[addr] | STATUS_READY;
    }
    return s->regs[addr];
}

static void pm8008_reset_hold(Object *obj, ResetType type)
{
    Pm8008State *s = PM8008(obj);

    memset(s->regs, 0, sizeof(s->regs));
    s->regs[UNIT_ID << 8 | REG_TYPE] = TYPE_QUALCOMM;
    s->regs[UNIT_ID << 8 | REG_SUBTYPE] = SUBTYPE_PM8008;
    for (int i = 0; i < NUM_GPIOS; i++) {
        s->regs[(UNIT_GPIOS + i) << 8 | REG_TYPE] = TYPE_GPIO;
        s->regs[(UNIT_GPIOS + i) << 8 | REG_SUBTYPE] = SUBTYPE_GPIO_MV;
    }
    s->addr = s->addr_len = 0;
}

static const VMStateDescription pm8008_vmstate = {
    .name = TYPE_PM8008,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_I2C_SLAVE(parent_obj, Pm8008State),
        VMSTATE_UINT8_ARRAY(regs, Pm8008State, NUM_REGS),
        VMSTATE_UINT16(addr, Pm8008State),
        VMSTATE_UINT8(addr_len, Pm8008State),
        VMSTATE_END_OF_LIST()
    },
};

static void pm8008_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *ic = I2C_SLAVE_CLASS(klass);

    dc->desc = "Qualcomm PM8008 power chip";
    dc->vmsd = &pm8008_vmstate;
    ic->event = pm8008_event;
    ic->send = pm8008_send;
    ic->recv = pm8008_recv;
    RESETTABLE_CLASS(klass)->phases.hold = pm8008_reset_hold;
}

static const TypeInfo pm8008_types[] = {
    {
        .name = TYPE_PM8008,
        .parent = TYPE_I2C_SLAVE,
        .instance_size = sizeof(Pm8008State),
        .class_init = pm8008_class_init,
    },
};

DEFINE_TYPES(pm8008_types)

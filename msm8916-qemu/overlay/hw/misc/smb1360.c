/*
 * Qualcomm SMB1360 battery charger and fuel gauge
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Shows a battery whose level, voltage and temperature are properties. They
 * and the cable can change at any time, which interrupts; charging does not
 * change them.
 *
 * There is no public data sheet: the registers and the meaning of their bits
 * were worked out from what the driver in the Redmi 2's kernel does with
 * them. The revision is a guess.
 */

#include "qemu/osdep.h"
#include "hw/misc/smb1360.h"
#include "hw/core/irq.h"
#include "hw/i2c/i2c.h"
#include "hw/misc/live_property.h"
#include "migration/vmstate.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/module.h"
#include "qom/object.h"

/* Battery too cold or too hot to charge as usual; degrees above -30 */
#define REG_SOFT_COLD           0x29
#define REG_SOFT_HOT            0x2a
#define REG_CMD_I2C             0x40
#define CMD_FG_ACCESS           BIT(5)
#define REG_STATUS_3            0x4b
#define STATUS_3_FAST_CHARGE    0x04
#define REG_REVISION            0x4f
/* Four interrupts each: status in the even bits, then a latched copy */
#define REG_IRQ_FIRST           0x50
#define IRQ_LATCHED             0xaa
#define REG_IRQ_TEMPERATURE     0x50
#define IRQ_COLD_SOFT           BIT(0)
#define IRQ_HOT_SOFT            BIT(2)
#define REG_IRQ_USB             0x54
#define IRQ_USBIN_UNDERVOLTAGE  BIT(0)
#define REG_IRQ_POWER           0x55
#define IRQ_POWER_OK            BIT(0)
#define REG_IRQ_GAUGE           0x56
#define IRQ_SOC_CHANGED         BIT(0)
#define REG_IRQ_FG              0x58
#define IRQ_FG_ACCESS_ALLOWED   BIT(0)
#define REG_SOC                 0x61    /* 255 is full */
#define REG_CAPACITY            0x62
#define REG_VOLTAGE             0x69    /* 0x7fff is 5 V */
#define REG_TEMPERATURE         0x6d    /* Sixteenths of a kelvin */
#define REG_VOLTAGE_PREDICTED   0x80

#define FIRST_STATUS            0x48
#define LAST_STATUS             0x8f

OBJECT_DECLARE_SIMPLE_TYPE(Smb1360State, SMB1360)

struct Smb1360State {
    I2CSlave parent_obj;

    qemu_irq irq;
    uint8_t regs[256];
    uint8_t reg;
    bool have_reg;

    int32_t usb_present;
    int32_t vbat_uv;
    int32_t soc;
    int32_t temperature;
};

static const LiveProperty smb1360_live[] = {
    { "usb-cable", "A cable with power is plugged in",
      offsetof(Smb1360State, usb_present), 0, 1, 1, .boolean = true },
    { "battery-microvolts", "Voltage of the battery",
      offsetof(Smb1360State, vbat_uv), 0, 5000000, 3800000 },
    { "battery-percent", "Charge of the battery",
      offsetof(Smb1360State, soc), 0, 100, 80 },
    { "battery-temperature", "Temperature of the battery in degrees Celsius",
      offsetof(Smb1360State, temperature), -30, 100, 25 },
};

/* The line is low while there is an interrupt that has not been read */
static void smb1360_update_irq(Smb1360State *s)
{
    uint8_t latched = 0;

    for (int reg = REG_IRQ_FIRST; reg < REG_IRQ_FG; reg++) {
        latched |= s->regs[reg] & IRQ_LATCHED;
    }
    qemu_set_irq(s->irq, !latched);
}

static void smb1360_set_status(Smb1360State *s, uint8_t reg, uint8_t mask,
                               bool level)
{
    if (!!(s->regs[reg] & mask) != level) {
        s->regs[reg] ^= mask;
        s->regs[reg] |= mask << 1;
    }
}

static void smb1360_update_temperature(Smb1360State *s)
{
    int code = s->temperature + 30;

    smb1360_set_status(s, REG_IRQ_TEMPERATURE, IRQ_COLD_SOFT,
                       s->regs[REG_SOFT_COLD] &&
                       code <= s->regs[REG_SOFT_COLD]);
    smb1360_set_status(s, REG_IRQ_TEMPERATURE, IRQ_HOT_SOFT,
                       s->regs[REG_SOFT_HOT] &&
                       code >= s->regs[REG_SOFT_HOT]);
}

/* Bring the measurements in line with the properties */
static void smb1360_measure(Smb1360State *s)
{
    uint16_t voltage = (uint64_t)s->vbat_uv * 0x7fff / 5000000;

    s->regs[REG_STATUS_3] = s->usb_present ? STATUS_3_FAST_CHARGE : 0;
    smb1360_set_status(s, REG_IRQ_USB, IRQ_USBIN_UNDERVOLTAGE,
                       !s->usb_present);
    smb1360_set_status(s, REG_IRQ_POWER, IRQ_POWER_OK, s->usb_present);
    /* Rounded up, so that software gets the same percentage */
    s->regs[REG_SOC] = DIV_ROUND_UP(s->soc * 255, 100);
    stw_le_p(&s->regs[REG_VOLTAGE], voltage);
    stw_le_p(&s->regs[REG_VOLTAGE_PREDICTED], voltage);
    stw_le_p(&s->regs[REG_TEMPERATURE], (273 + s->temperature) * 16);
    smb1360_update_temperature(s);
}

static void smb1360_changed(Object *obj, const LiveProperty *prop)
{
    Smb1360State *s = SMB1360(obj);

    smb1360_measure(s);
    /* Tells software to look at the battery again, whatever has changed */
    s->regs[REG_IRQ_GAUGE] |= IRQ_SOC_CHANGED << 1;
    smb1360_update_irq(s);
}

static int smb1360_event(I2CSlave *i2c, enum i2c_event event)
{
    if (event == I2C_START_SEND) {
        SMB1360(i2c)->have_reg = false;
    }
    return 0;
}

static uint8_t smb1360_recv(I2CSlave *i2c)
{
    Smb1360State *s = SMB1360(i2c);
    uint8_t reg = s->reg++;
    uint8_t data = s->regs[reg];

    if (reg >= REG_IRQ_FIRST && reg < REG_IRQ_FG) {
        s->regs[reg] &= ~IRQ_LATCHED;
        smb1360_update_irq(s);
    }
    if (reg == REG_IRQ_FG) {
        return s->regs[REG_CMD_I2C] & CMD_FG_ACCESS ? IRQ_FG_ACCESS_ALLOWED
                                                    : 0;
    }
    return data;
}

static int smb1360_send(I2CSlave *i2c, uint8_t data)
{
    Smb1360State *s = SMB1360(i2c);

    if (!s->have_reg) {
        s->reg = data;
        s->have_reg = true;
        return 0;
    }
    if (s->reg < FIRST_STATUS || s->reg > LAST_STATUS) {
        s->regs[s->reg] = data;
        if (s->reg == REG_SOFT_COLD || s->reg == REG_SOFT_HOT) {
            smb1360_update_temperature(s);
            smb1360_update_irq(s);
        }
    }
    s->reg++;
    return 0;
}

static void smb1360_reset_hold(Object *obj, ResetType type)
{
    Smb1360State *s = SMB1360(obj);

    memset(s->regs, 0, sizeof(s->regs));
    s->regs[REG_REVISION] = 2;
    stw_le_p(&s->regs[REG_CAPACITY], 2200);
    smb1360_measure(s);
    for (int reg = REG_IRQ_FIRST; reg < REG_IRQ_FG; reg++) {
        s->regs[reg] &= ~IRQ_LATCHED;
    }
    s->reg = 0;
    s->have_reg = false;
}

static void smb1360_reset_exit(Object *obj, ResetType type)
{
    qemu_irq_raise(SMB1360(obj)->irq);
}

static void smb1360_init(Object *obj)
{
    qdev_init_gpio_out(DEVICE(obj), &SMB1360(obj)->irq, 1);
    live_properties_init(obj, smb1360_live, ARRAY_SIZE(smb1360_live));
}

static const VMStateDescription vmstate_smb1360 = {
    .name = TYPE_SMB1360,
    .version_id = 2,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_I2C_SLAVE(parent_obj, Smb1360State),
        VMSTATE_UINT8_ARRAY(regs, Smb1360State, 256),
        VMSTATE_UINT8(reg, Smb1360State),
        VMSTATE_BOOL(have_reg, Smb1360State),
        VMSTATE_INT32_V(usb_present, Smb1360State, 2),
        VMSTATE_INT32_V(vbat_uv, Smb1360State, 2),
        VMSTATE_INT32_V(soc, Smb1360State, 2),
        VMSTATE_INT32_V(temperature, Smb1360State, 2),
        VMSTATE_END_OF_LIST()
    }
};

static void smb1360_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *ic = I2C_SLAVE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->desc = "Qualcomm SMB1360 charger and fuel gauge";
    dc->vmsd = &vmstate_smb1360;
    live_properties_add(klass, smb1360_live, ARRAY_SIZE(smb1360_live),
                        smb1360_changed);
    rc->phases.hold = smb1360_reset_hold;
    rc->phases.exit = smb1360_reset_exit;
    ic->event = smb1360_event;
    ic->recv = smb1360_recv;
    ic->send = smb1360_send;
}

static const TypeInfo smb1360_types[] = {
    {
        .name = TYPE_SMB1360,
        .parent = TYPE_I2C_SLAVE,
        .instance_size = sizeof(Smb1360State),
        .instance_init = smb1360_init,
        .class_init = smb1360_class_init,
    },
};

DEFINE_TYPES(smb1360_types)

/*
 * FocalTech FT6436 touch controller
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Reports one finger, taken from the pointer of the host, or from one of the
 * keys printed below the display: they are only places on the same sensor.
 * Gestures and firmware updates are not modelled.
 *
 * Registers from the Linux driver of the ft5x06 family
 * (drivers/input/touchscreen/edt-ft5x06.c) and Qualcomm's ft5x06_ts.c.
 */

#include "qemu/osdep.h"
#include "hw/input/ft6436.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/i2c/i2c.h"
#include "migration/vmstate.h"
#include "qemu/bitops.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qom/object.h"
#include "ui/input.h"

OBJECT_DECLARE_SIMPLE_TYPE(Ft6436State, FT6436)

#define REG_STATUS              0x02    /* Number of fingers */
#define REG_POINT               0x03    /* X high, X low, Y high, Y low... */
#define REG_POINTS_END          0x3f
#define REG_CHIP_ID             0xa3
#define CHIP_ID                 0x36
#define REG_FW_VERSION          0xa6

#define EVENT_DOWN              0
#define EVENT_UP                1
#define EVENT_CONTACT           2

/* Time between two reports while a finger is down */
#define REPORT_NS               (10 * SCALE_MS)

/* Middle of each key, as the phone's kernel gives it in board_properties */
static const struct {
    uint16_t x, y;
} ft6436_keys[FT6436_NUM_KEYS] = {
    { 120, 1340 }, { 360, 1340 }, { 600, 1340 },
};

struct Ft6436State {
    I2CSlave parent_obj;

    qemu_irq irq;
    QEMUTimer *timer;
    QemuInputHandlerState *handler;
    uint32_t width;
    uint32_t height;

    uint8_t regs[256];
    uint8_t ptr;
    bool addressed;         /* The register number has been received */
    bool in_reset;

    int32_t x;
    int32_t y;
    bool pressed;           /* Now */
    bool touched;           /* At any time since the last report */
    bool reported;          /* The last report had a finger */
};

static void ft6436_report(void *opaque)
{
    Ft6436State *s = opaque;
    bool down = s->pressed || s->touched;
    uint8_t event = !down ? EVENT_UP : s->reported ? EVENT_CONTACT :
                                                     EVENT_DOWN;

    if (s->in_reset || (!down && !s->reported)) {
        return;
    }
    s->regs[REG_STATUS] = down;
    s->regs[REG_POINT] = event << 6 | s->x >> 8;
    s->regs[REG_POINT + 1] = s->x;
    s->regs[REG_POINT + 2] = s->y >> 8;
    s->regs[REG_POINT + 3] = s->y;
    s->touched = false;
    s->reported = down;
    qemu_irq_lower(s->irq);
    qemu_irq_raise(s->irq);
    if (down) {
        timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + REPORT_NS);
    }
}

static void ft6436_input_event(DeviceState *dev, QemuConsole *src,
                               QemuInputEvent *evt)
{
    Ft6436State *s = FT6436(dev);

    if (evt->type == INPUT_EVENT_KIND_ABS) {
        const InputMoveEvent *move = &evt->abs;
        bool is_x = move->axis == INPUT_AXIS_X;
        uint32_t size = is_x ? s->width : s->height;
        int32_t pos = qemu_input_scale_axis(move->value, INPUT_EVENT_ABS_MIN,
                                            INPUT_EVENT_ABS_MAX, 0, size - 1);

        if (is_x) {
            s->x = pos;
        } else {
            s->y = pos;
        }
    } else if (evt->type == INPUT_EVENT_KIND_BTN &&
               evt->btn.button == INPUT_BUTTON_LEFT) {
        s->pressed = evt->btn.down;
        s->touched |= s->pressed;
    }
}

static void ft6436_input_sync(DeviceState *dev)
{
    Ft6436State *s = FT6436(dev);

    if ((s->pressed || s->touched) && !timer_pending(s->timer)) {
        ft6436_report(s);
    }
}

static const QemuInputHandler ft6436_handler = {
    .name = "FT6436 touch screen",
    .mask = INPUT_EVENT_MASK_BTN | INPUT_EVENT_MASK_ABS,
    .event = ft6436_input_event,
    .sync = ft6436_input_sync,
};

static int ft6436_event(I2CSlave *i2c, enum i2c_event event)
{
    Ft6436State *s = FT6436(i2c);

    if (s->in_reset && (event == I2C_START_SEND || event == I2C_START_RECV)) {
        return -1;
    }
    if (event == I2C_START_SEND) {
        s->addressed = false;
    }
    return 0;
}

static uint8_t ft6436_recv(I2CSlave *i2c)
{
    Ft6436State *s = FT6436(i2c);

    return s->regs[s->ptr++];
}

static int ft6436_send(I2CSlave *i2c, uint8_t data)
{
    Ft6436State *s = FT6436(i2c);

    if (!s->addressed) {
        s->addressed = true;
        s->ptr = data;
        return 0;
    }
    /* Touch data and identity cannot be changed */
    if (s->ptr > 0x7f && s->ptr != REG_CHIP_ID && s->ptr != REG_FW_VERSION) {
        s->regs[s->ptr] = data;
    }
    s->ptr++;
    return 0;
}

static void ft6436_restart(Ft6436State *s)
{
    memset(s->regs, 0, sizeof(s->regs));
    /* A finger that is not there has the impossible number 15 */
    memset(&s->regs[REG_POINT], 0xff, REG_POINTS_END - REG_POINT);
    s->regs[REG_CHIP_ID] = CHIP_ID;
    s->regs[REG_FW_VERSION] = 1;
    s->ptr = 0;
    s->touched = false;
    s->reported = false;
    timer_del(s->timer);
}

static void ft6436_set_reset(void *opaque, int n, int level)
{
    Ft6436State *s = opaque;

    s->in_reset = !level;
    if (s->in_reset) {
        ft6436_restart(s);
    }
}

static void ft6436_set_key(void *opaque, int n, int level)
{
    Ft6436State *s = opaque;

    s->x = ft6436_keys[n].x;
    s->y = ft6436_keys[n].y;
    s->pressed = level;
    s->touched |= s->pressed;
    ft6436_input_sync(DEVICE(s));
}

static void ft6436_reset_hold(Object *obj, ResetType type)
{
    ft6436_restart(FT6436(obj));
}

static void ft6436_reset_exit(Object *obj, ResetType type)
{
    /* Idle level of the interrupt */
    qemu_irq_raise(FT6436(obj)->irq);
}

static void ft6436_realize(DeviceState *dev, Error **errp)
{
    Ft6436State *s = FT6436(dev);

    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, ft6436_report, s);
    s->handler = qemu_input_handler_register(dev, &ft6436_handler);
    qemu_input_handler_activate(s->handler);
}

static void ft6436_unrealize(DeviceState *dev)
{
    Ft6436State *s = FT6436(dev);

    qemu_input_handler_unregister(s->handler);
    timer_free(s->timer);
}

static void ft6436_init(Object *obj)
{
    Ft6436State *s = FT6436(obj);

    qdev_init_gpio_out(DEVICE(obj), &s->irq, 1);
    qdev_init_gpio_in(DEVICE(obj), ft6436_set_reset, 1);
    qdev_init_gpio_in_named(DEVICE(obj), ft6436_set_key, FT6436_KEY,
                            FT6436_NUM_KEYS);
}

static const Property ft6436_properties[] = {
    DEFINE_PROP_UINT32("width", Ft6436State, width, 720),
    DEFINE_PROP_UINT32("height", Ft6436State, height, 1280),
};

static const VMStateDescription vmstate_ft6436 = {
    .name = TYPE_FT6436,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_I2C_SLAVE(parent_obj, Ft6436State),
        VMSTATE_TIMER_PTR(timer, Ft6436State),
        VMSTATE_UINT8_ARRAY(regs, Ft6436State, 256),
        VMSTATE_UINT8(ptr, Ft6436State),
        VMSTATE_BOOL(addressed, Ft6436State),
        VMSTATE_BOOL(in_reset, Ft6436State),
        VMSTATE_INT32(x, Ft6436State),
        VMSTATE_INT32(y, Ft6436State),
        VMSTATE_BOOL(pressed, Ft6436State),
        VMSTATE_BOOL(touched, Ft6436State),
        VMSTATE_BOOL(reported, Ft6436State),
        VMSTATE_END_OF_LIST()
    }
};

static void ft6436_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *ic = I2C_SLAVE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->desc = "FocalTech FT6436 touch controller";
    dc->realize = ft6436_realize;
    dc->unrealize = ft6436_unrealize;
    dc->vmsd = &vmstate_ft6436;
    device_class_set_props(dc, ft6436_properties);
    ic->event = ft6436_event;
    ic->recv = ft6436_recv;
    ic->send = ft6436_send;
    rc->phases.hold = ft6436_reset_hold;
    rc->phases.exit = ft6436_reset_exit;
}

static const TypeInfo ft6436_types[] = {
    {
        .name = TYPE_FT6436,
        .parent = TYPE_I2C_SLAVE,
        .instance_size = sizeof(Ft6436State),
        .instance_init = ft6436_init,
        .class_init = ft6436_class_init,
    },
};

DEFINE_TYPES(ft6436_types)

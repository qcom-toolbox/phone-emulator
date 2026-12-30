/*
 * Himax HX83112A display driver: the touch controller in it
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Reports one finger, taken from the pointer of the host. The program that the
 * chip runs is missing: gestures, calibration, self tests and updates do not
 * work, though the memory that software uses for them can be written and read.
 *
 * The first byte that is written over I2C is a command. One of them sets an
 * address in the memory of the chip, another one reads from there. All of this
 * was found out from what the phone's own Linux does.
 */

#include "qemu/osdep.h"
#include "hw/input/hx83112a.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/i2c/i2c.h"
#include "migration/vmstate.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qom/object.h"
#include "ui/input.h"

OBJECT_DECLARE_SIMPLE_TYPE(Hx83112aState, HX83112A_TOUCH)

#define CMD_ADDRESS             0x00    /* And data to write there */
#define CMD_READ                0x08
#define CMD_EVENTS              0x30

/* Memory of the chip */
#define MEM_STATE               0x900000a8
#define MEM_STATE_STOPPED       0x0c
#define MEM_CHIP_ID             0x900000d0
#define CHIP_ID                 0x83112a00
/*
 * The end of the program. If it is 0, Linux takes the chip for an empty one,
 * and leaves it off until it has loaded another program. The value is made up.
 */
#define MEM_PROGRAM_END         0x0000fffc
#define PROGRAM_END             0x00000001

/*
 * Commands to the flash memory with the program. It is never busy, and what
 * software writes there is lost.
 */
#define MEM_FLASH_COMMAND       0x80000024
#define FLASH_READ_STATUS       0x05
#define MEM_FLASH_DATA          0x8000002c

/*
 * A report: 4 bytes for each of 10 fingers, X and Y with the high byte first,
 * then the size of each finger, then their number, and a checksum. A finger
 * that is not there has all bits set.
 */
#define EVENT_FINGERS           10
#define EVENT_SIZE              (EVENT_FINGERS * 4)
#define EVENT_COUNT             52
#define EVENT_CHECKSUM          55
#define EVENT_BYTES             128
#define EVENT_FINGER_SIZE       10

/* Time between two reports while a finger is down */
#define REPORT_NS               (10 * SCALE_MS)

/*
 * Movements that wait for software to read the one before. A busy phone would
 * otherwise see only the start and the end of a quick swipe, or neither.
 */
#define QUEUE_SIZE              64

#define MEMORY_WORDS            1024    /* Different ones that can be written */

struct Hx83112aState {
    I2CSlave parent_obj;

    qemu_irq irq;
    QEMUTimer *timer;
    QemuInputHandlerState *handler;
    uint32_t width;
    uint32_t height;

    uint8_t regs[256];      /* Of the commands that only store */
    uint8_t command;
    uint32_t count;         /* Bytes since the start of this transfer */
    uint32_t address;
    uint32_t data;
    uint32_t mem_address[MEMORY_WORDS];
    uint32_t mem_data[MEMORY_WORDS];
    uint32_t mem_used;
    uint8_t events[EVENT_BYTES];
    bool in_reset;

    int32_t x;              /* Now */
    int32_t y;
    bool pressed;
    uint16_t queue_x[QUEUE_SIZE];
    uint16_t queue_y[QUEUE_SIZE];
    bool queue_down[QUEUE_SIZE];
    uint32_t queue_first;
    uint32_t queue_len;
    bool unread;            /* Software has yet to read the last report */
    bool reported;          /* The last report had a finger */
};

static uint32_t hx83112a_load(Hx83112aState *s, uint32_t addr)
{
    for (uint32_t i = 0; i < s->mem_used; i++) {
        if (s->mem_address[i] == addr) {
            return s->mem_data[i];
        }
    }
    switch (addr) {
    case MEM_STATE:
        return MEM_STATE_STOPPED;
    case MEM_CHIP_ID:
        return CHIP_ID;
    case MEM_PROGRAM_END:
        return PROGRAM_END;
    }
    qemu_log_mask(LOG_UNIMP, "%s: read 0x%08x\n", __func__, addr);
    return 0;
}

static void hx83112a_store(Hx83112aState *s, uint32_t addr, uint32_t val)
{
    uint32_t i = 0;

    qemu_log_mask(LOG_UNIMP, "%s: write 0x%08x 0x%08x\n", __func__, addr, val);
    while (i < s->mem_used && s->mem_address[i] != addr) {
        i++;
    }
    if (i == MEMORY_WORDS) {
        qemu_log_mask(LOG_UNIMP, "%s: memory is full\n", __func__);
        return;
    }
    s->mem_address[i] = addr;
    s->mem_data[i] = val;
    s->mem_used = MAX(s->mem_used, i + 1);
    if (addr == MEM_FLASH_COMMAND && val == FLASH_READ_STATUS) {
        hx83112a_store(s, MEM_FLASH_DATA, 0);
    }
}

static void hx83112a_set_events(Hx83112aState *s, bool down, uint32_t x,
                                uint32_t y)
{
    uint8_t sum = 0;

    memset(s->events, 0, sizeof(s->events));
    memset(s->events, 0xff, EVENT_SIZE);
    if (down) {
        stw_be_p(s->events, x);
        stw_be_p(s->events + 2, y);
        s->events[EVENT_SIZE] = EVENT_FINGER_SIZE;
    }
    s->events[EVENT_COUNT] = down ? 1 : 0xff;
    for (int i = 0; i < EVENT_CHECKSUM; i++) {
        sum += s->events[i];
    }
    s->events[EVENT_CHECKSUM] = -sum;
}

static void hx83112a_queue(Hx83112aState *s)
{
    uint32_t last = (s->queue_first + s->queue_len - 1) % QUEUE_SIZE;

    /* If it is full, a movement replaces the one before; the rest stays */
    if (!s->queue_len || s->queue_down[last] != s->pressed ||
        s->queue_len < QUEUE_SIZE - 1) {
        if (s->queue_len == QUEUE_SIZE) {
            return;
        }
        last = (last + 1) % QUEUE_SIZE;
        s->queue_len++;
    }
    s->queue_x[last] = s->x;
    s->queue_y[last] = s->y;
    s->queue_down[last] = s->pressed;
}

static void hx83112a_report(void *opaque)
{
    Hx83112aState *s = opaque;
    uint32_t i = s->queue_first;

    if (s->in_reset || (!s->queue_len && !s->reported)) {
        return;
    }
    if (!s->unread && s->queue_len) {
        s->reported = s->queue_down[i];
        hx83112a_set_events(s, s->reported, s->queue_x[i], s->queue_y[i]);
        s->queue_first = (i + 1) % QUEUE_SIZE;
        s->queue_len--;
        s->unread = true;
    }
    /* A finger that stays where it is is reported again and again */
    qemu_irq_lower(s->irq);
    if (s->reported || s->queue_len) {
        timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + REPORT_NS);
    }
}

static void hx83112a_input_event(DeviceState *dev, QemuConsole *src,
                               QemuInputEvent *evt)
{
    Hx83112aState *s = HX83112A_TOUCH(dev);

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
    }
}

static void hx83112a_input_sync(DeviceState *dev)
{
    Hx83112aState *s = HX83112A_TOUCH(dev);

    uint32_t last = (s->queue_first + s->queue_len - 1) % QUEUE_SIZE;
    bool down = s->queue_len ? s->queue_down[last] : s->reported;

    /* The chip sees nothing while it is off */
    if (s->in_reset || (!s->pressed && !down)) {
        return;
    }
    hx83112a_queue(s);
    if (!timer_pending(s->timer)) {
        hx83112a_report(s);
    }
}

static const QemuInputHandler hx83112a_handler = {
    .name = "HX83112A touch screen",
    .mask = INPUT_EVENT_MASK_BTN | INPUT_EVENT_MASK_ABS,
    .event = hx83112a_input_event,
    .sync = hx83112a_input_sync,
};

static int hx83112a_event(I2CSlave *i2c, enum i2c_event event)
{
    Hx83112aState *s = HX83112A_TOUCH(i2c);

    if (s->in_reset && (event == I2C_START_SEND || event == I2C_START_RECV)) {
        return -1;
    }
    s->count = 0;
    return 0;
}

static uint8_t hx83112a_recv(I2CSlave *i2c)
{
    Hx83112aState *s = HX83112A_TOUCH(i2c);
    uint32_t n = s->count++;

    switch (s->command) {
    case CMD_READ:
        if (n % 4 == 0) {
            s->data = hx83112a_load(s, s->address + n);
        }
        return s->data >> (n % 4 * 8);
    case CMD_EVENTS:
        /* Reading them ends the interrupt */
        qemu_irq_raise(s->irq);
        s->unread = false;
        return n < EVENT_BYTES ? s->events[n] : 0;
    }
    return s->regs[(uint8_t)(s->command + n)];
}

static int hx83112a_send(I2CSlave *i2c, uint8_t data)
{
    Hx83112aState *s = HX83112A_TOUCH(i2c);
    uint32_t n = s->count++;

    if (n == 0) {
        s->command = data;
    } else if (s->command != CMD_ADDRESS) {
        s->regs[(uint8_t)(s->command + n - 1)] = data;
    } else if (n <= 4) {
        s->address = deposit32(s->address, (n - 1) * 8, 8, data);
    } else {
        n -= 5;
        s->data = deposit32(s->data, n % 4 * 8, 8, data);
        if (n % 4 == 3) {
            hx83112a_store(s, s->address + n - 3, s->data);
        }
    }
    return 0;
}

static void hx83112a_restart(Hx83112aState *s)
{
    memset(s->regs, 0, sizeof(s->regs));
    s->command = 0;
    s->count = s->address = s->data = s->mem_used = 0;
    s->queue_first = s->queue_len = 0;
    s->unread = false;
    s->reported = false;
    hx83112a_set_events(s, false, 0, 0);
    timer_del(s->timer);
}

static void hx83112a_set_reset(void *opaque, int n, int level)
{
    Hx83112aState *s = opaque;

    s->in_reset = !level;
    if (s->in_reset) {
        hx83112a_restart(s);
    }
}

static void hx83112a_reset_hold(Object *obj, ResetType type)
{
    hx83112a_restart(HX83112A_TOUCH(obj));
}

static void hx83112a_reset_exit(Object *obj, ResetType type)
{
    /* Idle level of the interrupt */
    qemu_irq_raise(HX83112A_TOUCH(obj)->irq);
}

static void hx83112a_realize(DeviceState *dev, Error **errp)
{
    Hx83112aState *s = HX83112A_TOUCH(dev);

    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, hx83112a_report, s);
    s->handler = qemu_input_handler_register(dev, &hx83112a_handler);
    qemu_input_handler_activate(s->handler);
}

static void hx83112a_unrealize(DeviceState *dev)
{
    Hx83112aState *s = HX83112A_TOUCH(dev);

    qemu_input_handler_unregister(s->handler);
    timer_free(s->timer);
}

static void hx83112a_init(Object *obj)
{
    Hx83112aState *s = HX83112A_TOUCH(obj);

    qdev_init_gpio_out(DEVICE(obj), &s->irq, 1);
    qdev_init_gpio_in(DEVICE(obj), hx83112a_set_reset, 1);
}

static const Property hx83112a_properties[] = {
    DEFINE_PROP_UINT32("width", Hx83112aState, width, 1080),
    DEFINE_PROP_UINT32("height", Hx83112aState, height, 2340),
};

static const VMStateDescription vmstate_hx83112a = {
    .name = TYPE_HX83112A_TOUCH,
    .version_id = 2,
    .minimum_version_id = 2,
    .fields = (const VMStateField[]) {
        VMSTATE_I2C_SLAVE(parent_obj, Hx83112aState),
        VMSTATE_TIMER_PTR(timer, Hx83112aState),
        VMSTATE_UINT8_ARRAY(regs, Hx83112aState, 256),
        VMSTATE_UINT8(command, Hx83112aState),
        VMSTATE_UINT32(count, Hx83112aState),
        VMSTATE_UINT32(address, Hx83112aState),
        VMSTATE_UINT32(data, Hx83112aState),
        VMSTATE_UINT32_ARRAY(mem_address, Hx83112aState, MEMORY_WORDS),
        VMSTATE_UINT32_ARRAY(mem_data, Hx83112aState, MEMORY_WORDS),
        VMSTATE_UINT32(mem_used, Hx83112aState),
        VMSTATE_UINT8_ARRAY(events, Hx83112aState, EVENT_BYTES),
        VMSTATE_BOOL(in_reset, Hx83112aState),
        VMSTATE_INT32(x, Hx83112aState),
        VMSTATE_INT32(y, Hx83112aState),
        VMSTATE_BOOL(pressed, Hx83112aState),
        VMSTATE_UINT16_ARRAY(queue_x, Hx83112aState, QUEUE_SIZE),
        VMSTATE_UINT16_ARRAY(queue_y, Hx83112aState, QUEUE_SIZE),
        VMSTATE_BOOL_ARRAY(queue_down, Hx83112aState, QUEUE_SIZE),
        VMSTATE_UINT32(queue_first, Hx83112aState),
        VMSTATE_UINT32(queue_len, Hx83112aState),
        VMSTATE_BOOL(unread, Hx83112aState),
        VMSTATE_BOOL(reported, Hx83112aState),
        VMSTATE_END_OF_LIST()
    }
};

static void hx83112a_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *ic = I2C_SLAVE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->desc = "Himax HX83112A touch controller";
    dc->realize = hx83112a_realize;
    dc->unrealize = hx83112a_unrealize;
    dc->vmsd = &vmstate_hx83112a;
    device_class_set_props(dc, hx83112a_properties);
    ic->event = hx83112a_event;
    ic->recv = hx83112a_recv;
    ic->send = hx83112a_send;
    rc->phases.hold = hx83112a_reset_hold;
    rc->phases.exit = hx83112a_reset_exit;
}

static const TypeInfo hx83112a_types[] = {
    {
        .name = TYPE_HX83112A_TOUCH,
        .parent = TYPE_I2C_SLAVE,
        .instance_size = sizeof(Hx83112aState),
        .instance_init = hx83112a_init,
        .class_init = hx83112a_class_init,
    },
};

DEFINE_TYPES(hx83112a_types)

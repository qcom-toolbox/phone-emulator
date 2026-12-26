/*
 * Sensors and notification light of the Xiaomi Redmi 2
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * InvenSense MPU6050 accelerometer and gyroscope, AKM AK09911 compass,
 * Lite-On LTR-559 light and proximity sensor, Awinic AW2013 LED driver.
 *
 * What the sensors measure are properties, in the phone's axes as Android has
 * them: x to the right, y up, z out of the display. At first the phone lies
 * still on its back in a lit room with nothing in front of it. The colour of
 * the light can be read. Registers are those which Linux drivers use.
 *
 * Linux drops a measurement that is exactly like the one before, but the
 * filters of Android need many to follow a movement. Real sensors are never
 * that exact, so there is some noise: always from the compass, which is seldom
 * on, and for a while after a change from the accelerometer, which always is.
 */

#include "qemu/osdep.h"
#include "hw/core/irq.h"
#include "hw/i2c/i2c.h"
#include "hw/misc/live_property.h"
#include "hw/misc/wt88047_sensors.h"
#include "migration/vmstate.h"
#include "qapi/qapi-builtin-type-infos.h"
#include "qapi/visitor.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qom/object.h"

#define MPU_SMPLRT_DIV          0x19
#define MPU_GYRO_CONFIG         0x1b
#define MPU_ACCEL_CONFIG        0x1c
#define MPU_INT_PIN_CFG         0x37
#define   INT_PIN_ACTIVE_LOW        BIT(7)
#define MPU_INT_ENABLE          0x38
#define MPU_INT_STATUS          0x3a
#define   INT_DATA_READY            BIT(0)
#define MPU_ACCEL               0x3b
#define MPU_TEMPERATURE         0x41
#define MPU_GYRO                0x43
#define MPU_GYRO_END            0x48
#define MPU_PWR_MGMT_1          0x6b
#define   PWR_RESET                 BIT(7)
#define   PWR_SLEEP                 BIT(6)
#define MPU_WHO_AM_I            0x75
#define MPU_NOISE_MS            3000
/* Interrupt less often than the chip could, to spare the host */
#define MPU_MIN_PERIOD_MS       5

#define AKM_WIA1                0x00
#define AKM_WIA2                0x01
#define AKM_ST1                 0x10
#define   ST1_DATA_READY            BIT(0)
#define AKM_DATA                0x11
#define AKM_CNTL3               0x32
#define   CNTL3_RESET               BIT(0)

#define LTR_ALS_CONTR           0x80
#define   ALS_CONTR_RESET           BIT(1)
#define   ALS_CONTR_ACTIVE          BIT(0)
#define LTR_PS_CONTR            0x81
#define   PS_CONTR_ACTIVE           BIT(1)
#define LTR_PART_ID             0x86
#define LTR_MANUFACTURER_ID     0x87
#define LTR_ALS_CH1             0x88
#define LTR_ALS_CH0             0x8a
#define LTR_STATUS              0x8c
#define   STATUS_PS_NEW             BIT(0)
#define   STATUS_PS_INTR            BIT(1)
#define   STATUS_ALS_NEW            BIT(2)
#define   STATUS_ALS_INTR           BIT(3)
#define LTR_PS_DATA             0x8d
#define LTR_LAST_DATA           0x8e
#define LTR_INTERRUPT           0x8f
#define   INTERRUPT_PS              BIT(0)
#define   INTERRUPT_ALS             BIT(1)
#define   INTERRUPT_ACTIVE_HIGH     BIT(2)
#define LTR_PS_THRES_UP         0x90
#define LTR_PS_THRES_LOW        0x92
#define LTR_ALS_THRES_UP        0x97
#define LTR_ALS_THRES_LOW       0x99
#define LTR_PERIOD_MS           100

#define AW_RESET                0x00
#define   AW_RESET_VALUE            0x55
#define   AW_CHIP_ID                0x33
#define AW_CONTROL              0x01
#define   AW_CONTROL_ENABLE         BIT(0)
#define AW_LED_ENABLE           0x30
#define AW_LED_PWM(n)           (0x34 + (n))

#define TYPE_WT88047_SENSOR "wt88047-sensor"
OBJECT_DECLARE_TYPE(SensorState, SensorClass, WT88047_SENSOR)

struct SensorState {
    I2CSlave parent_obj;

    qemu_irq irq;
    QEMUTimer *timer;
    uint8_t regs[256];
    uint8_t reg;
    bool have_reg;
    int32_t value[6];
    /* Not worth saving */
    int64_t changed_ms;
    int noise;                  /* 1 or -1 in every other measurement */
};

struct SensorClass {
    I2CSlaveClass parent_class;

    void (*reset)(uint8_t *regs);
    /* Returns false if the register keeps its value */
    bool (*write)(SensorState *s, uint8_t reg, uint8_t data);
    void (*written)(SensorState *s);
    /* After a register has been read */
    void (*was_read)(SensorState *s, uint8_t reg);
    void (*sample)(SensorState *s);
    /* Fill in the results of a measurement */
    void (*measure)(SensorState *s);
};

static void sensor_measure(SensorState *s)
{
    SensorClass *sc = WT88047_SENSOR_GET_CLASS(s);

    if (sc->measure) {
        sc->measure(s);
    }
}

static void sensor_reset_regs(SensorState *s)
{
    memset(s->regs, 0, sizeof(s->regs));
    WT88047_SENSOR_GET_CLASS(s)->reset(s->regs);
    sensor_measure(s);
    timer_del(s->timer);
}

static void sensor_sample(void *opaque)
{
    WT88047_SENSOR_GET_CLASS(opaque)->sample(opaque);
}

static int sensor_event(I2CSlave *i2c, enum i2c_event event)
{
    if (event == I2C_START_SEND) {
        WT88047_SENSOR(i2c)->have_reg = false;
    }
    return 0;
}

static uint8_t sensor_recv(I2CSlave *i2c)
{
    SensorState *s = WT88047_SENSOR(i2c);
    SensorClass *sc = WT88047_SENSOR_GET_CLASS(s);
    uint8_t reg = s->reg++;
    uint8_t data = s->regs[reg];

    if (sc->was_read) {
        sc->was_read(s, reg);
    }
    return data;
}

static int sensor_send(I2CSlave *i2c, uint8_t data)
{
    SensorState *s = WT88047_SENSOR(i2c);
    SensorClass *sc = WT88047_SENSOR_GET_CLASS(s);

    if (!s->have_reg) {
        s->reg = data;
        s->have_reg = true;
        return 0;
    }
    if (sc->write(s, s->reg, data)) {
        s->regs[s->reg] = data;
        if (sc->written) {
            sc->written(s);
        }
    }
    s->reg++;
    return 0;
}

static void sensor_changed(Object *obj, const LiveProperty *prop)
{
    SensorState *s = WT88047_SENSOR(obj);
    SensorClass *sc = WT88047_SENSOR_GET_CLASS(s);

    s->changed_ms = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);
    sensor_measure(s);
    if (sc->written) {
        sc->written(s);
    }
}

#define SENSOR_VALUE(n) offsetof(SensorState, value[n])

/* Accelerometer and gyroscope; the chip is on the back of the board */

static const LiveProperty mpu6050_live[] = {
    { "acceleration-x", "In thousandths of g",
      SENSOR_VALUE(0), -16000, 16000, 0 },
    { "acceleration-y", "In thousandths of g",
      SENSOR_VALUE(1), -16000, 16000, 0 },
    { "acceleration-z", "In thousandths of g; 1000 on its back",
      SENSOR_VALUE(2), -16000, 16000, 1000 },
    { "rotation-x", "In degrees per second", SENSOR_VALUE(3), -2000, 2000, 0 },
    { "rotation-y", "In degrees per second", SENSOR_VALUE(4), -2000, 2000, 0 },
    { "rotation-z", "In degrees per second", SENSOR_VALUE(5), -2000, 2000, 0 },
};

static void mpu6050_measure(SensorState *s)
{
    static const int sign[3] = { -1, 1, -1 };
    /* The ranges go from 2 to 16 g, and from 250 to 2000 degrees/s */
    int g = 16384 >> extract32(s->regs[MPU_ACCEL_CONFIG], 3, 2);
    int turn = 250 << extract32(s->regs[MPU_GYRO_CONFIG], 3, 2);

    for (int i = 0; i < 3; i++) {
        int a = sign[i] * s->value[i] * g / 1000 + s->noise * 8;
        int r = sign[i] * s->value[3 + i] * 32768 / turn;

        stw_be_p(&s->regs[MPU_ACCEL + 2 * i], MIN(MAX(a, -32768), 32767));
        stw_be_p(&s->regs[MPU_GYRO + 2 * i], MIN(MAX(r, -32768), 32767));
    }
}

static void mpu6050_reset(uint8_t *regs)
{
    regs[MPU_WHO_AM_I] = 0x68;
    regs[MPU_PWR_MGMT_1] = PWR_SLEEP;
    regs[MPU_INT_STATUS] = INT_DATA_READY;
    /* 25 degrees: 340 for each degree above 36.53 */
    stw_be_p(&regs[MPU_TEMPERATURE], -3920);
}

static bool mpu6050_write(SensorState *s, uint8_t reg, uint8_t data)
{
    if (reg == MPU_PWR_MGMT_1 && (data & PWR_RESET)) {
        sensor_reset_regs(s);
        return false;
    }
    return reg != MPU_WHO_AM_I &&
           (reg < MPU_INT_STATUS || reg > MPU_GYRO_END);
}

static void mpu6050_was_read(SensorState *s, uint8_t reg)
{
    if (reg == MPU_ACCEL + 5 &&
        qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) - s->changed_ms < MPU_NOISE_MS) {
        s->noise = s->noise > 0 ? -1 : 1;
        mpu6050_measure(s);
    }
}

static void mpu6050_written(SensorState *s)
{
    mpu6050_measure(s);
    if (!(s->regs[MPU_INT_ENABLE] & INT_DATA_READY) ||
        (s->regs[MPU_PWR_MGMT_1] & PWR_SLEEP)) {
        timer_del(s->timer);
    } else if (!timer_pending(s->timer)) {
        timer_mod(s->timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) +
                            MPU_MIN_PERIOD_MS);
    }
}

static void mpu6050_sample(SensorState *s)
{
    int active = !(s->regs[MPU_INT_PIN_CFG] & INT_PIN_ACTIVE_LOW);

    qemu_set_irq(s->irq, active);
    qemu_set_irq(s->irq, !active);
    timer_mod(s->timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) +
                        MAX(s->regs[MPU_SMPLRT_DIV] + 1, MPU_MIN_PERIOD_MS));
}

/* Compass; at first a field of about 48 uT that points north and down */

static const LiveProperty ak09911_live[] = {
    { "magnetic-x", "In nanotesla", SENSOR_VALUE(0), -4900000, 4900000, 0 },
    { "magnetic-y", "In nanotesla", SENSOR_VALUE(1), -4900000, 4900000,
      24000 },
    { "magnetic-z", "In nanotesla", SENSOR_VALUE(2), -4900000, 4900000,
      -42000 },
};

static void ak09911_measure(SensorState *s)
{
    stw_le_p(&s->regs[AKM_DATA], s->value[1] / 600 + s->noise);
    stw_le_p(&s->regs[AKM_DATA + 2], s->value[0] / 600 + s->noise);
    stw_le_p(&s->regs[AKM_DATA + 4], -s->value[2] / 600 + s->noise);
}

static void ak09911_was_read(SensorState *s, uint8_t reg)
{
    if (reg == AKM_DATA + 5) {
        s->noise = s->noise > 0 ? -1 : 1;
        ak09911_measure(s);
    }
}

static void ak09911_reset(uint8_t *regs)
{
    regs[AKM_WIA1] = 0x48;
    regs[AKM_WIA2] = 0x05;
    regs[AKM_ST1] = ST1_DATA_READY;
}

static bool ak09911_write(SensorState *s, uint8_t reg, uint8_t data)
{
    if (reg == AKM_CNTL3 && (data & CNTL3_RESET)) {
        sensor_reset_regs(s);
        return false;
    }
    return reg >= AKM_CNTL3 - 2 && reg <= AKM_CNTL3;
}

/* Light and proximity */

static const LiveProperty ltr559_live[] = {
    { "light", "In lux", SENSOR_VALUE(0), 0, 100000, 421 },
    { "proximity", "What the sensor's light meets: 0 is nothing, and the "
      "Redmi 2 switches its display off above 250",
      SENSOR_VALUE(1), 0, 2047, 0 },
};

/*
 * A light source with little infrared, which channel 1 measures. The driver
 * computes 1.7743 * channel 0 + 1.1059 * channel 1 from that.
 */
static void ltr559_measure(SensorState *s)
{
    int visible = (s->value[0] * 1000LL + 1053) / 2106;

    stw_le_p(&s->regs[LTR_ALS_CH0], visible);
    stw_le_p(&s->regs[LTR_ALS_CH1], visible * 3 / 10);
    stw_le_p(&s->regs[LTR_PS_DATA], s->value[1]);
}

static void ltr559_reset(uint8_t *regs)
{
    regs[LTR_PART_ID] = 0x92;
    regs[LTR_MANUFACTURER_ID] = 0x05;
    regs[LTR_STATUS] = STATUS_PS_NEW | STATUS_ALS_NEW;
    stw_le_p(&regs[LTR_PS_THRES_UP], 0x7ff);
    stw_le_p(&regs[LTR_ALS_THRES_UP], 0xffff);
}

static void ltr559_update(SensorState *s)
{
    bool raised = s->regs[LTR_STATUS] & (STATUS_PS_INTR | STATUS_ALS_INTR);

    qemu_set_irq(s->irq, raised ==
                 !!(s->regs[LTR_INTERRUPT] & INTERRUPT_ACTIVE_HIGH));
}

static bool ltr559_outside(SensorState *s, int data, int up, int low)
{
    return lduw_le_p(&s->regs[data]) > lduw_le_p(&s->regs[up]) ||
           lduw_le_p(&s->regs[data]) < lduw_le_p(&s->regs[low]);
}

/* Which interrupts the next measurement will raise */
static uint8_t ltr559_due(SensorState *s)
{
    uint8_t due = 0;

    if ((s->regs[LTR_INTERRUPT] & INTERRUPT_PS) &&
        (s->regs[LTR_PS_CONTR] & PS_CONTR_ACTIVE) &&
        ltr559_outside(s, LTR_PS_DATA, LTR_PS_THRES_UP, LTR_PS_THRES_LOW)) {
        due |= STATUS_PS_INTR;
    }
    if ((s->regs[LTR_INTERRUPT] & INTERRUPT_ALS) &&
        (s->regs[LTR_ALS_CONTR] & ALS_CONTR_ACTIVE) &&
        ltr559_outside(s, LTR_ALS_CH0, LTR_ALS_THRES_UP, LTR_ALS_THRES_LOW)) {
        due |= STATUS_ALS_INTR;
    }
    return due;
}

static void ltr559_written(SensorState *s)
{
    ltr559_update(s);
    if (!ltr559_due(s)) {
        timer_del(s->timer);
    } else if (!timer_pending(s->timer)) {
        timer_mod(s->timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) +
                            LTR_PERIOD_MS);
    }
}

static void ltr559_sample(SensorState *s)
{
    s->regs[LTR_STATUS] |= ltr559_due(s);
    ltr559_update(s);
}

static void ltr559_was_read(SensorState *s, uint8_t reg)
{
    if (reg == LTR_STATUS) {
        s->regs[LTR_STATUS] &= ~(STATUS_PS_INTR | STATUS_ALS_INTR);
        ltr559_written(s);
    }
}

static bool ltr559_write(SensorState *s, uint8_t reg, uint8_t data)
{
    if (reg == LTR_ALS_CONTR && (data & ALS_CONTR_RESET)) {
        sensor_reset_regs(s);
        ltr559_update(s);
        return false;
    }
    return reg < LTR_PART_ID || reg > LTR_LAST_DATA;
}

/* Notification light */

static void aw2013_reset(uint8_t *regs)
{
    regs[AW_RESET] = AW_CHIP_ID;
}

static bool aw2013_write(SensorState *s, uint8_t reg, uint8_t data)
{
    if (reg == AW_RESET) {
        if (data == AW_RESET_VALUE) {
            sensor_reset_regs(s);
        }
        return false;
    }
    return true;
}

/* Red, green and blue, 8 bits each */
static void aw2013_get_color(Object *obj, Visitor *v, const char *name,
                             void *opaque, Error **errp)
{
    uint8_t *regs = WT88047_SENSOR(obj)->regs;
    uint32_t color = 0;

    for (int i = 0; i < 3; i++) {
        bool on = (regs[AW_CONTROL] & AW_CONTROL_ENABLE) &&
                  (regs[AW_LED_ENABLE] & BIT(i));

        color = color << 8 | (on ? regs[AW_LED_PWM(i)] : 0);
    }
    visit_type_uint32(v, name, &color, errp);
}

static void sensor_reset_hold(Object *obj, ResetType type)
{
    SensorState *s = WT88047_SENSOR(obj);

    sensor_reset_regs(s);
    s->reg = 0;
    s->have_reg = false;
}

/* The interrupt line of the light sensor is high while it is idle */
static void ltr559_reset_exit(Object *obj, ResetType type)
{
    ltr559_update(WT88047_SENSOR(obj));
}

static void sensor_init(Object *obj)
{
    SensorState *s = WT88047_SENSOR(obj);

    qdev_init_gpio_out(DEVICE(obj), &s->irq, 1);
    s->timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, sensor_sample, s);
}

static void sensor_finalize(Object *obj)
{
    timer_free(WT88047_SENSOR(obj)->timer);
}

static const VMStateDescription vmstate_sensor = {
    .name = TYPE_WT88047_SENSOR,
    .version_id = 2,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_I2C_SLAVE(parent_obj, SensorState),
        VMSTATE_TIMER_PTR(timer, SensorState),
        VMSTATE_UINT8_ARRAY(regs, SensorState, 256),
        VMSTATE_UINT8(reg, SensorState),
        VMSTATE_BOOL(have_reg, SensorState),
        VMSTATE_INT32_ARRAY_V(value, SensorState, 6, 2),
        VMSTATE_END_OF_LIST()
    }
};

static void sensor_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *ic = I2C_SLAVE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->vmsd = &vmstate_sensor;
    rc->phases.hold = sensor_reset_hold;
    ic->event = sensor_event;
    ic->recv = sensor_recv;
    ic->send = sensor_send;
}

static void mpu6050_class_init(ObjectClass *klass, const void *data)
{
    SensorClass *sc = WT88047_SENSOR_CLASS(klass);

    DEVICE_CLASS(klass)->desc = "InvenSense MPU6050 motion sensor";
    sc->reset = mpu6050_reset;
    sc->write = mpu6050_write;
    sc->written = mpu6050_written;
    sc->sample = mpu6050_sample;
    sc->measure = mpu6050_measure;
    sc->was_read = mpu6050_was_read;
    live_properties_add(klass, mpu6050_live, ARRAY_SIZE(mpu6050_live),
                        sensor_changed);
}

static void ak09911_class_init(ObjectClass *klass, const void *data)
{
    SensorClass *sc = WT88047_SENSOR_CLASS(klass);

    DEVICE_CLASS(klass)->desc = "AKM AK09911 compass";
    sc->reset = ak09911_reset;
    sc->write = ak09911_write;
    sc->measure = ak09911_measure;
    sc->was_read = ak09911_was_read;
    live_properties_add(klass, ak09911_live, ARRAY_SIZE(ak09911_live),
                        sensor_changed);
}

static void ltr559_class_init(ObjectClass *klass, const void *data)
{
    SensorClass *sc = WT88047_SENSOR_CLASS(klass);

    DEVICE_CLASS(klass)->desc = "Lite-On LTR-559 light and proximity sensor";
    sc->reset = ltr559_reset;
    sc->write = ltr559_write;
    sc->written = ltr559_written;
    sc->was_read = ltr559_was_read;
    sc->sample = ltr559_sample;
    sc->measure = ltr559_measure;
    live_properties_add(klass, ltr559_live, ARRAY_SIZE(ltr559_live),
                        sensor_changed);
    RESETTABLE_CLASS(klass)->phases.exit = ltr559_reset_exit;
}

static void aw2013_class_init(ObjectClass *klass, const void *data)
{
    SensorClass *sc = WT88047_SENSOR_CLASS(klass);

    DEVICE_CLASS(klass)->desc = "Awinic AW2013 LED driver";
    sc->reset = aw2013_reset;
    sc->write = aw2013_write;
    object_class_property_add(klass, "color", "uint32", &uint32_type_info,
                              aw2013_get_color, NULL, NULL, NULL);
    object_class_property_set_description(klass, "color",
                                          "Red, green and blue (0xrrggbb)");
}

static void mpu6050_init(Object *obj)
{
    live_properties_init(obj, mpu6050_live, ARRAY_SIZE(mpu6050_live));
}

static void ak09911_init(Object *obj)
{
    live_properties_init(obj, ak09911_live, ARRAY_SIZE(ak09911_live));
}

static void ltr559_init(Object *obj)
{
    live_properties_init(obj, ltr559_live, ARRAY_SIZE(ltr559_live));
}

static const TypeInfo sensor_types[] = {
    {
        .name = TYPE_WT88047_SENSOR,
        .parent = TYPE_I2C_SLAVE,
        .instance_size = sizeof(SensorState),
        .instance_init = sensor_init,
        .instance_finalize = sensor_finalize,
        .class_size = sizeof(SensorClass),
        .class_init = sensor_class_init,
        .abstract = true,
    }, {
        .name = TYPE_MPU6050,
        .parent = TYPE_WT88047_SENSOR,
        .instance_init = mpu6050_init,
        .class_init = mpu6050_class_init,
    }, {
        .name = TYPE_AK09911,
        .parent = TYPE_WT88047_SENSOR,
        .instance_init = ak09911_init,
        .class_init = ak09911_class_init,
    }, {
        .name = TYPE_LTR559,
        .parent = TYPE_WT88047_SENSOR,
        .instance_init = ltr559_init,
        .class_init = ltr559_class_init,
    }, {
        .name = TYPE_AW2013,
        .parent = TYPE_WT88047_SENSOR,
        .class_init = aw2013_class_init,
    },
};

DEFINE_TYPES(sensor_types)

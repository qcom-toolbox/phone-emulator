/*
 * Qualcomm PM8916 power management chip
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Models the power-on (PON) block, which reports the keys and decides what
 * happens when the SoC drops PS_HOLD, and measurements by the ADC of voltages
 * and of the temperature of the chip.
 * Everything else is plain storage: regulators, clock, charger, pins and
 * PMIC interrupts have no effect.
 *
 * Register layout from Little Kernel (dev/pmic/pm8x41) and the mainline
 * Linux device tree (pm8916.dtsi).
 */

#include "qemu/osdep.h"
#include "hw/misc/pm8916.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/misc/live_property.h"
#include "migration/vmstate.h"
#include "qemu/bitops.h"
#include "qemu/cutils.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "system/runstate.h"
#include "system/rtc.h"
#include "system/system.h"
#include "qemu/timer.h"

/* Offsets common to all peripherals */
#define PERIPH_TYPE             0x04
#define PERIPH_SUBTYPE          0x05

/* Interrupts of a peripheral, one bit each */
#define INT_RT_STS              0x10
#define INT_SET_TYPE            0x11    /* 1: edge, 0: level */
#define INT_POLARITY_HIGH       0x12
#define INT_POLARITY_LOW        0x13
#define INT_LATCHED_CLR         0x14
#define INT_EN_SET              0x15
#define INT_EN_CLR              0x16
#define INT_LATCHED_STS         0x18

#define REVID                   0x0100
#define REVID_REV_MAJOR         0x0103

#define PON                     0x0800
#define PON_REASON1             0x0808
#define PON_WARM_RESET_REASON1  0x080a
#define PON_POFF_REASON1        0x080c
#define PON_RT_STS              0x0810
#define PON_PS_HOLD_RESET_CTL   0x085a
#define PON_PS_HOLD_RESET_CTL2  0x085b
#define PON_SOFT_RB_SPARE       0x088f

#define CHG_BAT_IF              0x012
#define BAT_IF_PRESENT          BIT(0)
#define BAT_IF_TEMP_OK          BIT(1)
#define CHG_USB                 0x013
#define CHG_USB_VALID           BIT(1)

#define RTC_WDATA               0x6040
#define RTC_EN_CTL              0x6046
#define RTC_RDATA               0x6048
#define ALARM                   0x061
#define ALARM_VALUE             0x6140
#define ALARM_EN_CTL            0x6146
#define ALARM_EN                BIT(7)
#define ALARM_IRQ               BIT(1)

#define VADC_REVISION2          0x3101
#define VADC_STATUS             0x3108
#define VADC_CHANNEL            0x3148
#define VADC_CONV_REQ           0x3152
#define VADC_DATA_LSB           0x3160
#define VADC_DATA_MSB           0x3161

#define VADC_STATUS_DONE        BIT(0)
#define VADC_CONV_REQ_START     BIT(7)
/* The converter maps 0 V to 1.8 V onto this range */
#define VADC_CODE_MIN           0x6000
#define VADC_CODE_MAX           0xa800
#define VADC_FULL_SCALE_UV      1800000

#define PON_REASON_HARD_RESET   BIT(0)
#define PON_REASON_PON1         BIT(5)
#define PON_REASON_KPDPWR       BIT(7)
#define PON_REASON_PS_HOLD      BIT(1)

#define RT_STS_KPDPWR           0
#define RT_STS_RESIN            1

#define RESET_EN                BIT(7)
#define RESET_TYPE_MASK         0xf
#define RESET_TYPE_WARM         1
#define RESET_TYPE_SHUTDOWN     4
#define RESET_TYPE_HARD         7

const uint16_t pm8916_periphs[] = {
    /* Slave 0: revision, power-on, charger, battery, ADC, clock */
    0x001, 0x008, 0x010, 0x012, 0x013, 0x016, 0x024, 0x031, 0x040, 0x060,
    0x061, 0x070,
    /* Slave 0: multi-purpose pins and GPIOs */
    0x0a0, 0x0a1, 0x0a2, 0x0a3, 0x0c0, 0x0c1, 0x0c2, 0x0c3,
    /* Slave 1: switching regulators, then linear regulators */
    0x114, 0x115, 0x116, 0x117, 0x118, 0x119, 0x11a, 0x11b, 0x11c, 0x11d,
    0x11e, 0x11f,
    0x140, 0x141, 0x142, 0x143, 0x144, 0x145, 0x146, 0x147, 0x148, 0x149,
    0x14a, 0x14b, 0x14c, 0x14d, 0x14e, 0x14f, 0x150, 0x151,
    /* Slave 1: PWM, vibrator, audio codec */
    0x1bc, 0x1c0, 0x1f0, 0x1f1,
};
const int pm8916_num_periphs = ARRAY_SIZE(pm8916_periphs);

static const LiveProperty pm8916_live[] = {
    { "usb-cable", "A cable with power is plugged in",
      offsetof(Pm8916State, usb_present), 0, 1, 1, .boolean = true },
    { "battery-microvolts", "Voltage of the battery",
      offsetof(Pm8916State, vbat_uv), 0, 5000000, 3800000 },
    /* The chip protects itself from 105 degrees on, which is not modelled */
    { "temperature", "Temperature of the chip in degrees Celsius",
      offsetof(Pm8916State, temperature), -30, 100, 37 },
};

/*
 * Type and subtype of the peripherals. The types are those which Linux's
 * drivers and the Redmi 2's boot loader tell apart. The subtypes of the
 * regulators, pins and LPG are plausible values, not read from a chip.
 */
static const struct {
    uint16_t first;
    uint16_t last;
    uint8_t type;
    uint8_t subtype;
} pm8916_periph_types[] = {
    { 0x001, 0x001, 0x51, 0x0b },           /* Revision */
    { 0x008, 0x008, 0x01, 0x01 },           /* Power-on */
    { 0x010, 0x010, 0x02, 0x15 },           /* Charger */
    { 0x012, 0x012, 0x02, 0x16 },           /* Charger: battery interface */
    { 0x013, 0x013, 0x02, 0x17 },           /* Charger: USB path */
    { 0x016, 0x016, 0x02, 0x18 },           /* Charger: miscellaneous */
    { 0x024, 0x024, 0x09, 0x08 },           /* Temperature alarm */
    { 0x031, 0x031, 0x08, 0x01 },           /* ADC */
    { 0x060, 0x060, 0x07, 0x01 },           /* Clock */
    { 0x061, 0x061, 0x07, 0x03 },           /* Alarm */
    { 0x070, 0x070, 0x16, 0x00 },           /* Power sequencer */
    { 0x0a0, 0x0a3, 0x11, 0x02 },           /* Multi-purpose pins */
    { 0x0c0, 0x0c3, 0x10, 0x01 },           /* GPIOs */
    { 0x140, 0x142, 0x21, 0x15 },           /* LDO 1-3, NMOS */
    { 0x143, 0x151, 0x21, 0x0a },           /* LDO 4-18 */
    { 0x1bc, 0x1bc, 0x13, 0x0b },           /* PWM */
    { 0x1c0, 0x1c0, 0x15, 0x01 },           /* Vibrator */
    { 0x1f0, 0x1f0, 0x23, 0x01 },           /* Audio codec, digital part */
    { 0x1f1, 0x1f1, 0x23, 0x09 },           /* Audio codec, analog part */
};

/* Each switching regulator has a control, a power stage and a clock part */
static const uint8_t pm8916_smps_types[3][2] = {
    { 0x22, 0x0d }, { 0x22, 0x0e }, { 0x1d, 0x19 },
};

static void pm8916_set_type(Pm8916State *s, unsigned periph, uint8_t type,
                            uint8_t subtype)
{
    uint8_t *regs = &s->regs[periph >> 8][(periph & 0xff) << 8];

    regs[PERIPH_TYPE] = type;
    regs[PERIPH_SUBTYPE] = subtype;
}

static void pm8916_set_types(Pm8916State *s)
{
    for (int i = 0; i < ARRAY_SIZE(pm8916_periph_types); i++) {
        for (unsigned p = pm8916_periph_types[i].first;
             p <= pm8916_periph_types[i].last; p++) {
            pm8916_set_type(s, p, pm8916_periph_types[i].type,
                            pm8916_periph_types[i].subtype);
        }
    }
    for (int i = 0; i < 12; i++) {
        pm8916_set_type(s, 0x114 + i, pm8916_smps_types[i % 3][0],
                        pm8916_smps_types[i % 3][1]);
    }
}

void pm8916_set_irq_func(Pm8916State *s, Pm8916IrqFunc *func, void *opaque)
{
    s->irq_func = func;
    s->irq_opaque = opaque;
}

/* Latch interrupts, and pass on those that are new */
static void pm8916_latch(Pm8916State *s, uint16_t periph, uint8_t mask)
{
    uint8_t *regs = &s->regs[periph >> 8][(periph & 0xff) << 8];

    mask &= regs[INT_EN_SET] & ~regs[INT_LATCHED_STS];
    if (mask) {
        regs[INT_LATCHED_STS] |= mask;
        if (s->irq_func) {
            s->irq_func(s->irq_opaque, periph, mask);
        }
    }
}

static void pm8916_check_levels(Pm8916State *s, uint16_t periph)
{
    uint8_t *regs = &s->regs[periph >> 8][(periph & 0xff) << 8];

    pm8916_latch(s, periph, ~regs[INT_SET_TYPE] &
                 ((regs[INT_RT_STS] & regs[INT_POLARITY_HIGH]) |
                  (~regs[INT_RT_STS] & regs[INT_POLARITY_LOW])));
}

static void pm8916_set_status(Pm8916State *s, uint16_t periph, uint8_t mask,
                              bool level)
{
    uint8_t *regs = &s->regs[periph >> 8][(periph & 0xff) << 8];
    uint8_t now = level ? regs[INT_RT_STS] | mask : regs[INT_RT_STS] & ~mask;
    uint8_t changed = now ^ regs[INT_RT_STS];

    regs[INT_RT_STS] = now;
    pm8916_latch(s, periph, changed & regs[INT_SET_TYPE] &
                 ((now & regs[INT_POLARITY_HIGH]) |
                  (~now & regs[INT_POLARITY_LOW])));
    pm8916_check_levels(s, periph);
}

static uint32_t pm8916_rtc(Pm8916State *s)
{
    struct tm tm;

    qemu_get_timedate(&tm, s->rtc_offset);
    return mktimegm(&tm);
}

static void pm8916_alarm_update(Pm8916State *s)
{
    int32_t left = ldl_le_p(&s->regs[0][ALARM_VALUE]) - pm8916_rtc(s);

    if (!(s->regs[0][ALARM_EN_CTL] & ALARM_EN)) {
        timer_del(s->alarm);
        pm8916_set_status(s, ALARM, ALARM_IRQ, false);
    } else if (left <= 0) {
        pm8916_set_status(s, ALARM, ALARM_IRQ, true);
    } else {
        pm8916_set_status(s, ALARM, ALARM_IRQ, false);
        timer_mod(s->alarm, qemu_clock_get_ms(rtc_clock) + left * 1000LL);
    }
}

static void pm8916_alarm(void *opaque)
{
    pm8916_alarm_update(opaque);
}

uint8_t pm8916_read(Pm8916State *s, unsigned sid, uint16_t addr)
{
    if (sid == 0 && addr >= RTC_RDATA && addr < RTC_RDATA + 4) {
        return pm8916_rtc(s) >> (addr - RTC_RDATA) * 8;
    }
    return s->regs[sid][addr];
}

static void pm8916_adc_convert(Pm8916State *s)
{
    uint8_t channel = s->regs[0][VADC_CHANNEL];
    uint32_t uv = 0;
    uint16_t code;

    switch (channel) {
    case 6:                                 /* Battery, divided by 3 */
    case 7:                                 /* System supply, divided by 3 */
        uv = s->vbat_uv / 3;
        break;
    case 8:                                 /* The chip: 2 mV per kelvin */
        uv = s->temperature * 2000 + 546300;
        break;
    case 9:
        uv = 625000;
        break;
    case 10:
        uv = 1250000;
        break;
    case 14:                                /* Ground */
        break;
    case 15:                                /* Supply of the converter */
        uv = VADC_FULL_SCALE_UV;
        break;
    case 17:                                /* MPP2: board identification */
        uv = s->board_id_uv;
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "%s: unimplemented ADC channel %u\n",
                      TYPE_PM8916, channel);
        break;
    }
    code = VADC_CODE_MIN + (uint64_t)MIN(uv, VADC_FULL_SCALE_UV) *
           (VADC_CODE_MAX - VADC_CODE_MIN) / VADC_FULL_SCALE_UV;
    s->regs[0][VADC_DATA_LSB] = code;
    s->regs[0][VADC_DATA_MSB] = code >> 8;
    s->regs[0][VADC_STATUS] = VADC_STATUS_DONE;
}

void pm8916_write(Pm8916State *s, unsigned sid, uint16_t addr, uint8_t val)
{
    unsigned offset = addr & 0xff;
    uint8_t *regs = &s->regs[sid][addr & 0xff00];

    switch (offset) {
    case INT_SET_TYPE:
    case INT_POLARITY_HIGH:
    case INT_POLARITY_LOW:
        regs[offset] = val;
        return;
    case INT_LATCHED_CLR:
        regs[INT_LATCHED_STS] &= ~val;
        pm8916_check_levels(s, sid << 8 | addr >> 8);
        return;
    case INT_EN_SET:
        regs[INT_EN_SET] |= val;
        regs[INT_EN_CLR] = regs[INT_EN_SET];
        pm8916_check_levels(s, sid << 8 | addr >> 8);
        return;
    case INT_EN_CLR:
        regs[INT_EN_SET] &= ~val;
        regs[INT_EN_CLR] = regs[INT_EN_SET];
        return;
    }
    if (offset < 0x08 || (offset >= 0x10 && offset < 0x40) ||
        (sid == 0 && addr >= PON_REASON1 && addr < PON_RT_STS)) {
        qemu_log_mask(LOG_UNIMP,
                      "%s: write to read-only or interrupt register "
                      "%u:0x%04x, value 0x%02x\n",
                      TYPE_PM8916, sid, addr, val);
        return;
    }
    if (sid == 0 && addr == VADC_CONV_REQ) {
        if (val & VADC_CONV_REQ_START) {
            pm8916_adc_convert(s);
        }
        return;
    }
    if (sid == 0 && addr >= RTC_WDATA && addr < RTC_WDATA + 4) {
        uint32_t now = pm8916_rtc(s);

        s->rtc_offset += (int64_t)deposit32(now, (addr - RTC_WDATA) * 8, 8,
                                            val) - now;
    }
    s->regs[sid][addr] = val;
    if (sid == 0 && ((addr >= RTC_WDATA && addr < RTC_WDATA + 4) ||
                     (addr >= ALARM_VALUE && addr < ALARM_VALUE + 4) ||
                     addr == ALARM_EN_CTL)) {
        pm8916_alarm_update(s);
    }
}

static void pm8916_changed(Object *obj, const LiveProperty *prop)
{
    Pm8916State *s = PM8916(obj);

    pm8916_set_status(s, CHG_USB, CHG_USB_VALID, s->usb_present);
}

static void pm8916_set_ps_hold(void *opaque, int n, int level)
{
    Pm8916State *s = opaque;
    uint8_t ctl = s->regs[0][PON_PS_HOLD_RESET_CTL];

    if (s->ps_hold && !level) {
        /* Without a configured reset, losing PS_HOLD is taken as power off */
        s->reset_type = s->regs[0][PON_PS_HOLD_RESET_CTL2] & RESET_EN ?
                        ctl & RESET_TYPE_MASK : RESET_TYPE_SHUTDOWN;
        switch (s->reset_type) {
        case RESET_TYPE_WARM:
        case RESET_TYPE_HARD:
            qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
            break;
        default:
            qemu_log_mask(LOG_UNIMP, "%s: PS_HOLD reset type %u\n",
                          TYPE_PM8916, s->reset_type);
            /* fall through */
        case RESET_TYPE_SHUTDOWN:
            qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
            break;
        }
    }
    s->ps_hold = level;
}

static void pm8916_set_pwrkey(void *opaque, int n, int level)
{
    Pm8916State *s = opaque;

    s->keys = deposit32(s->keys, RT_STS_KPDPWR, 1, !!level);
    pm8916_set_status(s, PON >> 8, BIT(RT_STS_KPDPWR), level);
}

static void pm8916_set_resin(void *opaque, int n, int level)
{
    Pm8916State *s = opaque;

    s->keys = deposit32(s->keys, RT_STS_RESIN, 1, !!level);
    pm8916_set_status(s, PON >> 8, BIT(RT_STS_RESIN), level);
}

static void pm8916_reset_hold(Object *obj, ResetType type)
{
    Pm8916State *s = PM8916(obj);
    /* Software keeps the reboot reason here, so it survives resets */
    uint8_t spare = s->regs[0][PON_SOFT_RB_SPARE];

    if (s->reset_type != RESET_TYPE_WARM) {
        memset(s->regs, 0, sizeof(s->regs));
        s->regs[0][PON_SOFT_RB_SPARE] = spare;
        s->regs[0][REVID_REV_MAJOR] = 2;
        pm8916_set_types(s);
        s->regs[0][VADC_REVISION2] = 1;
        s->regs[0][RTC_EN_CTL] = BIT(7);        /* Kept by the battery */
        s->regs[0][PON_RT_STS] = s->keys;
        s->regs[0][CHG_BAT_IF << 8 | INT_RT_STS] = BAT_IF_PRESENT |
                                                   BAT_IF_TEMP_OK;
        s->regs[0][CHG_USB << 8 | INT_RT_STS] =
            s->usb_present ? CHG_USB_VALID : 0;
        timer_del(s->alarm);
    }
    s->regs[0][PON_WARM_RESET_REASON1] = 0;
    switch (s->reset_type) {
    case RESET_TYPE_WARM:
        s->regs[0][PON_WARM_RESET_REASON1] = PON_REASON_PS_HOLD;
        break;
    case RESET_TYPE_HARD:
        s->regs[0][PON_REASON1] = PON_REASON_HARD_RESET;
        s->regs[0][PON_POFF_REASON1] = PON_REASON_PS_HOLD;
        break;
    default:
        /* Started by its power button if that is held, else by a pin */
        s->regs[0][PON_REASON1] = s->keys & BIT(RT_STS_KPDPWR) ?
                                  PON_REASON_KPDPWR : PON_REASON_PON1;
        break;
    }
    s->reset_type = 0;
    s->ps_hold = true;
}

static void pm8916_init(Object *obj)
{
    DeviceState *dev = DEVICE(obj);

    PM8916(obj)->alarm = timer_new_ms(rtc_clock, pm8916_alarm, obj);
    live_properties_init(obj, pm8916_live, ARRAY_SIZE(pm8916_live));
    qdev_init_gpio_in_named(dev, pm8916_set_pwrkey, PM8916_PWRKEY, 1);
    qdev_init_gpio_in_named(dev, pm8916_set_resin, PM8916_RESIN, 1);
    qdev_init_gpio_in_named(dev, pm8916_set_ps_hold, PM8916_PS_HOLD, 1);
}

static void pm8916_finalize(Object *obj)
{
    timer_free(PM8916(obj)->alarm);
}

static const VMStateDescription vmstate_pm8916 = {
    .name = TYPE_PM8916,
    .version_id = 3,
    .minimum_version_id = 2,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8_2DARRAY(regs, Pm8916State, PM8916_NUM_SIDS, 0x10000),
        VMSTATE_UINT8(keys, Pm8916State),
        VMSTATE_BOOL(ps_hold, Pm8916State),
        VMSTATE_UINT8(reset_type, Pm8916State),
        VMSTATE_INT64(rtc_offset, Pm8916State),
        VMSTATE_TIMER_PTR(alarm, Pm8916State),
        VMSTATE_INT32_V(usb_present, Pm8916State, 3),
        VMSTATE_INT32_V(vbat_uv, Pm8916State, 3),
        VMSTATE_INT32_V(temperature, Pm8916State, 3),
        VMSTATE_END_OF_LIST()
    }
};

static const Property pm8916_properties[] = {
    DEFINE_PROP_UINT32("board-id-microvolts", Pm8916State, board_id_uv, 0),
};

static void pm8916_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->desc = "Qualcomm PM8916 power management chip";
    dc->vmsd = &vmstate_pm8916;
    device_class_set_props(dc, pm8916_properties);
    live_properties_add(klass, pm8916_live, ARRAY_SIZE(pm8916_live),
                        pm8916_changed);
    rc->phases.hold = pm8916_reset_hold;
}

static const TypeInfo pm8916_types[] = {
    {
        .name = TYPE_PM8916,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Pm8916State),
        .instance_init = pm8916_init,
        .instance_finalize = pm8916_finalize,
        .class_init = pm8916_class_init,
    },
};

DEFINE_TYPES(pm8916_types)

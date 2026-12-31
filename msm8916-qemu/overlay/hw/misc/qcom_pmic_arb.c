/*
 * Qualcomm PMIC arbiter, version 5, with power chips behind it
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The bus to the power chips. A channel per peripheral takes commands that
 * read or write up to 8 bytes; they complete at once. The chips are those of
 * the Fairphone 4: PM6350, PM7250B, PM6150L and PMK8350. They identify
 * themselves and store what software writes, but do little with it: supplies
 * say that they are on, the ADC gives fixed values, and a clock counts seconds.
 * Nothing charges. Only the keys and the cable cause interrupts, and only
 * Android gets them. Live properties: "volume-up", "volume-down" and "power",
 * for keys that are held.
 *
 * Registers: drivers/spmi/spmi-pmic-arb.c in Linux. The peripherals are those
 * of the phone's device tree in Linux. Which channel is for which peripheral
 * is up to the boot loader: the phone's own fills the table as it goes. Until
 * then there is a made-up one, for a kernel that is started without it.
 */

#include "qemu/osdep.h"
#include "hw/core/irq.h"
#include "hw/misc/live_property.h"
#include "hw/misc/qcom_pmic_arb.h"
#include "migration/vmstate.h"
#include "qemu/bitops.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "system/runstate.h"

#define CORE_VERSION        0x000
#define CORE_VERSION_VALUE  0x50000000
#define CORE_FEATURES       0x004
#define CORE_MAP(n)         (0x900 + (n) * 4)
#define CORE_MAP_IRQ_OWNER  BIT(24)
#define CORE_MAP_WRITABLE   0x010fff00

/* A channel */
#define CHANNEL_CMD         0x00
#define CMD_OPCODE(v)       extract32(v, 27, 5)
#define CMD_WRITE_LONG      0
#define CMD_READ_LONG       1
#define CMD_WRITE           2
#define CMD_READ            13
#define CMD_ZERO_WRITE      16
#define CMD_ADDR(v)         extract32(v, 4, 8)
#define CMD_BYTES(v)        (extract32(v, 0, 3) + 1)
#define CHANNEL_CONFIG      0x04
#define CHANNEL_STATUS      0x08
#define STATUS_DONE         BIT(0)
#define STATUS_FAILURE      BIT(1)
#define CHANNEL_WRITE_DATA  0x10
#define CHANNEL_READ_DATA   0x18
#define CHANNEL_IRQ_ENABLE  0x100
#define IRQ_ENABLE_ON       BIT(0)
#define CHANNEL_IRQ_STATUS  0x104
#define CHANNEL_IRQ_CLEAR   0x108

/*
 * Interrupts of every peripheral, a bit for each. Names as in Linux. A latched
 * one is reported until software clears it.
 */
#define PMIC_IRQ_STATE      0x10
#define PMIC_IRQ_HIGH       0x12
#define PMIC_IRQ_LOW        0x13
#define PMIC_IRQ_CLEAR      0x14
#define PMIC_IRQ_ENABLE     0x15
#define PMIC_IRQ_DISABLE    0x16
#define PMIC_IRQ_LATCHED    0x18

#define WRITE_STRIDE        0x10000
#define READ_STRIDE         0x80
#define READER_STRIDE       0x10000

/* Of every peripheral, and of the first one of a chip */
#define PMIC_REVISION4      0x103
#define PMIC_TYPE           0x104
#define PMIC_TYPE_QUALCOMM  0x51
#define PMIC_SUBTYPE        0x105

/* Of a pin of the PM6350, PM7250B and PM6150L, and of the PMK8350 */
#define PMIC_IS_PIN(id)     (((id) & 0xf0) == 0xc0 || ((id) & 0xff0) == 0x6b0)
#define PMIC_PIN_TYPE       0x04
#define PMIC_PIN_TYPE_VALUE 0x10
#define PMIC_PIN_SUBTYPE    0x05
#define PMIC_PIN_LOW_VOLTAGE 0x10

/*
 * What switches the phone on and off. XBL checks the type; the subtypes, of the
 * first chip and of others, are those of this generation in Qualcomm's kernels.
 */
#define PMIC_POWER_ON               0x08
#define POWER_ON_TYPE               0x01
#define POWER_ON_SUBTYPE_PRIMARY    0x04
#define POWER_ON_SUBTYPE_SECONDARY  0x05
/* XBL only reads this, and goes on if bit 2 is set; what it means is unknown */
#define POWER_ON_STATUS             0xda
#define POWER_ON_STATUS_GOOD        BIT(2)

/* What happens when the phone's chip lets go of the line that keeps it on */
#define POWER_ON_PS_HOLD_TYPE       0x5a
#define   PS_HOLD_TYPE_MASK             0xf
#define   PS_HOLD_WARM                  1
#define   PS_HOLD_HARD                  7
#define   PS_HOLD_HARD_ALL              8
#define POWER_ON_PS_HOLD_ENABLE     0x5b
#define   PS_HOLD_ENABLE                BIT(7)
/*
 * Reset-backed spare registers (DVDD/XVDD/SOFT RB_SPARE, 0x8c..0x8f) in the
 * primary PMIC's PON peripheral: Linux and ABL store the reboot reason here
 * (e.g. bootloader/recovery) before dropping PS_HOLD, and UEFI reads it back
 * on the next boot.
 */
#define POWER_ON_RB_SPARE_BASE      0x8c
#define POWER_ON_RB_SPARE_SIZE      4

/*
 * Others that XBL looks for by type and by subtype, of which it needs a driver
 * to start. They only keep what is written: the phone has a battery and no
 * cable. Subtypes that XBL does not compare are made up.
 */
static const struct {
    uint16_t peripheral;
    uint8_t type;
    uint8_t subtype;
} pmic_others[] = {
    /* PM7250B: charger */
    { 0x210, 0x02, 0x01 }, { 0x211, 0x02, 0x02 }, { 0x212, 0x02, 0x03 },
    { 0x213, 0x02, 0x04 }, { 0x214, 0x02, 0x05 }, { 0x215, 0x02, 0x06 },
    { 0x216, 0x02, 0x07 },
    /* Watches the battery, and measures its charge */
    { 0x21d, 0x09, 0x07 }, { 0x248, 0x0d, 0x04 },
    /*
     * Memory for the drivers of the charger and of the gauge. That of the
     * gauge does not start without; empty, it says that the charge is unknown.
     */
    { 0x2b0, 0x2e, 0x01 }, { 0x2b1, 0x2e, 0x01 },
    /* PM6150L: patterns and channels of the light, and its driver */
    { 0x5b0, 0x13, 0x10 }, { 0x5b1, 0x13, 0x02 }, { 0x5b2, 0x13, 0x02 },
    { 0x5b3, 0x13, 0x02 }, { 0x5d0, 0x19, 0x01 },
    /*
     * PMK8350: clock outputs. The always-on processor counts them from the
     * first and lists them for Linux, but only if all are there. Subtypes are
     * those it tells apart: the crystal (3 and 4 would do, too), distribution,
     * five for radios, three with low noise, a divider and the sleep clock.
     */
    { 0x650, 0x06, 0x01 }, { 0x651, 0x06, 0x0c }, { 0x654, 0x06, 0x09 },
    { 0x655, 0x06, 0x09 }, { 0x656, 0x06, 0x09 }, { 0x657, 0x06, 0x09 },
    { 0x658, 0x06, 0x09 }, { 0x659, 0x06, 0x08 }, { 0x65a, 0x06, 0x08 },
    { 0x65b, 0x06, 0x08 }, { 0x65e, 0x06, 0x0b }, { 0x660, 0x06, 0x02 },
};

/*
 * The sequencer of a chip, with programs for its supplies that XBL loads and
 * reads back. They do not run. How XBL accesses it tells what is here; the
 * revision, which XBL looks at, is a guess, and so is the size of the memory.
 */
#define SEQUENCER_TYPE      0x16
#define SEQUENCER_SUBTYPE   0x01
#define SEQUENCER_REVISION  0x0302
/* A count of something, which XBL wants not to be zero */
#define SEQUENCER_COUNT     0x07
#define SEQUENCER_MODE      0x41
#define SEQUENCER_NEXT      BIT(7)  /* Go to the next word after an access */
#define SEQUENCER_ADDR      0x42
#define SEQUENCER_WRITE     0x48
#define SEQUENCER_READ      0x4c
/* First 32 bytes times this of permanent memory, which is empty here */
#define SEQUENCER_FIXED     0xa2
#define SEQUENCER_FIXED_SIZE 0x40
/* Then this times 32 words to load */
#define SEQUENCER_MEMORY    0xa0
#define SEQUENCER_MEMORY_SIZE 0x80

static const uint16_t pmic_sequencers[] = { 0x070, 0x270, 0x470, 0x616 };

/*
 * Supplies. How many there are is as in XBL, and which bucks are of the fast
 * kind as in Linux's qcom-rpmh-regulator; where they are follows from the
 * clocks of the bucks that XBL uses. They keep what is set, but switch nothing.
 * The state is what the always-on processor waits for.
 */
#define BUCK_FIRST          0x14    /* Every third: control, stage, clock */
#define BUCK_STRIDE         3
#define BUCK_FAST_TYPE      0x1c
#define BUCK_FAST_SUBTYPE   0x0b
#define BUCK_SLOW_TYPE      0x03
#define BUCK_SLOW_SUBTYPE   0x0a
#define BUCK_REVISION       0x0300  /* XBL takes 2 and lower for older ones */
#define LDO_FIRST           0x40
/*
 * Converter that keeps a supply up when the battery is low. XBL and the
 * always-on processor have a driver of their own for this type. The subtype is
 * a guess; it is known not to be 4 or 6.
 */
#define BOB                 0x5a0
#define BOB_TYPE            0x29
#define BOB_SUBTYPE         0x01
#define SUPPLY_STATE        0x08
#define SUPPLY_STATE_STABLE BIT(7)
#define SUPPLY_ENABLE       0x46
#define SUPPLY_ENABLE_ON    BIT(7)
#define LDO_TYPE            0x04
#define LDO_SUBTYPE         0x60    /* Made up; XBL wants 53 or higher */

static const struct {
    uint8_t slave;
    uint8_t fast_bucks;
    uint8_t bucks;
    uint8_t ldos;
} pmic_supplies[] = {
    { 1, 2, 6, 22 },        /* PM6350 */
    { 5, 7, 8, 11 },        /* PM6150L */
};

/*
 * Clock that counts seconds, and its alarm, which never goes off. UEFI looks
 * for this type, and stops if there is none. The registers are those of
 * Linux's rtc-pm8xxx. It counts from 0 when the phone is switched on, as after
 * the battery was taken out: Android keeps the difference to the real time.
 */
#define RTC                 0x661
#define RTC_ALARM           0x662
#define RTC_TYPE            0x07
#define RTC_SUBTYPE         0x01
#define RTC_ALARM_SUBTYPE   0x03
#define RTC_WRITE           0x40
#define RTC_CTRL            0x46
#define RTC_CTRL_ENABLE     BIT(7)
#define RTC_READ            0x48

/*
 * The gauge of the battery, whose voltages are 194.637 uV a step. XBL reads the
 * last one. Android's driver takes the charge from the one that was measured
 * when the phone was switched on, and else from the last one at rest: if they
 * are 0, the battery is empty, and Android switches the phone off.
 */
#define PMIC_GAUGE          0x248
#define GAUGE_STATUS        0x08
#define GAUGE_STATUS_BATTERY BIT(0)
#define GAUGE_VOLTAGE_ON    0x70
#define GAUGE_VOLTAGE_REST  0x74
#define GAUGE_VOLTAGE       0xc0
#define BATTERY_MV          3900

static const uint8_t gauge_voltages[] = {
    GAUGE_VOLTAGE_ON, GAUGE_VOLTAGE_REST, GAUGE_VOLTAGE,
};

/*
 * The converter of a chip measures at once. Registers and channels are those
 * of Linux's qcom-spmi-adc5; the values are those of a phone at rest.
 */
#define ADC_TYPE            0x08
#define ADC_SUBTYPE         0x01
#define ADC_STATUS          0x08
#define ADC_STATUS_DONE     BIT(0)
#define ADC_CHANNEL         0x44
#define ADC_REQUEST         0x47
#define ADC_REQUEST_START   BIT(7)
#define ADC_DATA            0x50
#define ADC_CODE(mv)        ((mv) * 0x70e4 / 1875)

static const uint16_t pmic_adcs[] = { 0x231, 0x431, 0x631 };

static const struct {
    uint8_t channel;
    uint16_t mv;
} adc_inputs[] = {
    { 0x00, 0 },            /* Ground */
    { 0x01, 1250 },         /* Reference */
    { 0x06, 596 },          /* Chip at 25 degrees, 2 mV per kelvin */
    { 0x83, BATTERY_MV / 3 },     /* Supply */
    { 0x84, BATTERY_MV / 3 },     /* Battery */
    /*
     * The battery's thermistor at 25 degrees, 10 kOhm, and the resistor of 82
     * kOhm that says which battery it is: as in the phone's device tree. The
     * chip pulls them up with 30 and 100 kOhm.
     */
    { 0x2a, 1875 * 10 / (10 + 30) },
    { 0x4b, 1875 * 82 / (82 + 100) },
};

/* What others give: a thermistor at 25 degrees is half of its divider */
#define ADC_OTHER_MV        (1875 / 2)

/*
 * The volume-up key connects this pin of the PM6350 to ground, and a resistor
 * pulls it up. UEFI reads the level where the state of the interrupt is.
 */
#define PIN_VOLUME_UP       0x0c1
#define PIN_STATUS          0x08

/* The other keys are at what switches the phone on: states of interrupts */
#define POWER_ON_KEY_POWER  BIT(0)
#define POWER_ON_KEY_RESIN  BIT(1)

/*
 * What the PM7250B says about a cable that leads to a computer and has no
 * second Type-C plug: the names are those of Linux's drivers for the charger
 * (qcom_smbx) and the port (qcom_pmic_typec).
 */
static const struct {
    uint32_t addr;
    uint8_t value;
} pmic_cable[] = {
    /* INT_RT_STS: plugged in */
    { 0x21310, BIT(4) },
    /* APSD_STATUS: done. APSD_RESULT: a port of a computer */
    { 0x21307, BIT(0) },
    { 0x21308, BIT(0) },
    /* SNK_STATUS: the other side offers what every USB port does */
    { 0x21506, BIT(3) },
    /* STATE_MACHINE_STATUS: attached */
    { 0x21509, BIT(5) },
    /* MISC_STATUS: it has power, is stable and attached, not turned around */
    { 0x2150b, BIT(5) | BIT(3) | BIT(0) },
};

/* Slave address and upper half of the register address, before XBL runs */
static const uint16_t pmic_peripherals[] = {
    /* PM6350 */
    0x001, 0x008, 0x024, 0x0c0, 0x0c1, 0x0c2, 0x0c3, 0x0c4, 0x0c5, 0x0c6,
    0x0c7, 0x0c8, 0x101,
    /* PM7250B */
    0x201, 0x211, 0x215, 0x217, 0x224, 0x231, 0x235, 0x2c0, 0x2c1, 0x2c2,
    0x2c3, 0x2c4, 0x2c5, 0x2c6, 0x2c7, 0x2c8, 0x2c9, 0x2ca, 0x2cb, 0x301,
    /* PM6150L */
    0x401, 0x424, 0x431, 0x435, 0x4c0, 0x4c1, 0x4c2, 0x4c3, 0x4c4, 0x4c5,
    0x4c6, 0x4c7, 0x4c8, 0x4c9, 0x4ca, 0x4cb, 0x501, 0x5d3, 0x5d8, 0x5d9,
    /* PMK8350 */
    0x601, 0x608, 0x613, 0x631, 0x634, 0x660, 0x661, 0x662, 0x670, 0x671,
    0x6b0, 0x6b1, 0x6b2, 0x6b3,
};
QEMU_BUILD_BUG_ON(ARRAY_SIZE(pmic_peripherals) >
                  QCOM_PMIC_ARB_NUM_CHANNELS);

static const uint8_t pmic_subtypes[] = {
    0x36, 0x36, 0x2e, 0x2e, 0x1f, 0x1f, 0x2f,
};

static bool arb_is_supply(const uint8_t *regs)
{
    return regs[PMIC_PIN_TYPE] == BUCK_FAST_TYPE ||
           regs[PMIC_PIN_TYPE] == BUCK_SLOW_TYPE ||
           regs[PMIC_PIN_TYPE] == LDO_TYPE ||
           regs[PMIC_PIN_TYPE] == BOB_TYPE;
}

static uint32_t arb_seconds(void)
{
    return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / NANOSECONDS_PER_SECOND;
}

static void arb_update_irq(QcomPmicArbState *s)
{
    bool level = false;

    memset(s->irq_channels, 0, sizeof(s->irq_channels));
    for (int i = 0; i < QCOM_PMIC_ARB_NUM_CHANNELS; i++) {
        uint8_t *regs = &s->regs[extract32(s->map[i], 8, 12) << 8];

        if ((s->map[i] & CORE_MAP_IRQ_OWNER) && regs[PMIC_IRQ_LATCHED] &&
            (s->irq_enable[i] & IRQ_ENABLE_ON)) {
            s->irq_channels[i / 32] |= BIT(i % 32);
            level = true;
        }
    }
    qemu_set_irq(s->irq, level);
}

/*
 * A state is latched when it changes to what software waits for. One that has
 * been there all the time is not, not even for level interrupts: UEFI waits for
 * a low level of "battery missing", and takes a latched one for a missing
 * battery.
 */
static void arb_set_state(QcomPmicArbState *s, unsigned peripheral,
                          uint8_t state)
{
    uint8_t *regs = &s->regs[peripheral << 8];
    uint8_t rising = state & ~regs[PMIC_IRQ_STATE];
    uint8_t falling = regs[PMIC_IRQ_STATE] & ~state;

    regs[PMIC_IRQ_STATE] = state;
    regs[PMIC_IRQ_LATCHED] |= regs[PMIC_IRQ_ENABLE] &
                              ((rising & regs[PMIC_IRQ_HIGH]) |
                               (falling & regs[PMIC_IRQ_LOW]));
}

/* Registers for interrupts that do more than store. Returns if it is one. */
static bool arb_write_irq(QcomPmicArbState *s, uint8_t *regs, unsigned addr,
                          uint8_t val)
{
    switch (addr) {
    case PMIC_IRQ_CLEAR:
        regs[PMIC_IRQ_LATCHED] &= ~val;
        break;
    case PMIC_IRQ_ENABLE:
        regs[PMIC_IRQ_ENABLE] |= val;
        break;
    case PMIC_IRQ_DISABLE:
        regs[PMIC_IRQ_ENABLE] &= ~val;
        break;
    case PMIC_IRQ_STATE:
    case PMIC_IRQ_LATCHED:
        return true;
    default:
        return false;
    }
    regs[PMIC_IRQ_DISABLE] = regs[PMIC_IRQ_ENABLE];
    arb_update_irq(s);
    return true;
}

/* Before a byte is read and after one was written */
static void arb_sequencer(QcomPmicArbState *s, unsigned slave, uint8_t *regs,
                          unsigned addr, bool write)
{
    unsigned word = lduw_le_p(&regs[SEQUENCER_ADDR]) / 4;
    uint32_t *memory = &s->sequences[slave * QCOM_PMIC_ARB_SEQUENCE_WORDS];

    /* The last byte of a word written, or the first of one read */
    if (addr != (write ? SEQUENCER_WRITE + 3 : SEQUENCER_READ)) {
        return;
    }
    if (write) {
        memory[word] = ldl_le_p(&regs[SEQUENCER_WRITE]);
    } else {
        stl_le_p(&regs[SEQUENCER_READ], memory[word]);
    }
    if (regs[SEQUENCER_MODE] & SEQUENCER_NEXT) {
        stw_le_p(&regs[SEQUENCER_ADDR], (word + 1) * 4);
    }
}

static void arb_adc_request(uint8_t *regs)
{
    unsigned mv = ADC_OTHER_MV;

    if (!(regs[ADC_REQUEST] & ADC_REQUEST_START)) {
        return;
    }
    for (int i = 0; i < ARRAY_SIZE(adc_inputs); i++) {
        if (adc_inputs[i].channel == regs[ADC_CHANNEL]) {
            mv = adc_inputs[i].mv;
        }
    }
    stw_le_p(&regs[ADC_DATA], ADC_CODE(mv));
    regs[ADC_STATUS] = ADC_STATUS_DONE;
}

static void arb_run(QcomPmicArbState *s, QcomPmicChannel *channel,
                    unsigned id, uint32_t cmd, bool may_write)
{
    unsigned addr = CMD_ADDR(cmd), bytes = CMD_BYTES(cmd);
    unsigned slave = extract32(s->map[id], 16, 4);
    uint8_t *regs = &s->regs[extract32(s->map[id], 8, 12) << 8];
    bool sequencer = regs[PMIC_PIN_TYPE] == SEQUENCER_TYPE;

    channel->status = STATUS_DONE;
    if (addr + bytes > 0x100) {
        channel->status |= STATUS_FAILURE;
        return;
    }
    switch (CMD_OPCODE(cmd)) {
    case CMD_READ_LONG:
    case CMD_READ:
        channel->read_data[0] = channel->read_data[1] = 0;
        for (int i = 0; i < bytes; i++) {
            if (sequencer) {
                arb_sequencer(s, slave, regs, addr + i, false);
            }
            if (addr + i == SUPPLY_STATE && arb_is_supply(regs)) {
                regs[SUPPLY_STATE] = regs[SUPPLY_ENABLE] & SUPPLY_ENABLE_ON ?
                                     SUPPLY_STATE_STABLE : 0;
            }
            if (addr + i == RTC_READ && regs == &s->regs[RTC << 8]) {
                stl_le_p(&regs[RTC_READ], arb_seconds() + s->rtc_offset);
            }
            channel->read_data[i / 4] |= (uint32_t)regs[addr + i] <<
                                         (i % 4 * 8);
        }
        return;
    case CMD_WRITE_LONG:
    case CMD_WRITE:
    case CMD_ZERO_WRITE:
        if (may_write) {
            for (int i = 0; i < bytes; i++) {
                uint8_t val = CMD_OPCODE(cmd) == CMD_ZERO_WRITE ? 0 :
                              channel->write_data[i / 4] >> (i % 4 * 8);

                /* The first 16 registers say what a peripheral is */
                if (addr + i >= 0x10 &&
                    !arb_write_irq(s, regs, addr + i, val)) {
                    regs[addr + i] = val;
                }
                if (sequencer) {
                    arb_sequencer(s, slave, regs, addr + i, true);
                }
                if (regs[PMIC_PIN_TYPE] == ADC_TYPE &&
                    addr + i == ADC_REQUEST) {
                    arb_adc_request(regs);
                }
                if (addr + i == RTC_WRITE + 3 && regs == &s->regs[RTC << 8]) {
                    s->rtc_offset = ldl_le_p(&regs[RTC_WRITE]) - arb_seconds();
                }
            }
            return;
        }
        break;
    }
    qemu_log_mask(LOG_UNIMP, "%s: command 0x%08x to 0x%x\n",
                  TYPE_QCOM_PMIC_ARB, cmd, extract32(s->map[id], 8, 12));
    channel->status |= STATUS_FAILURE;
}

static uint64_t arb_channel_read(QcomPmicChannel *channel, uint32_t offset)
{
    switch (offset) {
    case CHANNEL_CONFIG:
        return channel->config;
    case CHANNEL_STATUS:
        return channel->status;
    case CHANNEL_WRITE_DATA:
    case CHANNEL_WRITE_DATA + 4:
        return channel->write_data[(offset - CHANNEL_WRITE_DATA) / 4];
    case CHANNEL_READ_DATA:
    case CHANNEL_READ_DATA + 4:
        return channel->read_data[(offset - CHANNEL_READ_DATA) / 4];
    }
    return 0;
}

static void arb_channel_write(QcomPmicArbState *s, QcomPmicChannel *channel,
                              unsigned id, uint32_t offset, uint32_t val,
                              bool may_write)
{
    switch (offset) {
    case CHANNEL_CMD:
        arb_run(s, channel, id, val, may_write);
        break;
    case CHANNEL_CONFIG:
        channel->config = val;
        break;
    case CHANNEL_WRITE_DATA:
    case CHANNEL_WRITE_DATA + 4:
        channel->write_data[(offset - CHANNEL_WRITE_DATA) / 4] = val;
        break;
    }
}

static uint64_t arb_core_read(void *opaque, hwaddr addr, unsigned size)
{
    QcomPmicArbState *s = opaque;

    if (addr == CORE_VERSION) {
        return CORE_VERSION_VALUE;
    }
    if (addr == CORE_FEATURES) {
        return QCOM_PMIC_ARB_NUM_CHANNELS;
    }
    if (addr >= CORE_MAP(0) && addr < CORE_MAP(QCOM_PMIC_ARB_NUM_CHANNELS)) {
        return s->map[(addr - CORE_MAP(0)) / 4];
    }
    return 0;
}

static void arb_core_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    QcomPmicArbState *s = opaque;

    if (addr >= CORE_MAP(0) && addr < CORE_MAP(QCOM_PMIC_ARB_NUM_CHANNELS)) {
        s->map[(addr - CORE_MAP(0)) / 4] = val & CORE_MAP_WRITABLE;
        arb_update_irq(s);
        return;
    }
    qemu_log_mask(LOG_UNIMP, "%s: write 0x%" PRIx64 " to 0x%"
                  HWADDR_PRIx "\n", TYPE_QCOM_PMIC_ARB, val, addr);
}

static uint64_t arb_write_read(void *opaque, hwaddr addr, unsigned size)
{
    QcomPmicArbState *s = opaque;
    unsigned id = addr / WRITE_STRIDE;

    if (id >= QCOM_PMIC_ARB_NUM_CHANNELS) {
        return 0;
    }
    if (addr % WRITE_STRIDE == CHANNEL_IRQ_ENABLE) {
        return s->irq_enable[id];
    }
    if (addr % WRITE_STRIDE == CHANNEL_IRQ_STATUS) {
        return s->regs[extract32(s->map[id], 8, 12) << 8 | PMIC_IRQ_LATCHED];
    }
    return arb_channel_read(&s->write_channel[id], addr % WRITE_STRIDE);
}

static void arb_write_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
    QcomPmicArbState *s = opaque;
    unsigned id = addr / WRITE_STRIDE;

    if (id >= QCOM_PMIC_ARB_NUM_CHANNELS) {
        return;
    }
    if (addr % WRITE_STRIDE == CHANNEL_IRQ_ENABLE) {
        s->irq_enable[id] = val;
        arb_update_irq(s);
        return;
    }
    if (addr % WRITE_STRIDE == CHANNEL_IRQ_CLEAR) {
        arb_write_irq(s, &s->regs[extract32(s->map[id], 8, 12) << 8],
                      PMIC_IRQ_CLEAR, val);
        return;
    }
    arb_channel_write(s, &s->write_channel[id], id, addr % WRITE_STRIDE, val,
                      true);
}

/* Every processor of the chip has its own set; Android's is the first */
static QcomPmicChannel *arb_read_channel(QcomPmicArbState *s, hwaddr addr,
                                         unsigned *id)
{
    unsigned reader = addr / READER_STRIDE;

    *id = addr % READER_STRIDE / READ_STRIDE;
    if (reader >= QCOM_PMIC_ARB_NUM_READERS ||
        *id >= QCOM_PMIC_ARB_NUM_CHANNELS) {
        return NULL;
    }
    return &s->read_channel[reader * QCOM_PMIC_ARB_NUM_CHANNELS + *id];
}

static uint64_t arb_read_read(void *opaque, hwaddr addr, unsigned size)
{
    QcomPmicArbState *s = opaque;
    unsigned id;
    QcomPmicChannel *channel = arb_read_channel(s, addr, &id);

    return channel ? arb_channel_read(channel, addr % READ_STRIDE) : 0;
}

static void arb_read_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    QcomPmicArbState *s = opaque;
    unsigned id;
    QcomPmicChannel *channel = arb_read_channel(s, addr, &id);

    if (channel) {
        arb_channel_write(s, channel, id, addr % READ_STRIDE, val, false);
    }
}

/* Which channels have interrupts, for each processor; Android's is the first */
static uint64_t arb_irqs_read(void *opaque, hwaddr addr, unsigned size)
{
    QcomPmicArbState *s = opaque;

    return addr / 4 < ARRAY_SIZE(s->irq_channels) ? s->irq_channels[addr / 4] :
                                                    0;
}

static void arb_irqs_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
}

#define ARB_OPS(name)                                                       \
    static const MemoryRegionOps name##_ops = {                             \
        .read = name##_read,                                                \
        .write = name##_write,                                              \
        .endianness = DEVICE_LITTLE_ENDIAN,                                 \
        .valid.min_access_size = 4,                                         \
        .valid.max_access_size = 4,                                         \
    }

ARB_OPS(arb_core);
ARB_OPS(arb_write);
ARB_OPS(arb_read);
ARB_OPS(arb_irqs);

/* The cable and the keys */
static void arb_update_outside(QcomPmicArbState *s)
{
    s->regs[PIN_VOLUME_UP << 8 | PIN_STATUS] = !s->volume_up;
    arb_set_state(s, PIN_VOLUME_UP, !s->volume_up);
    arb_set_state(s, PMIC_POWER_ON, (s->volume_down ? POWER_ON_KEY_RESIN : 0) |
                                    (s->power ? POWER_ON_KEY_POWER : 0));
    for (int i = 0; i < ARRAY_SIZE(pmic_cable); i++) {
        uint32_t addr = pmic_cable[i].addr;
        uint8_t val = s->usb_cable ? pmic_cable[i].value : 0;

        if ((addr & 0xff) == PMIC_IRQ_STATE) {
            arb_set_state(s, addr >> 8, val);
        } else {
            s->regs[addr] = val;
        }
    }
    arb_update_irq(s);
}

static void arb_set_cable(void *opaque, int n, int level)
{
    QcomPmicArbState *s = opaque;

    s->usb_cable = level;
    arb_update_outside(s);
}

static const LiveProperty arb_live[] = {
    { "volume-up", "The key is held", offsetof(QcomPmicArbState, volume_up),
      0, 1, 0, .boolean = true },
    { "volume-down", "The key is held", offsetof(QcomPmicArbState, volume_down),
      0, 1, 0, .boolean = true },
    { "power", "The key is held", offsetof(QcomPmicArbState, power),
      0, 1, 0, .boolean = true },
};

static void arb_live_changed(Object *obj, const LiveProperty *prop)
{
    arb_update_outside(QCOM_PMIC_ARB(obj));
}

static void arb_reset_hold(Object *obj, ResetType type)
{
    QcomPmicArbState *s = QCOM_PMIC_ARB(obj);
    uint8_t rb_spare[POWER_ON_RB_SPARE_SIZE] = { 0 };

    if (s->ps_hold_reset) {
        memcpy(rb_spare,
               &s->regs[PMIC_POWER_ON << 8 | POWER_ON_RB_SPARE_BASE],
               sizeof(rb_spare));
        s->ps_hold_reset = false;
    }

    memset(s->write_channel, 0, sizeof(s->write_channel));
    memset(s->read_channel, 0, sizeof(s->read_channel));
    /* An idle channel is done; the boot loader wants to see that first */
    for (int i = 0; i < ARRAY_SIZE(s->write_channel); i++) {
        s->write_channel[i].status = STATUS_DONE;
    }
    for (int i = 0; i < ARRAY_SIZE(s->read_channel); i++) {
        s->read_channel[i].status = STATUS_DONE;
    }
    memset(s->irq_enable, 0, sizeof(s->irq_enable));
    memset(s->regs, 0, sizeof(s->regs));
    memcpy(&s->regs[PMIC_POWER_ON << 8 | POWER_ON_RB_SPARE_BASE],
           rb_spare, sizeof(rb_spare));
    memset(s->sequences, 0, sizeof(s->sequences));
    memset(s->map, 0, sizeof(s->map));
    for (int i = 0; i < ARRAY_SIZE(pmic_subtypes); i++) {
        /* A guess; the always-on processor knows older PM6150L chips than 3 */
        s->regs[i << 16 | PMIC_REVISION4] = i == 4 || i == 5 ? 3 : 1;
        s->regs[i << 16 | PMIC_TYPE] = PMIC_TYPE_QUALCOMM;
        s->regs[i << 16 | PMIC_SUBTYPE] = pmic_subtypes[i];
    }
    arb_update_outside(s);
    s->rtc_offset = 0;
    s->regs[RTC << 8 | PMIC_PIN_TYPE] = RTC_TYPE;
    s->regs[RTC << 8 | PMIC_PIN_SUBTYPE] = RTC_SUBTYPE;
    s->regs[RTC << 8 | RTC_CTRL] = RTC_CTRL_ENABLE;
    s->regs[RTC_ALARM << 8 | PMIC_PIN_TYPE] = RTC_TYPE;
    s->regs[RTC_ALARM << 8 | PMIC_PIN_SUBTYPE] = RTC_ALARM_SUBTYPE;
    for (int i = 0; i < 6; i += 2) {
        uint8_t *regs = &s->regs[i << 16 | PMIC_POWER_ON << 8];

        regs[PMIC_PIN_TYPE] = POWER_ON_TYPE;
        regs[PMIC_PIN_SUBTYPE] = i ? POWER_ON_SUBTYPE_SECONDARY :
                                     POWER_ON_SUBTYPE_PRIMARY;
        regs[POWER_ON_STATUS] = POWER_ON_STATUS_GOOD;
    }
    for (int i = 0; i < ARRAY_SIZE(pmic_others); i++) {
        uint8_t *regs = &s->regs[pmic_others[i].peripheral << 8];

        regs[PMIC_PIN_TYPE] = pmic_others[i].type;
        regs[PMIC_PIN_SUBTYPE] = pmic_others[i].subtype;
    }
    for (int i = 0; i < ARRAY_SIZE(pmic_supplies); i++) {
        uint8_t *slave = &s->regs[pmic_supplies[i].slave << 16];

        for (int j = 0; j < pmic_supplies[i].bucks; j++) {
            uint8_t *regs = &slave[(BUCK_FIRST + j * BUCK_STRIDE) << 8];
            bool fast = j < pmic_supplies[i].fast_bucks;

            stw_le_p(regs, BUCK_REVISION);
            regs[PMIC_PIN_TYPE] = fast ? BUCK_FAST_TYPE : BUCK_SLOW_TYPE;
            regs[PMIC_PIN_SUBTYPE] = fast ? BUCK_FAST_SUBTYPE :
                                            BUCK_SLOW_SUBTYPE;
        }
        for (int j = 0; j < pmic_supplies[i].ldos; j++) {
            uint8_t *regs = &slave[(LDO_FIRST + j) << 8];

            regs[PMIC_PIN_TYPE] = LDO_TYPE;
            regs[PMIC_PIN_SUBTYPE] = LDO_SUBTYPE;
        }
    }
    s->regs[BOB << 8 | PMIC_PIN_TYPE] = BOB_TYPE;
    s->regs[BOB << 8 | PMIC_PIN_SUBTYPE] = BOB_SUBTYPE;
    s->regs[BOB << 8 | SUPPLY_ENABLE] = SUPPLY_ENABLE_ON;
    s->regs[PMIC_GAUGE << 8 | GAUGE_STATUS] = GAUGE_STATUS_BATTERY;
    for (int i = 0; i < ARRAY_SIZE(gauge_voltages); i++) {
        stw_le_p(&s->regs[PMIC_GAUGE << 8 | gauge_voltages[i]],
                 BATTERY_MV * 1000000ULL / 194637);
    }
    for (int i = 0; i < ARRAY_SIZE(pmic_adcs); i++) {
        uint8_t *regs = &s->regs[pmic_adcs[i] << 8];

        regs[PMIC_PIN_TYPE] = ADC_TYPE;
        regs[PMIC_PIN_SUBTYPE] = ADC_SUBTYPE;
    }
    for (int i = 0; i < ARRAY_SIZE(pmic_sequencers); i++) {
        uint8_t *regs = &s->regs[pmic_sequencers[i] << 8];

        stw_le_p(regs, SEQUENCER_REVISION);
        regs[PMIC_PIN_TYPE] = SEQUENCER_TYPE;
        regs[PMIC_PIN_SUBTYPE] = SEQUENCER_SUBTYPE;
        regs[SEQUENCER_COUNT] = 1;
        regs[SEQUENCER_FIXED] = SEQUENCER_FIXED_SIZE;
        regs[SEQUENCER_MEMORY] = SEQUENCER_MEMORY_SIZE;
    }
    for (int i = 0; i < ARRAY_SIZE(pmic_peripherals); i++) {
        uint8_t *regs = &s->regs[pmic_peripherals[i] << 8];

        s->map[i] = pmic_peripherals[i] << 8 | CORE_MAP_IRQ_OWNER;
        if (PMIC_IS_PIN(pmic_peripherals[i])) {
            regs[PMIC_PIN_TYPE] = PMIC_PIN_TYPE_VALUE;
            regs[PMIC_PIN_SUBTYPE] = PMIC_PIN_LOW_VOLTAGE;
        }
    }
}

static uint64_t ps_hold_read(void *opaque, hwaddr addr, unsigned size)
{
    return 1;
}

static void ps_hold_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    QcomPmicArbState *s = opaque;
    const uint8_t *regs = &s->regs[PMIC_POWER_ON << 8];
    unsigned type = regs[POWER_ON_PS_HOLD_TYPE] & PS_HOLD_TYPE_MASK;

    if (val & 1) {
        return;
    }
    if (regs[POWER_ON_PS_HOLD_ENABLE] & PS_HOLD_ENABLE &&
        (type == PS_HOLD_WARM || type == PS_HOLD_HARD ||
         type == PS_HOLD_HARD_ALL)) {
        s->ps_hold_reset = true;
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
    } else {
        qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
    }
}

static const MemoryRegionOps ps_hold_ops = {
    .read = ps_hold_read,
    .write = ps_hold_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
};

static void arb_init(Object *obj)
{
    QcomPmicArbState *s = QCOM_PMIC_ARB(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->core, obj, &arb_core_ops, s, TYPE_QCOM_PMIC_ARB,
                          QCOM_PMIC_ARB_CORE_SIZE);
    memory_region_init_io(&s->write, obj, &arb_write_ops, s,
                          "qcom-pmic-arb.write", QCOM_PMIC_ARB_WRITE_SIZE);
    memory_region_init_io(&s->read, obj, &arb_read_ops, s,
                          "qcom-pmic-arb.read", QCOM_PMIC_ARB_READ_SIZE);
    sysbus_init_mmio(sbd, &s->core);
    sysbus_init_mmio(sbd, &s->write);
    sysbus_init_mmio(sbd, &s->read);
    memory_region_init_io(&s->irqs, obj, &arb_irqs_ops, s,
                          "qcom-pmic-arb.irqs", QCOM_PMIC_ARB_IRQS_SIZE);
    sysbus_init_mmio(sbd, &s->irqs);
    memory_region_init_io(&s->ps_hold, obj, &ps_hold_ops, s,
                          "qcom-pmic-arb.ps-hold", 4);
    sysbus_init_mmio(sbd, &s->ps_hold);
    sysbus_init_irq(sbd, &s->irq);
    live_properties_init(obj, arb_live, ARRAY_SIZE(arb_live));
    qdev_init_gpio_in_named(DEVICE(obj), arb_set_cable, "usb-cable", 1);
}

static const VMStateDescription arb_channel_vmstate = {
    .name = "qcom-pmic-arb/channel",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(config, QcomPmicChannel),
        VMSTATE_UINT32(status, QcomPmicChannel),
        VMSTATE_UINT32_ARRAY(write_data, QcomPmicChannel, 2),
        VMSTATE_UINT32_ARRAY(read_data, QcomPmicChannel, 2),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription arb_vmstate = {
    .name = TYPE_QCOM_PMIC_ARB,
    .version_id = 2,
    .minimum_version_id = 2,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(map, QcomPmicArbState,
                             QCOM_PMIC_ARB_NUM_CHANNELS),
        VMSTATE_STRUCT_ARRAY(write_channel, QcomPmicArbState,
                             QCOM_PMIC_ARB_NUM_CHANNELS, 1,
                             arb_channel_vmstate, QcomPmicChannel),
        VMSTATE_STRUCT_ARRAY(read_channel, QcomPmicArbState,
                             QCOM_PMIC_ARB_NUM_READERS *
                             QCOM_PMIC_ARB_NUM_CHANNELS, 1,
                             arb_channel_vmstate, QcomPmicChannel),
        VMSTATE_UINT32(rtc_offset, QcomPmicArbState),
        VMSTATE_BOOL(usb_cable, QcomPmicArbState),
        VMSTATE_UINT32_ARRAY(irq_enable, QcomPmicArbState,
                             QCOM_PMIC_ARB_NUM_CHANNELS),
        VMSTATE_UINT32_ARRAY(irq_channels, QcomPmicArbState,
                             QCOM_PMIC_ARB_NUM_CHANNELS / 32),
        VMSTATE_UINT8_ARRAY(regs, QcomPmicArbState,
                            QCOM_PMIC_ARB_NUM_SLAVES * 0x10000),
        VMSTATE_UINT32_ARRAY(sequences, QcomPmicArbState,
                             QCOM_PMIC_ARB_NUM_SLAVES *
                             QCOM_PMIC_ARB_SEQUENCE_WORDS),
        VMSTATE_END_OF_LIST()
    },
};

static void arb_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "Qualcomm PMIC arbiter";
    dc->vmsd = &arb_vmstate;
    live_properties_add(klass, arb_live, ARRAY_SIZE(arb_live),
                        arb_live_changed);
    RESETTABLE_CLASS(klass)->phases.hold = arb_reset_hold;
}

static const TypeInfo arb_types[] = {
    {
        .name = TYPE_QCOM_PMIC_ARB,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(QcomPmicArbState),
        .instance_init = arb_init,
        .class_init = arb_class_init,
    },
};

DEFINE_TYPES(arb_types)

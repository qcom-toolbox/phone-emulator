/*
 * Qualcomm PMIC arbiter, version 5, with power chips behind it
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The bus to the power chips. A channel per peripheral takes commands that
 * read or write up to 8 bytes; they complete at once. The chips are those of
 * the Fairphone 4: PM6350, PM7250B, PM6150L and PMK8350. They identify
 * themselves and store what software writes, but do nothing with it: no
 * regulators, ADC, clock, charger, keys or pins. There are no interrupts.
 *
 * Registers: drivers/spmi/spmi-pmic-arb.c in Linux. The peripherals are those
 * of the phone's device tree in Linux; their numbering here is made up, as
 * software reads it from the arbiter.
 */

#include "qemu/osdep.h"
#include "hw/misc/qcom_pmic_arb.h"
#include "migration/vmstate.h"
#include "qemu/bitops.h"
#include "qemu/log.h"
#include "qemu/module.h"

#define CORE_VERSION        0x000
#define CORE_VERSION_VALUE  0x50000000
#define CORE_FEATURES       0x004
#define CORE_MAP(n)         (0x900 + (n) * 4)
#define CORE_MAP_IRQ_OWNER  BIT(24)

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

#define WRITE_STRIDE        0x10000
#define READ_STRIDE         0x80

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

/* Slave address and upper half of the register address */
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
    0x601, 0x608, 0x613, 0x631, 0x634, 0x661, 0x662, 0x670, 0x671, 0x6b0,
    0x6b1, 0x6b2, 0x6b3,
};
QEMU_BUILD_BUG_ON(ARRAY_SIZE(pmic_peripherals) >
                  QCOM_PMIC_ARB_NUM_PERIPHERALS);

static const uint8_t pmic_subtypes[QCOM_PMIC_ARB_NUM_SLAVES] = {
    0x36, 0x36, 0x2e, 0x2e, 0x1f, 0x1f, 0x2f,
};

static void arb_run(QcomPmicArbState *s, QcomPmicChannel *channel,
                    unsigned id, uint32_t cmd, bool may_write)
{
    unsigned addr = CMD_ADDR(cmd), bytes = CMD_BYTES(cmd);
    uint8_t *regs = &s->regs[pmic_peripherals[id] << 8];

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
            channel->read_data[i / 4] |= (uint32_t)regs[addr + i] <<
                                         (i % 4 * 8);
        }
        return;
    case CMD_WRITE_LONG:
    case CMD_WRITE:
    case CMD_ZERO_WRITE:
        if (may_write) {
            for (int i = 0; i < bytes; i++) {
                /* The first 16 registers say what a peripheral is */
                if (addr + i >= 0x10) {
                    regs[addr + i] = CMD_OPCODE(cmd) == CMD_ZERO_WRITE ? 0 :
                        channel->write_data[i / 4] >> (i % 4 * 8);
                }
            }
            return;
        }
        break;
    }
    qemu_log_mask(LOG_UNIMP, "%s: command 0x%08x to 0x%x\n",
                  TYPE_QCOM_PMIC_ARB, cmd, pmic_peripherals[id]);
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
    if (addr == CORE_VERSION) {
        return CORE_VERSION_VALUE;
    }
    if (addr == CORE_FEATURES) {
        return ARRAY_SIZE(pmic_peripherals);
    }
    if (addr >= CORE_MAP(0) &&
        addr < CORE_MAP(ARRAY_SIZE(pmic_peripherals))) {
        return pmic_peripherals[(addr - CORE_MAP(0)) / 4] << 8 |
               CORE_MAP_IRQ_OWNER;
    }
    return 0;
}

static void arb_core_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    qemu_log_mask(LOG_UNIMP, "%s: write to 0x%" HWADDR_PRIx "\n",
                  TYPE_QCOM_PMIC_ARB, addr);
}

static uint64_t arb_write_read(void *opaque, hwaddr addr, unsigned size)
{
    QcomPmicArbState *s = opaque;
    unsigned id = addr / WRITE_STRIDE;

    if (id >= ARRAY_SIZE(pmic_peripherals)) {
        return 0;
    }
    if (addr % WRITE_STRIDE == CHANNEL_IRQ_ENABLE) {
        return s->irq_enable[id];
    }
    return arb_channel_read(&s->write_channel[id], addr % WRITE_STRIDE);
}

static void arb_write_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
    QcomPmicArbState *s = opaque;
    unsigned id = addr / WRITE_STRIDE;

    if (id >= ARRAY_SIZE(pmic_peripherals)) {
        return;
    }
    if (addr % WRITE_STRIDE == CHANNEL_IRQ_ENABLE) {
        s->irq_enable[id] = val;
        return;
    }
    arb_channel_write(s, &s->write_channel[id], id, addr % WRITE_STRIDE, val,
                      true);
}

/* Every processor of the chip has its own set; Android's is the first */
static uint64_t arb_read_read(void *opaque, hwaddr addr, unsigned size)
{
    QcomPmicArbState *s = opaque;
    unsigned id = addr / READ_STRIDE;

    return id < ARRAY_SIZE(pmic_peripherals) ?
           arb_channel_read(&s->read_channel[id], addr % READ_STRIDE) : 0;
}

static void arb_read_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    QcomPmicArbState *s = opaque;
    unsigned id = addr / READ_STRIDE;

    if (id < ARRAY_SIZE(pmic_peripherals)) {
        arb_channel_write(s, &s->read_channel[id], id, addr % READ_STRIDE,
                          val, false);
    }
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

static void arb_reset_hold(Object *obj, ResetType type)
{
    QcomPmicArbState *s = QCOM_PMIC_ARB(obj);

    memset(s->write_channel, 0, sizeof(s->write_channel));
    memset(s->read_channel, 0, sizeof(s->read_channel));
    memset(s->irq_enable, 0, sizeof(s->irq_enable));
    memset(s->regs, 0, sizeof(s->regs));
    for (int i = 0; i < QCOM_PMIC_ARB_NUM_SLAVES; i++) {
        s->regs[i << 16 | PMIC_REVISION4] = 1;
        s->regs[i << 16 | PMIC_TYPE] = PMIC_TYPE_QUALCOMM;
        s->regs[i << 16 | PMIC_SUBTYPE] = pmic_subtypes[i];
    }
    for (int i = 0; i < ARRAY_SIZE(pmic_peripherals); i++) {
        uint8_t *regs = &s->regs[pmic_peripherals[i] << 8];

        if (PMIC_IS_PIN(pmic_peripherals[i])) {
            regs[PMIC_PIN_TYPE] = PMIC_PIN_TYPE_VALUE;
            regs[PMIC_PIN_SUBTYPE] = PMIC_PIN_LOW_VOLTAGE;
        }
    }
}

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
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(write_channel, QcomPmicArbState,
                             QCOM_PMIC_ARB_NUM_PERIPHERALS, 1,
                             arb_channel_vmstate, QcomPmicChannel),
        VMSTATE_STRUCT_ARRAY(read_channel, QcomPmicArbState,
                             QCOM_PMIC_ARB_NUM_PERIPHERALS, 1,
                             arb_channel_vmstate, QcomPmicChannel),
        VMSTATE_UINT32_ARRAY(irq_enable, QcomPmicArbState,
                             QCOM_PMIC_ARB_NUM_PERIPHERALS),
        VMSTATE_UINT8_ARRAY(regs, QcomPmicArbState,
                            QCOM_PMIC_ARB_NUM_SLAVES * 0x10000),
        VMSTATE_END_OF_LIST()
    },
};

static void arb_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "Qualcomm PMIC arbiter";
    dc->vmsd = &arb_vmstate;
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

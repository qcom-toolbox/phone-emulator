/*
 * Qualcomm RPMh: requests to the always-on processor
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Software writes a set of commands into a "TCS" and triggers it. The
 * always-on processor then changes voltages, power levels and bus speeds, and
 * answers. Here every request is accepted at once and only remembered, also
 * when that processor runs its own program (qcom_aop.c).
 *
 * Registers and the command database's format: drivers/soc/qcom/rpmh-rsc.c and
 * cmd-db.c in Linux. The phone's firmware brings its own database. The one here
 * is for a kernel that is started without the firmware, so
 *  - names are those that Linux looks for on the SM6350 and SM7225;
 *  - addresses, power levels and bus parameters are made up.
 */

#include "qemu/osdep.h"
#include "hw/misc/qcom_rpmh.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/module.h"

/* Registers of a "DRV", the interface of one user */
#define DRV_ID              0x00
#define DRV_ID_VALUE        0x00020700  /* Linux knows no other before 3.0 */
/*
 * Its sequencer, for sleep, which does not run here. The always-on processor
 * needs room for its program: four steps in each word. The sizes are guesses.
 */
#define DRV_SEQUENCER       0x08
#define DRV_SEQUENCER_VALUE (4 << 24 | 32 << 16 | 4 << 8 | 16)
#define DRV_CONFIG          0x0c
/* The next ones begin at the property "tcs-base" */
#define DRV_IRQ_ENABLE      0x00
#define DRV_IRQ_STATUS      0x04
#define DRV_IRQ_CLEAR       0x08

/* Registers of a TCS, relative to the same */
#define TCS_SIZE            672
#define TCS_CONTROL         0x14
#define TCS_CONTROL_ENABLE  BIT(16)
#define TCS_CONTROL_TRIGGER BIT(24)
#define TCS_STATUS          0x18
#define TCS_STATUS_IDLE     BIT(0)
#define TCS_CMD_ENABLE      0x1c
#define TCS_CMD(n)          (0x30 + (n) * 20)
#define TCS_CMD_MSGID       0x00
#define TCS_CMD_MSGID_WRITE BIT(16)
#define TCS_CMD_ADDR        0x04
#define TCS_CMD_DATA        0x08
#define TCS_CMD_STATUS      0x0c
#define TCS_CMD_STATUS_DONE (BIT(8) | BIT(16))
#define TCS_CMD_RESPONSE    0x10
/* What fits in the registers */
#define MAX_TCS             32
#define MAX_COMMANDS        31

static void rpmh_update_irq(QcomRpmhState *s, unsigned drv)
{
    uint32_t enabled = s->regs[(drv * QCOM_RPMH_DRV_SIZE + s->tcs_base +
                                DRV_IRQ_ENABLE) / 4];

    qemu_set_irq(s->irq[drv], (s->irq_status[drv] & enabled) != 0);
}

static void rpmh_run(QcomRpmhState *s, unsigned drv, unsigned tcs)
{
    uint32_t *regs = &s->regs[(drv * QCOM_RPMH_DRV_SIZE + s->tcs_base +
                               tcs * TCS_SIZE) / 4];

    for (unsigned i = 0; i < s->num_commands; i++) {
        uint32_t *cmd = &regs[TCS_CMD(i) / 4];
        uint32_t resource = extract32(cmd[TCS_CMD_ADDR / 4], 2, 18);

        if (!(regs[TCS_CMD_ENABLE / 4] & BIT(i))) {
            continue;
        }
        if (cmd[TCS_CMD_MSGID / 4] & TCS_CMD_MSGID_WRITE) {
            s->resources[resource] = cmd[TCS_CMD_DATA / 4];
        } else {
            cmd[TCS_CMD_RESPONSE / 4] = s->resources[resource];
        }
        cmd[TCS_CMD_STATUS / 4] = TCS_CMD_STATUS_DONE;
    }
    s->irq_status[drv] |= BIT(tcs);
}

static uint64_t rpmh_read(void *opaque, hwaddr addr, unsigned size)
{
    QcomRpmhState *s = opaque;
    unsigned drv = addr / QCOM_RPMH_DRV_SIZE;
    uint32_t offset = addr % QCOM_RPMH_DRV_SIZE;
    uint32_t val;

    switch (offset) {
    case DRV_ID:
        return DRV_ID_VALUE;
    case DRV_SEQUENCER:
        return DRV_SEQUENCER_VALUE;
    case DRV_CONFIG:
        val = (uint32_t)s->num_commands << 27;
        for (int i = 0; i < s->num_drvs; i++) {
            val |= s->num_tcs << (6 * i);
        }
        return val;
    }
    if (offset == s->tcs_base + DRV_IRQ_STATUS) {
        return s->irq_status[drv];
    }
    if (offset >= s->tcs_base &&
        offset < s->tcs_base + s->num_tcs * TCS_SIZE &&
        (offset - s->tcs_base) % TCS_SIZE == TCS_STATUS) {
        return TCS_STATUS_IDLE;
    }
    return s->regs[addr / 4];
}

static void rpmh_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    QcomRpmhState *s = opaque;
    unsigned drv = addr / QCOM_RPMH_DRV_SIZE;
    uint32_t offset = addr % QCOM_RPMH_DRV_SIZE;
    uint32_t old = s->regs[addr / 4];
    uint32_t start = TCS_CONTROL_ENABLE | TCS_CONTROL_TRIGGER;

    if (offset == s->tcs_base + DRV_IRQ_CLEAR) {
        s->irq_status[drv] &= ~val;
    } else {
        s->regs[addr / 4] = val;
        if (offset >= s->tcs_base &&
            offset < s->tcs_base + s->num_tcs * TCS_SIZE &&
            (offset - s->tcs_base) % TCS_SIZE == TCS_CONTROL &&
            (val & start) == start && (old & start) != start) {
            rpmh_run(s, drv, (offset - s->tcs_base) / TCS_SIZE);
        }
    }
    rpmh_update_irq(s, drv);
}

static const MemoryRegionOps rpmh_ops = {
    .read = rpmh_read,
    .write = rpmh_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

/* The command database */

enum {
    DB_LEVELS = 3,              /* Power levels of a supply */
    DB_REGULATORS = 4,          /* Regulators and clock buffers */
    DB_BUSES = 5,               /* Bus clocks */
};

typedef struct QEMU_PACKED DbEntry {
    char name[8];
    uint32_t priority[2];
    uint32_t addr;
    uint16_t len;
    uint16_t offset;
} DbEntry;

typedef struct QEMU_PACKED DbHeader {
    uint32_t version;
    uint8_t magic[4];
    struct QEMU_PACKED {
        uint16_t kind;
        uint16_t entries;
        uint16_t data;
        uint16_t count;
        uint16_t version;
        uint16_t reserved[3];
    } kinds[8];
    uint32_t checksum;
    uint32_t reserved;
} DbHeader;

static const char *const db_levels[] = {
    "cx.lvl", "mx.lvl", "gfx.lvl", "lcx.lvl", "lmx.lvl", "mss.lvl", "xo.lvl",
    "qphy.lvl",
};

static const char *const db_regulators[] = {
    /* PM6350 */
    "smpa1", "smpa2", "smpa3", "smpa4", "smpa5",
    "ldoa1", "ldoa2", "ldoa3", "ldoa4", "ldoa5", "ldoa6", "ldoa7", "ldoa8",
    "ldoa9", "ldoa10", "ldoa11", "ldoa12", "ldoa13", "ldoa14", "ldoa15",
    "ldoa16", "ldoa17", "ldoa18", "ldoa19", "ldoa20", "ldoa21", "ldoa22",
    "lnbclkg2", "lnbclkg3",
    /* PM6150L */
    "smpe1", "smpe2", "smpe3", "smpe4", "smpe5", "smpe6", "smpe7", "smpe8",
    "ldoe1", "ldoe2", "ldoe3", "ldoe4", "ldoe5", "ldoe6", "ldoe7", "ldoe8",
    "ldoe9", "ldoe10", "ldoe11", "bobe1",
};

static const char *const db_buses[] = {
    "ACV", "CE0", "CN0", "CN1", "CO0", "CO2", "CO3", "MC0", "MM0", "MM1",
    "MM2", "MM3", "QUP0", "SH0", "SH2", "SH3", "SH4", "SN0", "SN1", "SN2",
    "SN3", "SN4", "SN5", "SN6", "SN10", "IP0",
};

/* From "off" to "turbo", in the unit that software uses for them */
static const uint16_t db_level_data[] = {
    0, 16, 48, 64, 128, 192, 256, 320, 384, 416,
};

void *qcom_rpmh_command_db(size_t *size)
{
    static const struct {
        int kind;
        const char *const *names;
        int count;
    } kinds[] = {
        { DB_LEVELS, db_levels, ARRAY_SIZE(db_levels) },
        { DB_REGULATORS, db_regulators, ARRAY_SIZE(db_regulators) },
        { DB_BUSES, db_buses, ARRAY_SIZE(db_buses) },
    };
    static const uint8_t magic[] = { 0xdb, 0x30, 0x03, 0x0c };
    g_autoptr(GByteArray) body = g_byte_array_new();
    DbHeader header = { .version = cpu_to_le32(1) };
    uint8_t *db;

    memcpy(header.magic, magic, sizeof(magic));
    for (int k = 0; k < ARRAY_SIZE(kinds); k++) {
        g_autoptr(GByteArray) data = g_byte_array_new();

        header.kinds[k].kind = cpu_to_le16(kinds[k].kind);
        header.kinds[k].entries = cpu_to_le16(body->len);
        header.kinds[k].count = cpu_to_le16(kinds[k].count);
        for (int i = 0; i < kinds[k].count; i++) {
            DbEntry entry = {
                .addr = cpu_to_le32(kinds[k].kind << 16 | (i + 1) * 0x10),
                .offset = cpu_to_le16(data->len),
            };

            memcpy(entry.name, kinds[k].names[i],
                   MIN(strlen(kinds[k].names[i]), sizeof(entry.name)));
            if (kinds[k].kind == DB_LEVELS) {
                for (int l = 0; l < ARRAY_SIZE(db_level_data); l++) {
                    uint16_t level = cpu_to_le16(db_level_data[l]);

                    g_byte_array_append(data, (uint8_t *)&level,
                                        sizeof(level));
                }
            } else if (kinds[k].kind == DB_BUSES) {
                /* Unit in kB/s, bytes per cycle, clock domain, unused */
                static const uint8_t bus[8] = { 0xe8, 0x03, 0, 0, 4, 0, 0, 0 };

                g_byte_array_append(data, bus, sizeof(bus));
            }
            entry.len = cpu_to_le16(data->len - le16_to_cpu(entry.offset));
            g_byte_array_append(body, (uint8_t *)&entry, sizeof(entry));
        }
        header.kinds[k].data = cpu_to_le16(body->len);
        g_byte_array_append(body, data->data, data->len);
        /* Entries are aligned */
        while (body->len % 4) {
            g_byte_array_append(body, (const uint8_t *)"", 1);
        }
    }
    *size = sizeof(header) + body->len;
    db = g_malloc(*size);
    memcpy(db, &header, sizeof(header));
    memcpy(db + sizeof(header), body->data, body->len);
    return db;
}

static void rpmh_reset_hold(Object *obj, ResetType type)
{
    QcomRpmhState *s = QCOM_RPMH(obj);

    memset(s->regs, 0, sizeof(s->regs));
    memset(s->irq_status, 0, sizeof(s->irq_status));
    memset(s->resources, 0, sizeof(s->resources));
}

static void rpmh_realize(DeviceState *dev, Error **errp)
{
    QcomRpmhState *s = QCOM_RPMH(dev);

    if (!s->num_drvs || s->num_drvs > QCOM_RPMH_NUM_DRVS ||
        s->num_tcs > MAX_TCS || s->tcs_base % 4 ||
        s->tcs_base + (s->num_tcs + 1) * TCS_SIZE > QCOM_RPMH_DRV_SIZE ||
        s->num_commands > MAX_COMMANDS) {
        error_setg(errp, "too many or no users, sets or commands");
        return;
    }
    memory_region_init_io(&s->iomem, OBJECT(dev), &rpmh_ops, s, TYPE_QCOM_RPMH,
                          s->num_drvs * QCOM_RPMH_DRV_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->iomem);
    for (int i = 0; i < s->num_drvs; i++) {
        sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->irq[i]);
    }
}

static const Property rpmh_properties[] = {
    DEFINE_PROP_UINT32("num-drvs", QcomRpmhState, num_drvs,
                       QCOM_RPMH_NUM_DRVS),
    DEFINE_PROP_UINT32("num-tcs", QcomRpmhState, num_tcs, 9),
    DEFINE_PROP_UINT32("tcs-base", QcomRpmhState, tcs_base, 0xd00),
    DEFINE_PROP_UINT32("num-commands", QcomRpmhState, num_commands, 16),
};

static const VMStateDescription rpmh_vmstate = {
    .name = TYPE_QCOM_RPMH,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, QcomRpmhState,
                             QCOM_RPMH_NUM_DRVS * QCOM_RPMH_DRV_SIZE / 4),
        VMSTATE_UINT32_ARRAY(irq_status, QcomRpmhState, QCOM_RPMH_NUM_DRVS),
        VMSTATE_UINT32_ARRAY(resources, QcomRpmhState,
                             QCOM_RPMH_NUM_RESOURCES),
        VMSTATE_END_OF_LIST()
    },
};

static void rpmh_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "Qualcomm RPMh";
    dc->realize = rpmh_realize;
    dc->vmsd = &rpmh_vmstate;
    device_class_set_props(dc, rpmh_properties);
    RESETTABLE_CLASS(klass)->phases.hold = rpmh_reset_hold;
}

static const TypeInfo rpmh_types[] = {
    {
        .name = TYPE_QCOM_RPMH,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(QcomRpmhState),
        .class_init = rpmh_class_init,
    },
};

DEFINE_TYPES(rpmh_types)

/*
 * Qualcomm SPMI PMIC arbiter, version 2
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Software reaches PMIC registers through channels, each bound to one PMIC
 * peripheral. Transfers finish at once, and a PM8916 is the only slave. Only
 * the interrupts of the first execution environment have an output.
 *
 * Register layout from Little Kernel (platform/msm_shared/spmi.c) and
 * U-Boot (drivers/spmi/spmi-msm.c), interrupts from Linux
 * (drivers/spmi/spmi-pmic-arb.c).
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/misc/msm_spmi_arb.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "qemu/bitops.h"
#include "qemu/log.h"
#include "qemu/module.h"

#define CORE_SIZE               0x1000
#define CORE_HW_VERSION         0x000
#define CORE_CHANNEL_MAP        0x800
#define HW_VERSION_2_1          0x20010000

#define CHANNEL_SIZE            0x8000
/* Each execution environment has its own page; they share registers here */
#define CHANNEL_EE_SIZE         0x1000
#define CHANNELS_SIZE           0x400000

#define INTR_SIZE               0x200000
#define INTR_PERIPH_SIZE        0x1000
#define INTR_ENABLE             0x0
#define INTR_STATUS             0x4
#define INTR_CLEAR              0x8
#define INTR_OWNER_STATUS       0x100000
#define CNFG_SIZE               (MSM_SPMI_NUM_CONFIG * 4)
#define CNFG_OWNER              0x700

#define CHNL_CMD                0x00
#define CHNL_CONFIG             0x04
#define CHNL_STATUS             0x08
#define CHNL_WDATA0             0x10
#define CHNL_WDATA1             0x14
#define CHNL_RDATA0             0x18
#define CHNL_RDATA1             0x1c

#define CMD_OPCODE(cmd)         extract32(cmd, 27, 5)
#define CMD_OFFSET(cmd)         extract32(cmd, 4, 8)
#define CMD_LEN(cmd)            (extract32(cmd, 0, 3) + 1)
#define OPC_EXT_WRITEL          0
#define OPC_EXT_READL           1

#define STATUS_DONE             BIT(0)
#define STATUS_FAILURE          BIT(1)
#define STATUS_DENIED           BIT(2)

static uint64_t spmi_core_read(void *opaque, hwaddr addr, unsigned size)
{
    unsigned ch = (addr - CORE_CHANNEL_MAP) / 4;

    if (addr == CORE_HW_VERSION) {
        return HW_VERSION_2_1;
    }
    if (addr >= CORE_CHANNEL_MAP && ch < MSM_SPMI_NUM_CHANNELS) {
        return MSM_SPMI_ARB(opaque)->channel_map[ch];
    }
    qemu_log_mask(LOG_UNIMP,
                  "%s: unimplemented core read at 0x%" HWADDR_PRIx "\n",
                  TYPE_MSM_SPMI_ARB, addr);
    return 0;
}

static void spmi_core_write(void *opaque, hwaddr addr, uint64_t value,
                            unsigned size)
{
    unsigned ch = (addr - CORE_CHANNEL_MAP) / 4;

    if (addr >= CORE_CHANNEL_MAP && ch < MSM_SPMI_NUM_CHANNELS) {
        MSM_SPMI_ARB(opaque)->channel_map[ch] = value;
        return;
    }
    qemu_log_mask(LOG_UNIMP,
                  "%s: unimplemented core write at 0x%" HWADDR_PRIx
                  ", value 0x%" PRIx64 "\n",
                  TYPE_MSM_SPMI_ARB, addr, value);
}

static const MemoryRegionOps spmi_core_ops = {
    .read = spmi_core_read,
    .write = spmi_core_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static void spmi_command(MsmSpmiChannels *v, unsigned ch, uint32_t cmd)
{
    Pm8916State *pmic = v->arb->pmic;
    unsigned len = CMD_LEN(cmd);
    unsigned sid;
    uint16_t addr;

    /* PPID: slave ID, then the upper half of the register address */
    sid = extract32(v->arb->channel_map[ch], 16, 4);
    addr = extract32(v->arb->channel_map[ch], 8, 8) << 8 | CMD_OFFSET(cmd);
    if (sid >= PM8916_NUM_SIDS) {
        /* No such slave on the bus, so nobody acknowledges */
        v->status[ch] = STATUS_DONE | STATUS_FAILURE;
        return;
    }

    switch (CMD_OPCODE(cmd)) {
    case OPC_EXT_WRITEL:
        if (v->observer) {
            v->status[ch] = STATUS_DONE | STATUS_DENIED;
            return;
        }
        for (int i = 0; i < len; i++) {
            pm8916_write(pmic, sid, addr + i,
                         extract32(v->wdata[ch][i / 4], i % 4 * 8, 8));
        }
        break;
    case OPC_EXT_READL:
        v->rdata[ch][0] = v->rdata[ch][1] = 0;
        for (int i = 0; i < len; i++) {
            v->rdata[ch][i / 4] |=
                (uint32_t)pm8916_read(pmic, sid, addr + i) << (i % 4 * 8);
        }
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "%s: unimplemented opcode %u\n",
                      TYPE_MSM_SPMI_ARB, CMD_OPCODE(cmd));
        v->status[ch] = STATUS_DONE | STATUS_FAILURE;
        return;
    }
    v->status[ch] = STATUS_DONE;
}

static uint64_t spmi_chnl_read(void *opaque, hwaddr addr, unsigned size)
{
    MsmSpmiChannels *v = opaque;
    unsigned ch = addr / CHANNEL_SIZE;

    switch (addr % CHANNEL_EE_SIZE) {
    case CHNL_CMD:
        return 0;
    case CHNL_CONFIG:
        return v->config[ch];
    case CHNL_STATUS:
        return v->status[ch];
    case CHNL_WDATA0:
    case CHNL_WDATA1:
        return v->wdata[ch][(addr % CHANNEL_EE_SIZE - CHNL_WDATA0) / 4];
    case CHNL_RDATA0:
    case CHNL_RDATA1:
        return v->rdata[ch][(addr % CHANNEL_EE_SIZE - CHNL_RDATA0) / 4];
    }
    qemu_log_mask(LOG_UNIMP,
                  "%s: unimplemented channel read at 0x%" HWADDR_PRIx "\n",
                  TYPE_MSM_SPMI_ARB, addr);
    return 0;
}

static void spmi_chnl_write(void *opaque, hwaddr addr, uint64_t value,
                            unsigned size)
{
    MsmSpmiChannels *v = opaque;
    unsigned ch = addr / CHANNEL_SIZE;

    switch (addr % CHANNEL_EE_SIZE) {
    case CHNL_CMD:
        spmi_command(v, ch, value);
        break;
    case CHNL_CONFIG:
        v->config[ch] = value;
        break;
    case CHNL_WDATA0:
    case CHNL_WDATA1:
        v->wdata[ch][(addr % CHANNEL_EE_SIZE - CHNL_WDATA0) / 4] = value;
        break;
    default:
        qemu_log_mask(LOG_UNIMP,
                      "%s: unimplemented channel write at 0x%" HWADDR_PRIx
                      ", value 0x%" PRIx64 "\n",
                      TYPE_MSM_SPMI_ARB, addr, value);
        break;
    }
}

static const MemoryRegionOps spmi_chnl_ops = {
    .read = spmi_chnl_read,
    .write = spmi_chnl_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

/* Channels of an environment with an interrupt, 32 at a time */
static uint32_t spmi_owner_status(MsmSpmiArbState *s, unsigned ee,
                                  unsigned word)
{
    uint32_t val = 0;

    for (unsigned i = 0; i < 32 && word * 32 + i < MSM_SPMI_NUM_CHANNELS;
         i++) {
        unsigned ch = word * 32 + i;

        if (s->irq_status[ch] && (s->irq_enable[ch] & 1) &&
            extract32(s->config[CNFG_OWNER / 4 + ch], 0, 3) == ee) {
            val |= BIT(i);
        }
    }
    return val;
}

static void spmi_update_irq(MsmSpmiArbState *s)
{
    bool level = false;

    for (unsigned i = 0; i < MSM_SPMI_NUM_CHANNELS / 32; i++) {
        level |= spmi_owner_status(s, 0, i);
    }
    qemu_set_irq(s->irq, level);
}

static void spmi_pmic_irq(void *opaque, uint16_t periph, uint8_t mask)
{
    MsmSpmiArbState *s = opaque;

    for (unsigned ch = 0; ch < MSM_SPMI_NUM_CHANNELS; ch++) {
        if (extract32(s->channel_map[ch], 8, 12) == periph) {
            s->irq_status[ch] |= mask;
            break;
        }
    }
    spmi_update_irq(s);
}

static uint64_t spmi_intr_read(void *opaque, hwaddr addr, unsigned size)
{
    MsmSpmiArbState *s = opaque;
    unsigned ch = addr / INTR_PERIPH_SIZE;

    if (addr >= INTR_OWNER_STATUS) {
        addr -= INTR_OWNER_STATUS;
        return spmi_owner_status(s, addr / 0x1000, addr % 0x1000 / 4);
    }
    if (ch < MSM_SPMI_NUM_CHANNELS) {
        switch (addr % INTR_PERIPH_SIZE) {
        case INTR_ENABLE:
            return s->irq_enable[ch];
        case INTR_STATUS:
            return s->irq_status[ch];
        }
    }
    return 0;
}

static void spmi_intr_write(void *opaque, hwaddr addr, uint64_t value,
                            unsigned size)
{
    MsmSpmiArbState *s = opaque;
    unsigned ch = addr / INTR_PERIPH_SIZE;

    if (ch < MSM_SPMI_NUM_CHANNELS) {
        switch (addr % INTR_PERIPH_SIZE) {
        case INTR_ENABLE:
            s->irq_enable[ch] = value;
            break;
        case INTR_CLEAR:
            s->irq_status[ch] &= ~value;
            break;
        }
        spmi_update_irq(s);
    }
}

static const MemoryRegionOps spmi_intr_ops = {
    .read = spmi_intr_read,
    .write = spmi_intr_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static uint64_t spmi_cnfg_read(void *opaque, hwaddr addr, unsigned size)
{
    return MSM_SPMI_ARB(opaque)->config[addr / 4];
}

static void spmi_cnfg_write(void *opaque, hwaddr addr, uint64_t value,
                            unsigned size)
{
    MSM_SPMI_ARB(opaque)->config[addr / 4] = value;
    spmi_update_irq(opaque);
}

static const MemoryRegionOps spmi_cnfg_ops = {
    .read = spmi_cnfg_read,
    .write = spmi_cnfg_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static void spmi_reset_hold(Object *obj, ResetType type)
{
    MsmSpmiArbState *s = MSM_SPMI_ARB(obj);

    for (int i = 0; i < ARRAY_SIZE(s->view); i++) {
        MsmSpmiChannels *v = &s->view[i];

        memset(v->config, 0, sizeof(v->config));
        /* SBL1 checks that a channel is idle before its first command */
        for (int ch = 0; ch < MSM_SPMI_NUM_CHANNELS; ch++) {
            v->status[ch] = STATUS_DONE;
        }
        memset(v->wdata, 0, sizeof(v->wdata));
        memset(v->rdata, 0, sizeof(v->rdata));
    }
    memset(s->irq_status, 0, sizeof(s->irq_status));
    memset(s->irq_enable, 0, sizeof(s->irq_enable));
    memset(s->config, 0, sizeof(s->config));
    spmi_update_irq(s);
    /* As SBL1 would leave it, for when it is skipped */
    for (int i = 0; i < MSM_SPMI_NUM_CHANNELS; i++) {
        s->channel_map[i] = i < pm8916_num_periphs ? pm8916_periphs[i] << 8
                                                   : 0;
    }
}

static void spmi_init(Object *obj)
{
    MsmSpmiArbState *s = MSM_SPMI_ARB(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->core, obj, &spmi_core_ops, s, "msm-spmi-core",
                          CORE_SIZE);
    sysbus_init_mmio(sbd, &s->core);
    for (int i = 0; i < ARRAY_SIZE(s->view); i++) {
        MsmSpmiChannels *v = &s->view[i];

        v->arb = s;
        v->observer = i == 1;
        memory_region_init_io(&v->iomem, obj, &spmi_chnl_ops, v,
                              v->observer ? "msm-spmi-obsrvr"
                                          : "msm-spmi-chnls",
                              CHANNELS_SIZE);
        sysbus_init_mmio(sbd, &v->iomem);
    }
    memory_region_init_io(&s->intr, obj, &spmi_intr_ops, s, "msm-spmi-intr",
                          INTR_SIZE);
    sysbus_init_mmio(sbd, &s->intr);
    memory_region_init_io(&s->cnfg, obj, &spmi_cnfg_ops, s, "msm-spmi-cnfg",
                          CNFG_SIZE);
    sysbus_init_mmio(sbd, &s->cnfg);
    sysbus_init_irq(sbd, &s->irq);
}

static void spmi_realize(DeviceState *dev, Error **errp)
{
    MsmSpmiArbState *s = MSM_SPMI_ARB(dev);

    if (!s->pmic) {
        error_setg(errp, "%s: 'pmic' link is not set", TYPE_MSM_SPMI_ARB);
        return;
    }
    pm8916_set_irq_func(s->pmic, spmi_pmic_irq, s);
}

static const VMStateDescription vmstate_spmi_channels = {
    .name = "msm-spmi-channels",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(config, MsmSpmiChannels, MSM_SPMI_NUM_CHANNELS),
        VMSTATE_UINT32_ARRAY(status, MsmSpmiChannels, MSM_SPMI_NUM_CHANNELS),
        VMSTATE_UINT32_2DARRAY(wdata, MsmSpmiChannels,
                               MSM_SPMI_NUM_CHANNELS, 2),
        VMSTATE_UINT32_2DARRAY(rdata, MsmSpmiChannels,
                               MSM_SPMI_NUM_CHANNELS, 2),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_spmi = {
    .name = TYPE_MSM_SPMI_ARB,
    .version_id = 2,
    .minimum_version_id = 2,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(view, MsmSpmiArbState, 2, 1,
                             vmstate_spmi_channels, MsmSpmiChannels),
        VMSTATE_UINT32_ARRAY(channel_map, MsmSpmiArbState,
                             MSM_SPMI_NUM_CHANNELS),
        VMSTATE_UINT8_ARRAY(irq_status, MsmSpmiArbState,
                            MSM_SPMI_NUM_CHANNELS),
        VMSTATE_UINT32_ARRAY(irq_enable, MsmSpmiArbState,
                             MSM_SPMI_NUM_CHANNELS),
        VMSTATE_UINT32_ARRAY(config, MsmSpmiArbState, MSM_SPMI_NUM_CONFIG),
        VMSTATE_END_OF_LIST()
    }
};

static const Property spmi_properties[] = {
    DEFINE_PROP_LINK("pmic", MsmSpmiArbState, pmic, TYPE_PM8916,
                     Pm8916State *),
};

static void spmi_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->desc = "Qualcomm SPMI PMIC arbiter";
    dc->realize = spmi_realize;
    dc->vmsd = &vmstate_spmi;
    device_class_set_props(dc, spmi_properties);
    rc->phases.hold = spmi_reset_hold;
}

static const TypeInfo spmi_types[] = {
    {
        .name = TYPE_MSM_SPMI_ARB,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(MsmSpmiArbState),
        .instance_init = spmi_init,
        .class_init = spmi_class_init,
    },
};

DEFINE_TYPES(spmi_types)

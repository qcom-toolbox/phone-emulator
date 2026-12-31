/*
 * Qualcomm IPCC: signals between the processors of a chip
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Each processor ("client") has a page, in which it sends signals to others
 * and finds out what it received. Registers: drivers/mailbox/qcom-ipcc.c in
 * Linux.
 */

#include "qemu/osdep.h"
#include "hw/misc/qcom_ipcc.h"
#include "hw/core/irq.h"
#include "migration/vmstate.h"
#include "qemu/bitops.h"
#include "qemu/log.h"
#include "qemu/module.h"

#define IPCC_PAGE           0x1000
#define IPCC_CONFIG         0x08
#define IPCC_CONFIG_READ_CLEARS BIT(0)
#define IPCC_SEND           0x0c
#define IPCC_RECEIVED       0x10
#define IPCC_ENABLE         0x14
#define IPCC_DISABLE        0x18
#define IPCC_CLEAR          0x1c
#define IPCC_CLEAR_ALL      0x38
#define IPCC_NONE           UINT32_MAX

/* A signal in a register: the other client, and the number */
#define IPCC_OTHER(val)     extract32(val, 16, 16)
#define IPCC_SIGNAL(val)    extract32(val, 0, 16)

static unsigned ipcc_index(unsigned receiver, unsigned sender)
{
    return receiver * QCOM_IPCC_NUM_CLIENTS + sender;
}

static uint32_t ipcc_first(QcomIpccState *s, unsigned receiver)
{
    for (int i = 0; i < QCOM_IPCC_NUM_CLIENTS; i++) {
        unsigned n = ipcc_index(receiver, i);
        uint32_t active = s->pending[n] & s->enabled[n];

        if (active) {
            return i << 16 | ctz32(active);
        }
    }
    return IPCC_NONE;
}

static void ipcc_update_irq(QcomIpccState *s, unsigned receiver)
{
    qemu_set_irq(s->irq[receiver], ipcc_first(s, receiver) != IPCC_NONE);
}

void qcom_ipcc_enable(QcomIpccState *s, unsigned receiver, unsigned sender,
                      uint32_t mask)
{
    if (receiver < QCOM_IPCC_NUM_CLIENTS && sender < QCOM_IPCC_NUM_CLIENTS) {
        s->enabled[ipcc_index(receiver, sender)] |= mask;
        ipcc_update_irq(s, receiver);
    }
}

void qcom_ipcc_send(QcomIpccState *s, unsigned sender, unsigned receiver,
                    unsigned signal)
{
    if (sender < QCOM_IPCC_NUM_CLIENTS && receiver < QCOM_IPCC_NUM_CLIENTS &&
        signal < 32) {
        s->pending[ipcc_index(receiver, sender)] |= BIT(signal);
        ipcc_update_irq(s, receiver);
    }
}

uint32_t qcom_ipcc_take(QcomIpccState *s, unsigned receiver, unsigned sender)
{
    uint32_t bits = 0;

    if (receiver < QCOM_IPCC_NUM_CLIENTS && sender < QCOM_IPCC_NUM_CLIENTS) {
        unsigned n = ipcc_index(receiver, sender);

        bits = s->pending[n];
        s->pending[n] = 0;
        ipcc_update_irq(s, receiver);
    }
    return bits;
}

static uint64_t ipcc_read(void *opaque, hwaddr addr, unsigned size)
{
    QcomIpccState *s = opaque;
    unsigned client = addr / IPCC_PAGE;
    uint32_t val;

    switch (addr % IPCC_PAGE) {
    case IPCC_CONFIG:
        return s->config[client];
    case IPCC_RECEIVED:
        val = ipcc_first(s, client);
        if (val != IPCC_NONE &&
            (s->config[client] & IPCC_CONFIG_READ_CLEARS)) {
            s->pending[ipcc_index(client, IPCC_OTHER(val))] &=
                ~BIT(IPCC_SIGNAL(val));
            ipcc_update_irq(s, client);
        }
        return val;
    }
    return 0;
}

static void ipcc_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    QcomIpccState *s = opaque;
    unsigned client = addr / IPCC_PAGE;
    unsigned other = IPCC_OTHER(val), offset = addr % IPCC_PAGE, n;
    uint32_t bit;

    switch (offset) {
    case IPCC_CONFIG:
        s->config[client] = val;
        return;
    case IPCC_CLEAR_ALL:
        for (int i = 0; i < QCOM_IPCC_NUM_CLIENTS; i++) {
            s->pending[ipcc_index(client, i)] = 0;
        }
        ipcc_update_irq(s, client);
        return;
    case IPCC_SEND:
    case IPCC_ENABLE:
    case IPCC_DISABLE:
    case IPCC_CLEAR:
        break;
    default:
        return;
    }

    if (other >= QCOM_IPCC_NUM_CLIENTS || IPCC_SIGNAL(val) >= 32) {
        qemu_log_mask(LOG_UNIMP, "%s: signal 0x%x\n", TYPE_QCOM_IPCC,
                      (uint32_t)val);
        return;
    }
    bit = BIT(IPCC_SIGNAL(val));
    n = ipcc_index(client, other);
    if (offset == IPCC_SEND) {
        s->pending[ipcc_index(other, client)] |= bit;
        client = other;
    } else if (offset == IPCC_ENABLE) {
        s->enabled[n] |= bit;
    } else if (offset == IPCC_DISABLE) {
        s->enabled[n] &= ~bit;
    } else {
        s->pending[n] &= ~bit;
    }
    ipcc_update_irq(s, client);
}

static const MemoryRegionOps ipcc_ops = {
    .read = ipcc_read,
    .write = ipcc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void ipcc_reset_hold(Object *obj, ResetType type)
{
    QcomIpccState *s = QCOM_IPCC(obj);

    memset(s->config, 0, sizeof(s->config));
    memset(s->enabled, 0, sizeof(s->enabled));
    memset(s->pending, 0, sizeof(s->pending));
}

static void ipcc_init(Object *obj)
{
    QcomIpccState *s = QCOM_IPCC(obj);

    memory_region_init_io(&s->iomem, obj, &ipcc_ops, s, TYPE_QCOM_IPCC,
                          QCOM_IPCC_NUM_CLIENTS * IPCC_PAGE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    for (int i = 0; i < QCOM_IPCC_NUM_CLIENTS; i++) {
        sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq[i]);
    }
}

static const VMStateDescription ipcc_vmstate = {
    .name = TYPE_QCOM_IPCC,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(config, QcomIpccState, QCOM_IPCC_NUM_CLIENTS),
        VMSTATE_UINT32_ARRAY(enabled, QcomIpccState,
                             QCOM_IPCC_NUM_CLIENTS * QCOM_IPCC_NUM_CLIENTS),
        VMSTATE_UINT32_ARRAY(pending, QcomIpccState,
                             QCOM_IPCC_NUM_CLIENTS * QCOM_IPCC_NUM_CLIENTS),
        VMSTATE_END_OF_LIST()
    },
};

static void ipcc_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "Qualcomm IPCC";
    dc->vmsd = &ipcc_vmstate;
    RESETTABLE_CLASS(klass)->phases.hold = ipcc_reset_hold;
}

static const TypeInfo ipcc_types[] = {
    {
        .name = TYPE_QCOM_IPCC,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(QcomIpccState),
        .instance_init = ipcc_init,
        .class_init = ipcc_class_init,
    },
};

DEFINE_TYPES(ipcc_types)

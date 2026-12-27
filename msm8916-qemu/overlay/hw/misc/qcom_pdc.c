/*
 * Qualcomm Power Domain Controller (PDC): interrupts that wake the chip up
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Interrupts from outside pass through here, also while nothing sleeps. It
 * turns low levels and falling edges around for the interrupt controller.
 *
 * Registers: drivers/irqchip/qcom-pdc.c in Linux.
 */

#include "qemu/osdep.h"
#include "hw/misc/qcom_pdc.h"
#include "hw/core/irq.h"
#include "migration/vmstate.h"
#include "qemu/bitops.h"
#include "qemu/module.h"

#define PDC_ENABLE(pin)     (0x010 + (pin) / 32 * 4)
#define PDC_CONFIG(pin)     (0x110 + (pin) * 4)
#define CONFIG_LEVEL_LOW    0
#define CONFIG_EDGE_FALLING 2
#define CONFIG_EDGE_BOTH    7

static void pdc_update(QcomPdcState *s, int pin, bool changed)
{
    bool level = s->level[pin];

    if (!(s->regs[PDC_ENABLE(pin) / 4] & BIT(pin % 32))) {
        qemu_set_irq(s->out[pin], 0);
        return;
    }
    switch (s->regs[PDC_CONFIG(pin) / 4] & 7) {
    case CONFIG_LEVEL_LOW:
    case CONFIG_EDGE_FALLING:
        level = !level;
        break;
    case CONFIG_EDGE_BOTH:
        if (changed) {
            qemu_irq_pulse(s->out[pin]);
        }
        return;
    }
    qemu_set_irq(s->out[pin], level);
}

static void pdc_set_pin(void *opaque, int pin, int level)
{
    QcomPdcState *s = opaque;
    bool changed = s->level[pin] != !!level;

    s->level[pin] = level;
    pdc_update(s, pin, changed);
}

static uint64_t pdc_read(void *opaque, hwaddr addr, unsigned size)
{
    QcomPdcState *s = opaque;

    return s->regs[addr / 4];
}

static void pdc_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    QcomPdcState *s = opaque;

    s->regs[addr / 4] = val;
    for (int i = 0; i < QCOM_PDC_NUM_PINS; i++) {
        if (addr == PDC_ENABLE(i) || addr == PDC_CONFIG(i)) {
            pdc_update(s, i, false);
        }
    }
}

static const MemoryRegionOps pdc_ops = {
    .read = pdc_read,
    .write = pdc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

/* What is connected to the pins keeps their levels */
static void pdc_reset_hold(Object *obj, ResetType type)
{
    QcomPdcState *s = QCOM_PDC(obj);

    memset(s->regs, 0, sizeof(s->regs));
}

static void pdc_init(Object *obj)
{
    QcomPdcState *s = QCOM_PDC(obj);

    memory_region_init_io(&s->iomem, obj, &pdc_ops, s, TYPE_QCOM_PDC,
                          QCOM_PDC_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    qdev_init_gpio_in(DEVICE(obj), pdc_set_pin, QCOM_PDC_NUM_PINS);
    qdev_init_gpio_out(DEVICE(obj), s->out, QCOM_PDC_NUM_PINS);
}

static const VMStateDescription pdc_vmstate = {
    .name = TYPE_QCOM_PDC,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL_ARRAY(level, QcomPdcState, QCOM_PDC_NUM_PINS),
        VMSTATE_UINT32_ARRAY(regs, QcomPdcState, QCOM_PDC_SIZE / 4),
        VMSTATE_END_OF_LIST()
    },
};

static void pdc_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "Qualcomm Power Domain Controller";
    dc->vmsd = &pdc_vmstate;
    RESETTABLE_CLASS(klass)->phases.hold = pdc_reset_hold;
}

static const TypeInfo pdc_types[] = {
    {
        .name = TYPE_QCOM_PDC,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(QcomPdcState),
        .instance_init = pdc_init,
        .class_init = pdc_class_init,
    },
};

DEFINE_TYPES(pdc_types)

/*
 * Pin controller of the Qualcomm SM6350 and SM7225
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A pin reads as what software drives, else as what the board drives, else as
 * its pull resistor. There are no pin interrupts.
 *
 * Registers: drivers/pinctrl/qcom/pinctrl-sm6350.c in Linux.
 */

#include "qemu/osdep.h"
#include "hw/gpio/sm6350_tlmm.h"
#include "migration/vmstate.h"
#include "qemu/bitops.h"
#include "qemu/module.h"

#define PIN_SIZE        0x1000
#define PIN_CTL         0x0
#define CTL_PULL(v)     extract32(v, 0, 2)
#define CTL_PULL_UP     3
#define CTL_OE          BIT(9)
#define PIN_IO          0x4
#define IO_IN           BIT(0)
#define IO_OUT          BIT(1)

static uint64_t tlmm_read(void *opaque, hwaddr addr, unsigned size)
{
    Sm6350TlmmState *s = opaque;
    uint32_t val = s->regs[addr / 4];

    if (addr / PIN_SIZE < SM6350_TLMM_NUM_GPIOS && addr % PIN_SIZE == PIN_IO) {
        uint32_t ctl = s->regs[(addr - PIN_IO + PIN_CTL) / 4];
        unsigned pin = addr / PIN_SIZE;
        bool high = ctl & CTL_OE ? val & IO_OUT
                  : s->driven[pin] ? s->level[pin]
                  : CTL_PULL(ctl) == CTL_PULL_UP;

        return (val & IO_OUT) | (high ? IO_IN : 0);
    }
    return val;
}

static void tlmm_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    Sm6350TlmmState *s = opaque;

    s->regs[addr / 4] = val;
}

static const MemoryRegionOps tlmm_ops = {
    .read = tlmm_read,
    .write = tlmm_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void tlmm_reset_hold(Object *obj, ResetType type)
{
    memset(SM6350_TLMM(obj)->regs, 0, sizeof(SM6350_TLMM(obj)->regs));
}

/* Pins that the board never sets are not connected */
static void tlmm_set_pin(void *opaque, int pin, int level)
{
    Sm6350TlmmState *s = opaque;

    s->driven[pin] = true;
    s->level[pin] = level;
}

static void tlmm_init(Object *obj)
{
    Sm6350TlmmState *s = SM6350_TLMM(obj);

    memory_region_init_io(&s->iomem, obj, &tlmm_ops, s, TYPE_SM6350_TLMM,
                          SM6350_TLMM_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    qdev_init_gpio_in(DEVICE(obj), tlmm_set_pin, SM6350_TLMM_NUM_GPIOS);
}

static const VMStateDescription tlmm_vmstate = {
    .name = TYPE_SM6350_TLMM,
    .version_id = 2,
    .minimum_version_id = 2,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, Sm6350TlmmState, SM6350_TLMM_SIZE / 4),
        VMSTATE_BOOL_ARRAY(driven, Sm6350TlmmState, SM6350_TLMM_NUM_GPIOS),
        VMSTATE_BOOL_ARRAY(level, Sm6350TlmmState, SM6350_TLMM_NUM_GPIOS),
        VMSTATE_END_OF_LIST()
    },
};

static void tlmm_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "SM6350 pin controller";
    dc->vmsd = &tlmm_vmstate;
    RESETTABLE_CLASS(klass)->phases.hold = tlmm_reset_hold;
}

static const TypeInfo tlmm_types[] = {
    {
        .name = TYPE_SM6350_TLMM,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Sm6350TlmmState),
        .instance_init = tlmm_init,
        .class_init = tlmm_class_init,
    },
};

DEFINE_TYPES(tlmm_types)

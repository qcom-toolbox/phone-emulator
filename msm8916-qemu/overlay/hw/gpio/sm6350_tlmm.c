/*
 * Pin controller of the Qualcomm SM6350 and SM7225
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A pin reads as what software drives, else as what the board drives, else as
 * its pull resistor. A pin without any of these keeps its level. Interrupts of
 * the pins go to the processors as one; other targets get none.
 *
 * Registers: drivers/pinctrl/qcom/pinctrl-msm.c and pinctrl-sm6350.c in Linux.
 */

#include "qemu/osdep.h"
#include "hw/gpio/sm6350_tlmm.h"
#include "hw/core/irq.h"
#include "migration/vmstate.h"
#include "qemu/bitops.h"
#include "qemu/module.h"

#define PIN_SIZE        0x1000
#define PIN_CTL         0x0
#define CTL_PULL(v)     extract32(v, 0, 2)
#define CTL_PULL_DOWN   1
#define CTL_PULL_UP     3
#define CTL_OE          BIT(9)
#define PIN_IO          0x4
#define IO_IN           BIT(0)
#define IO_OUT          BIT(1)
#define PIN_IRQ_CFG     0x8
#define IRQ_ENABLE      BIT(0)
#define IRQ_HIGH        BIT(1)
#define IRQ_DETECT(v)   extract32(v, 2, 2)
#define DETECT_LEVEL    0
#define DETECT_RISING   1
#define DETECT_FALLING  2
#define DETECT_BOTH     3
#define IRQ_STATUS_EN   BIT(4)
#define IRQ_TARGET(v)   extract32(v, 5, 3)
#define TARGET_APPS     3
#define PIN_IRQ_STATUS  0xc

/*
 * Which chip this is: XBL has a table with this number for the SM7225, and
 * another one for the SM6350.
 */
#define CHIP_ID         0x9e014
#define CHIP_ID_SM7225  0x163

static uint32_t *tlmm_reg(Sm6350TlmmState *s, unsigned pin, unsigned reg)
{
    return &s->regs[(pin * PIN_SIZE + reg) / 4];
}

static void tlmm_update_irq(Sm6350TlmmState *s)
{
    bool level = false;

    for (int i = 0; i < SM6350_TLMM_NUM_GPIOS; i++) {
        uint32_t cfg = *tlmm_reg(s, i, PIN_IRQ_CFG);

        level |= *tlmm_reg(s, i, PIN_IRQ_STATUS) && (cfg & IRQ_ENABLE) &&
                 IRQ_TARGET(cfg) == TARGET_APPS;
    }
    qemu_set_irq(s->irq, level);
}

static void tlmm_update_pin(Sm6350TlmmState *s, unsigned pin)
{
    uint32_t ctl = *tlmm_reg(s, pin, PIN_CTL);
    uint32_t cfg = *tlmm_reg(s, pin, PIN_IRQ_CFG);
    bool old = s->is_high[pin], high = old, event = false;

    if (ctl & CTL_OE) {
        high = *tlmm_reg(s, pin, PIN_IO) & IO_OUT;
    } else if (s->driven[pin]) {
        high = s->level[pin];
    } else if (CTL_PULL(ctl) == CTL_PULL_UP) {
        high = true;
    } else if (CTL_PULL(ctl) == CTL_PULL_DOWN) {
        high = false;
    }
    s->is_high[pin] = high;

    switch (IRQ_DETECT(cfg)) {
    case DETECT_LEVEL:
        event = high == !!(cfg & IRQ_HIGH);
        break;
    case DETECT_RISING:
        event = !old && high;
        break;
    case DETECT_FALLING:
        event = old && !high;
        break;
    case DETECT_BOTH:
        event = old != high;
        break;
    }
    if (event && (cfg & IRQ_STATUS_EN)) {
        *tlmm_reg(s, pin, PIN_IRQ_STATUS) = 1;
    }
    if (old != high) {
        qemu_set_irq(s->out[pin], high);
    }
}

static uint64_t tlmm_read(void *opaque, hwaddr addr, unsigned size)
{
    Sm6350TlmmState *s = opaque;
    uint32_t val = s->regs[addr / 4];

    if (addr == CHIP_ID) {
        return CHIP_ID_SM7225;
    }
    if (addr / PIN_SIZE < SM6350_TLMM_NUM_GPIOS && addr % PIN_SIZE == PIN_IO) {
        return (val & IO_OUT) | (s->is_high[addr / PIN_SIZE] ? IO_IN : 0);
    }
    return val;
}

static void tlmm_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    Sm6350TlmmState *s = opaque;
    unsigned pin = addr / PIN_SIZE;

    if (pin >= SM6350_TLMM_NUM_GPIOS) {
        s->regs[addr / 4] = val;
        return;
    }
    if (addr % PIN_SIZE == PIN_IRQ_STATUS) {
        /* Cleared by writing 0; an active level sets it again below */
        s->regs[addr / 4] &= val;
    } else {
        s->regs[addr / 4] = val;
    }
    tlmm_update_pin(s, pin);
    tlmm_update_irq(s);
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
    Sm6350TlmmState *s = SM6350_TLMM(obj);

    memset(s->regs, 0, sizeof(s->regs));
    for (int i = 0; i < SM6350_TLMM_NUM_GPIOS; i++) {
        *tlmm_reg(s, i, PIN_CTL) = CTL_PULL_DOWN;
        tlmm_update_pin(s, i);
    }
    tlmm_update_irq(s);
}

/* Pins that the board never sets are not connected */
static void tlmm_set_pin(void *opaque, int pin, int level)
{
    Sm6350TlmmState *s = opaque;

    s->driven[pin] = true;
    s->level[pin] = level;
    tlmm_update_pin(s, pin);
    tlmm_update_irq(s);
}

static void tlmm_init(Object *obj)
{
    Sm6350TlmmState *s = SM6350_TLMM(obj);

    memory_region_init_io(&s->iomem, obj, &tlmm_ops, s, TYPE_SM6350_TLMM,
                          SM6350_TLMM_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    qdev_init_gpio_in(DEVICE(obj), tlmm_set_pin, SM6350_TLMM_NUM_GPIOS);
    qdev_init_gpio_out(DEVICE(obj), s->out, SM6350_TLMM_NUM_GPIOS);
}

static const VMStateDescription tlmm_vmstate = {
    .name = TYPE_SM6350_TLMM,
    .version_id = 3,
    .minimum_version_id = 3,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, Sm6350TlmmState, SM6350_TLMM_SIZE / 4),
        VMSTATE_BOOL_ARRAY(driven, Sm6350TlmmState, SM6350_TLMM_NUM_GPIOS),
        VMSTATE_BOOL_ARRAY(level, Sm6350TlmmState, SM6350_TLMM_NUM_GPIOS),
        VMSTATE_BOOL_ARRAY(is_high, Sm6350TlmmState, SM6350_TLMM_NUM_GPIOS),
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

/*
 * Qualcomm MSM8916 pin controller (TLMM)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Models GPIO input, output and interrupts. Alternate functions are stored
 * but do not route signals: peripherals are always connected to their pads.
 *
 * Register layout from the mainline Linux drivers
 * (drivers/pinctrl/qcom/pinctrl-msm.c and pinctrl-msm8916.c).
 */

#include "qemu/osdep.h"
#include "hw/gpio/msm8916_tlmm.h"
#include "hw/core/irq.h"
#include "migration/vmstate.h"
#include "qemu/bitops.h"
#include "qemu/log.h"
#include "qemu/module.h"

#define TLMM_MMIO_SIZE          0x300000

/* Each GPIO has a page of registers */
#define GPIO_CTL                0x0
#define GPIO_IN_OUT             0x4
#define GPIO_INTR_CFG           0x8
#define GPIO_INTR_STATUS        0xc

#define CTL_PULL(ctl)           extract32(ctl, 0, 2)
#define CTL_PULL_DOWN           1
#define CTL_PULL_UP             3
#define CTL_OE                  BIT(9)
#define CTL_MASK                0x3ff

#define IN_OUT_IN               BIT(0)
#define IN_OUT_OUT              BIT(1)

#define INTR_ENABLE             BIT(0)
#define INTR_POLARITY_HIGH      BIT(1)
#define INTR_DETECT(cfg)        extract32(cfg, 2, 2)
#define INTR_DETECT_LEVEL       0
#define INTR_DETECT_RISING      1
#define INTR_DETECT_FALLING     2
#define INTR_DETECT_BOTH        3
#define INTR_RAW_STATUS_EN      BIT(4)
#define INTR_TARGET(cfg)        extract32(cfg, 5, 3)
#define INTR_TARGET_APPS        4

/* Drive strength and pull of the dedicated SD/eMMC pads */
#define SDC2_CTL                0x109000
#define SDC1_CTL                0x10a000

static void tlmm_update_irq(Msm8916TlmmState *s)
{
    bool level = false;

    for (int i = 0; i < MSM8916_TLMM_NUM_GPIOS; i++) {
        uint32_t cfg = s->intr_cfg[i];

        level |= s->intr_status[i] && (cfg & INTR_ENABLE) &&
                 INTR_TARGET(cfg) == INTR_TARGET_APPS;
    }
    qemu_set_irq(s->irq, level);
}

static void tlmm_update_pad(Msm8916TlmmState *s, int i)
{
    uint32_t cfg = s->intr_cfg[i];
    bool old = s->level[i];
    bool level = old;       /* Bus keeper or floating: hold the last level */
    bool event = false;

    if (s->ctl[i] & CTL_OE) {
        level = s->outval[i];
    } else if (s->ext[i] >= 0) {
        level = s->ext[i];
    } else if (CTL_PULL(s->ctl[i]) == CTL_PULL_UP) {
        level = true;
    } else if (CTL_PULL(s->ctl[i]) == CTL_PULL_DOWN) {
        level = false;
    }
    s->level[i] = level;

    switch (INTR_DETECT(cfg)) {
    case INTR_DETECT_LEVEL:
        event = level == !!(cfg & INTR_POLARITY_HIGH);
        break;
    case INTR_DETECT_RISING:
        event = !old && level;
        break;
    case INTR_DETECT_FALLING:
        event = old && !level;
        break;
    case INTR_DETECT_BOTH:
        event = old != level;
        break;
    }
    if (event && (cfg & INTR_RAW_STATUS_EN)) {
        s->intr_status[i] = 1;
    }
    if (old != level) {
        qemu_set_irq(s->out[i], level);
    }
}

static void tlmm_set_pad(void *opaque, int n, int level)
{
    Msm8916TlmmState *s = opaque;

    s->ext[n] = level;
    tlmm_update_pad(s, n);
    tlmm_update_irq(s);
}

static uint64_t tlmm_read(void *opaque, hwaddr addr, unsigned size)
{
    Msm8916TlmmState *s = opaque;
    int i = addr / 0x1000;

    if (addr == SDC1_CTL || addr == SDC2_CTL) {
        return s->sdc_ctl[addr == SDC2_CTL];
    }
    if (i < MSM8916_TLMM_NUM_GPIOS) {
        switch (addr % 0x1000) {
        case GPIO_CTL:
            return s->ctl[i];
        case GPIO_IN_OUT:
            return (s->level[i] ? IN_OUT_IN : 0) |
                   (s->outval[i] ? IN_OUT_OUT : 0);
        case GPIO_INTR_CFG:
            return s->intr_cfg[i];
        case GPIO_INTR_STATUS:
            return s->intr_status[i];
        }
    }
    qemu_log_mask(LOG_UNIMP, "%s: unimplemented read at 0x%" HWADDR_PRIx "\n",
                  TYPE_MSM8916_TLMM, addr);
    return 0;
}

static void tlmm_write(void *opaque, hwaddr addr, uint64_t value,
                       unsigned size)
{
    Msm8916TlmmState *s = opaque;
    int i = addr / 0x1000;

    if (addr == SDC1_CTL || addr == SDC2_CTL) {
        s->sdc_ctl[addr == SDC2_CTL] = value;
        return;
    }
    if (i >= MSM8916_TLMM_NUM_GPIOS || addr % 0x1000 > GPIO_INTR_STATUS) {
        qemu_log_mask(LOG_UNIMP,
                      "%s: unimplemented write at 0x%" HWADDR_PRIx
                      ", value 0x%" PRIx64 "\n",
                      TYPE_MSM8916_TLMM, addr, value);
        return;
    }
    switch (addr % 0x1000) {
    case GPIO_CTL:
        s->ctl[i] = value & CTL_MASK;
        break;
    case GPIO_IN_OUT:
        s->outval[i] = !!(value & IN_OUT_OUT);
        break;
    case GPIO_INTR_CFG:
        s->intr_cfg[i] = value;
        break;
    case GPIO_INTR_STATUS:
        /* Cleared by writing 0; an active level sets it again below */
        s->intr_status[i] &= value;
        break;
    }
    tlmm_update_pad(s, i);
    tlmm_update_irq(s);
}

static const MemoryRegionOps tlmm_ops = {
    .read = tlmm_read,
    .write = tlmm_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static void tlmm_reset_hold(Object *obj, ResetType type)
{
    Msm8916TlmmState *s = MSM8916_TLMM(obj);

    memset(s->outval, 0, sizeof(s->outval));
    memset(s->intr_cfg, 0, sizeof(s->intr_cfg));
    memset(s->intr_status, 0, sizeof(s->intr_status));
    memset(s->sdc_ctl, 0, sizeof(s->sdc_ctl));
    for (int i = 0; i < MSM8916_TLMM_NUM_GPIOS; i++) {
        /* What is outside the chip (ext) does not change on a reset */
        s->ctl[i] = CTL_PULL_DOWN;
        tlmm_update_pad(s, i);
    }
    tlmm_update_irq(s);
}

static void tlmm_init(Object *obj)
{
    Msm8916TlmmState *s = MSM8916_TLMM(obj);

    memory_region_init_io(&s->iomem, obj, &tlmm_ops, s, TYPE_MSM8916_TLMM,
                          TLMM_MMIO_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    qdev_init_gpio_in(DEVICE(obj), tlmm_set_pad, MSM8916_TLMM_NUM_GPIOS);
    qdev_init_gpio_out(DEVICE(obj), s->out, MSM8916_TLMM_NUM_GPIOS);
    for (int i = 0; i < MSM8916_TLMM_NUM_GPIOS; i++) {
        s->ext[i] = -1;
    }
}

static const VMStateDescription vmstate_tlmm = {
    .name = TYPE_MSM8916_TLMM,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_INT32_ARRAY(ext, Msm8916TlmmState, MSM8916_TLMM_NUM_GPIOS),
        VMSTATE_UINT32_ARRAY(ctl, Msm8916TlmmState, MSM8916_TLMM_NUM_GPIOS),
        VMSTATE_UINT32_ARRAY(outval, Msm8916TlmmState, MSM8916_TLMM_NUM_GPIOS),
        VMSTATE_UINT32_ARRAY(intr_cfg, Msm8916TlmmState,
                             MSM8916_TLMM_NUM_GPIOS),
        VMSTATE_UINT32_ARRAY(intr_status, Msm8916TlmmState,
                             MSM8916_TLMM_NUM_GPIOS),
        VMSTATE_UINT32_ARRAY(level, Msm8916TlmmState, MSM8916_TLMM_NUM_GPIOS),
        VMSTATE_UINT32_ARRAY(sdc_ctl, Msm8916TlmmState, 2),
        VMSTATE_END_OF_LIST()
    }
};

static void tlmm_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->desc = "Qualcomm MSM8916 pin controller";
    dc->vmsd = &vmstate_tlmm;
    rc->phases.hold = tlmm_reset_hold;
}

static const TypeInfo tlmm_types[] = {
    {
        .name = TYPE_MSM8916_TLMM,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Msm8916TlmmState),
        .instance_init = tlmm_init,
        .class_init = tlmm_class_init,
    },
};

DEFINE_TYPES(tlmm_types)

/*
 * Qualcomm MSM8916 always-on block: sleep clock counter and PS_HOLD
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Addresses from Little Kernel (platform/msm8916/include/platform/iomap.h).
 */

#include "qemu/osdep.h"
#include "hw/misc/msm8916_mpm.h"
#include "hw/core/irq.h"
#include "migration/vmstate.h"
#include "qemu/host-utils.h"
#include "qemu/log.h"
#include "qemu/bitops.h"
#include "qemu/module.h"
#include "qemu/timer.h"

#define MPM_MMIO_SIZE           0xc000
#define MPM_SLEEP_COUNT         0x3000
/*
 * Secure watchdog. TrustZone sets it up; its registers work, but it never
 * expires here.
 */
#define MPM_WDOG_RESET          0xa000
#define MPM_WDOG_CTL            0xa004
#define MPM_WDOG_STATUS         0xa008
#define MPM_WDOG_BARK_TIME      0xa00c
#define MPM_WDOG_BITE_TIME      0xa010
#define MPM_PS_HOLD             0xb000

/* A new time has reached the slow clock's domain */
#define WDOG_TIME_SYNCED        BIT(31)

#define SLEEP_CLOCK_HZ          32768

static uint64_t mpm_read(void *opaque, hwaddr addr, unsigned size)
{
    Msm8916MpmState *s = opaque;

    switch (addr) {
    case MPM_SLEEP_COUNT:
        return (uint32_t)muldiv64(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) -
                                  s->start_ns, SLEEP_CLOCK_HZ,
                                  NANOSECONDS_PER_SECOND);
    case MPM_WDOG_RESET:
    case MPM_WDOG_STATUS:
        return 0;
    case MPM_WDOG_CTL:
        return s->wdog[0];
    case MPM_WDOG_BARK_TIME:
    case MPM_WDOG_BITE_TIME:
        return s->wdog[(addr - MPM_WDOG_BARK_TIME) / 4 + 1] | WDOG_TIME_SYNCED;
    case MPM_PS_HOLD:
        return s->ps_hold;
    }
    qemu_log_mask(LOG_UNIMP, "%s: unimplemented read at 0x%" HWADDR_PRIx "\n",
                  TYPE_MSM8916_MPM, addr);
    return 0;
}

static void mpm_write(void *opaque, hwaddr addr, uint64_t value,
                      unsigned size)
{
    Msm8916MpmState *s = opaque;

    switch (addr) {
    case MPM_WDOG_RESET:
        return;
    case MPM_WDOG_CTL:
        s->wdog[0] = value;
        return;
    case MPM_WDOG_BARK_TIME:
    case MPM_WDOG_BITE_TIME:
        s->wdog[(addr - MPM_WDOG_BARK_TIME) / 4 + 1] = value;
        return;
    case MPM_PS_HOLD:
        s->ps_hold = value & 1;
        qemu_set_irq(s->ps_hold_out, s->ps_hold);
        return;
    }
    qemu_log_mask(LOG_UNIMP,
                  "%s: unimplemented write at 0x%" HWADDR_PRIx
                  ", value 0x%" PRIx64 "\n",
                  TYPE_MSM8916_MPM, addr, value);
}

static const MemoryRegionOps mpm_ops = {
    .read = mpm_read,
    .write = mpm_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static void mpm_reset_hold(Object *obj, ResetType type)
{
    Msm8916MpmState *s = MSM8916_MPM(obj);

    /* SBL1 raises PS_HOLD early in the boot, before anything we run */
    s->ps_hold = 1;
    memset(s->wdog, 0, sizeof(s->wdog));
    s->start_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

static void mpm_init(Object *obj)
{
    Msm8916MpmState *s = MSM8916_MPM(obj);

    memory_region_init_io(&s->iomem, obj, &mpm_ops, s, TYPE_MSM8916_MPM,
                          MPM_MMIO_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    qdev_init_gpio_out(DEVICE(obj), &s->ps_hold_out, 1);
}

static const VMStateDescription vmstate_mpm = {
    .name = TYPE_MSM8916_MPM,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(ps_hold, Msm8916MpmState),
        VMSTATE_UINT32_ARRAY(wdog, Msm8916MpmState, 3),
        VMSTATE_INT64(start_ns, Msm8916MpmState),
        VMSTATE_END_OF_LIST()
    }
};

static void mpm_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->desc = "Qualcomm MSM8916 sleep clock and PS_HOLD";
    dc->vmsd = &vmstate_mpm;
    rc->phases.hold = mpm_reset_hold;
}

static const TypeInfo mpm_types[] = {
    {
        .name = TYPE_MSM8916_MPM,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Msm8916MpmState),
        .instance_init = mpm_init,
        .class_init = mpm_class_init,
    },
};

DEFINE_TYPES(mpm_types)

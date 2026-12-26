/*
 * Qualcomm MSM8916 RPM control registers
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The block next to the Cortex-M3 of the resource and power manager: signals
 * to the other processors, a watchdog, two timers and a view of the SoC.
 * There is no public description. The layout is what the original firmware does
 * with it; registers whose purpose is not known only store their value.
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "hw/core/irq.h"
#include "hw/misc/msm8916_rpm.h"
#include "migration/vmstate.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "system/address-spaces.h"

#define RPM_IPC                 0x000c
/* Watchdog: it stores its settings, and never expires */
#define RPM_WDOG_PET            0x0040
#define WDOG_PET_SYNCED         BIT(1)
#define RPM_WDOG_BARK           0x004c
#define RPM_WDOG_BITE           0x0050
#define WDOG_SYNCED             BIT(20)
/* What the RPM sees through its window */
#define RPM_WINDOW              0x0070
#define WINDOW_DDR              BIT(1)
#define WINDOW_DDR_BASE         0x80000000
/* Two frames laid out like those of the ARM memory-mapped timer */
#define RPM_TIMERS              0x3000
#define RPM_TIMER_SIZE          0x1000
#define TIMER_COUNT_LO          0x00
#define TIMER_COUNT_HI          0x04
#define TIMER_CVAL_LO           0x20
#define TIMER_CVAL_HI           0x24
#define TIMER_CTL               0x2c
#define TIMER_CTL_ENABLE        BIT(0)
#define TIMER_CTL_MASK          BIT(1)
#define TIMER_CTL_FIRED         BIT(2)

/* The period of the 19.2 MHz counter, rounded as the CPUs' timers round it */
#define COUNTER_PERIOD_NS       (NANOSECONDS_PER_SECOND / 19200000)

static uint64_t rpm_counter(void)
{
    return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / COUNTER_PERIOD_NS;
}

static bool timer_fired(Msm8916RpmTimer *t)
{
    return (t->ctl & TIMER_CTL_ENABLE) && rpm_counter() >= t->cval;
}

static void timer_update(void *opaque)
{
    Msm8916RpmTimer *t = opaque;
    bool fired = timer_fired(t);

    qemu_set_irq(t->irq, fired && !(t->ctl & TIMER_CTL_MASK));
    if ((t->ctl & TIMER_CTL_ENABLE) && !fired &&
        t->cval < INT64_MAX / COUNTER_PERIOD_NS) {
        timer_mod(t->timer, t->cval * COUNTER_PERIOD_NS);
    } else {
        timer_del(t->timer);
    }
}

static uint32_t timer_read(Msm8916RpmTimer *t, hwaddr addr)
{
    switch (addr) {
    case TIMER_COUNT_LO:
        return rpm_counter();
    case TIMER_COUNT_HI:
        return rpm_counter() >> 32;
    case TIMER_CVAL_LO:
        return t->cval;
    case TIMER_CVAL_HI:
        return t->cval >> 32;
    case TIMER_CTL:
        return t->ctl | (timer_fired(t) ? TIMER_CTL_FIRED : 0);
    }
    qemu_log_mask(LOG_UNIMP, "%s: timer read at 0x%02x\n", TYPE_MSM8916_RPM,
                  (unsigned)addr);
    return 0;
}

static void timer_write(Msm8916RpmTimer *t, hwaddr addr, uint32_t value)
{
    switch (addr) {
    case TIMER_CVAL_LO:
        t->cval = deposit64(t->cval, 0, 32, value);
        break;
    case TIMER_CVAL_HI:
        t->cval = deposit64(t->cval, 32, 32, value);
        break;
    case TIMER_CTL:
        t->ctl = value & (TIMER_CTL_ENABLE | TIMER_CTL_MASK);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "%s: timer write at 0x%02x, value 0x%08x\n",
                      TYPE_MSM8916_RPM, (unsigned)addr, value);
        return;
    }
    timer_update(t);
}

static uint64_t rpm_read(void *opaque, hwaddr addr, unsigned size)
{
    Msm8916RpmState *s = opaque;

    if (addr >= RPM_TIMERS &&
        addr < RPM_TIMERS + MSM8916_RPM_NUM_TIMERS * RPM_TIMER_SIZE) {
        return timer_read(&s->timer[(addr - RPM_TIMERS) / RPM_TIMER_SIZE],
                          addr % RPM_TIMER_SIZE);
    }
    switch (addr) {
    case RPM_WDOG_PET:
        return s->regs[addr / 4] | WDOG_PET_SYNCED;
    case RPM_WDOG_BARK:
    case RPM_WDOG_BITE:
        return s->regs[addr / 4] | WDOG_SYNCED;
    }
    qemu_log_mask(LOG_UNIMP, "%s: read  0x%04x = 0x%08x\n", TYPE_MSM8916_RPM,
                  (unsigned)addr, s->regs[addr / 4]);
    return s->regs[addr / 4];
}

static void rpm_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    Msm8916RpmState *s = opaque;

    if (addr >= RPM_TIMERS &&
        addr < RPM_TIMERS + MSM8916_RPM_NUM_TIMERS * RPM_TIMER_SIZE) {
        timer_write(&s->timer[(addr - RPM_TIMERS) / RPM_TIMER_SIZE],
                    addr % RPM_TIMER_SIZE, value);
        return;
    }
    if (addr == RPM_IPC) {
        qemu_log_mask(LOG_UNIMP, "%s: signal 0x%08x\n", TYPE_MSM8916_RPM,
                      (uint32_t)value);
        for (int i = 0; i < MSM8916_RPM_NUM_IPCS; i++) {
            if (value & BIT(i)) {
                qemu_irq_pulse(s->ipc[i]);
            }
        }
        return;
    }
    qemu_log_mask(LOG_UNIMP, "%s: write 0x%04x = 0x%08x\n", TYPE_MSM8916_RPM,
                  (unsigned)addr, (uint32_t)value);
    s->regs[addr / 4] = value;
}

static const MemoryRegionOps rpm_ops = {
    .read = rpm_read,
    .write = rpm_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static hwaddr rpm_window_addr(Msm8916RpmState *s, hwaddr addr)
{
    return s->regs[RPM_WINDOW / 4] & WINDOW_DDR ? WINDOW_DDR_BASE + addr
                                                : addr;
}

static MemTxResult rpm_window_read(void *opaque, hwaddr addr, uint64_t *data,
                                   unsigned size, MemTxAttrs attrs)
{
    uint8_t buf[8];
    MemTxResult res;

    res = address_space_read(&address_space_memory,
                             rpm_window_addr(opaque, addr),
                             MEMTXATTRS_UNSPECIFIED, buf, size);
    *data = ldn_le_p(buf, size);
    return res;
}

static MemTxResult rpm_window_write(void *opaque, hwaddr addr, uint64_t data,
                                    unsigned size, MemTxAttrs attrs)
{
    uint8_t buf[8];

    stn_le_p(buf, size, data);
    return address_space_write(&address_space_memory,
                               rpm_window_addr(opaque, addr),
                               MEMTXATTRS_UNSPECIFIED, buf, size);
}

static const MemoryRegionOps rpm_window_ops = {
    .read_with_attrs = rpm_window_read,
    .write_with_attrs = rpm_window_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static void rpm_reset_hold(Object *obj, ResetType type)
{
    Msm8916RpmState *s = MSM8916_RPM(obj);

    memset(s->regs, 0, sizeof(s->regs));
    for (int i = 0; i < MSM8916_RPM_NUM_TIMERS; i++) {
        s->timer[i].cval = 0;
        s->timer[i].ctl = 0;
        timer_update(&s->timer[i]);
    }
}

static void rpm_init(Object *obj)
{
    Msm8916RpmState *s = MSM8916_RPM(obj);

    memory_region_init_io(&s->iomem, obj, &rpm_ops, s, TYPE_MSM8916_RPM,
                          MSM8916_RPM_MMIO_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    memory_region_init_io(&s->window, obj, &rpm_window_ops, s,
                          TYPE_MSM8916_RPM "-window", MSM8916_RPM_WINDOW_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->window);
    qdev_init_gpio_out_named(DEVICE(obj), s->ipc, MSM8916_RPM_IPC,
                             MSM8916_RPM_NUM_IPCS);
    for (int i = 0; i < MSM8916_RPM_NUM_TIMERS; i++) {
        sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->timer[i].irq);
        s->timer[i].timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, timer_update,
                                         &s->timer[i]);
    }
}

static void rpm_finalize(Object *obj)
{
    for (int i = 0; i < MSM8916_RPM_NUM_TIMERS; i++) {
        timer_free(MSM8916_RPM(obj)->timer[i].timer);
    }
}

static const VMStateDescription vmstate_rpm_timer = {
    .name = TYPE_MSM8916_RPM "-timer",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_TIMER_PTR(timer, Msm8916RpmTimer),
        VMSTATE_UINT64(cval, Msm8916RpmTimer),
        VMSTATE_UINT32(ctl, Msm8916RpmTimer),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_rpm = {
    .name = TYPE_MSM8916_RPM,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(timer, Msm8916RpmState, MSM8916_RPM_NUM_TIMERS, 1,
                             vmstate_rpm_timer, Msm8916RpmTimer),
        VMSTATE_UINT32_ARRAY(regs, Msm8916RpmState, MSM8916_RPM_MMIO_SIZE / 4),
        VMSTATE_END_OF_LIST()
    }
};

static void rpm_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->desc = "Qualcomm MSM8916 RPM control registers";
    dc->vmsd = &vmstate_rpm;
    rc->phases.hold = rpm_reset_hold;
}

static const TypeInfo rpm_types[] = {
    {
        .name = TYPE_MSM8916_RPM,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Msm8916RpmState),
        .instance_init = rpm_init,
        .instance_finalize = rpm_finalize,
        .class_init = rpm_class_init,
    },
};

DEFINE_TYPES(rpm_types)

/*
 * Always-on processor (AOP) of Qualcomm chips with RPMh
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A Cortex-M3 that runs the phone's own firmware. It sees the memory of the
 * chip at other addresses than the big processors do. Where was derived from
 * the firmware of the SM7225, which is linked for 0 but loaded to 0x0b000000,
 * and from the addresses of known registers in it.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/arm/qcom_aop.h"
#include "hw/core/qdev-clock.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "qemu/module.h"
#include "qemu/units.h"
#include "target/arm/cpu.h"

/* In its view, and in that of the chip */
#define AOP_OWN_AT          0x00000000
#define AOP_OWN_BASE        0x0b000000
#define AOP_OWN_SIZE        (512 * MiB)
#define AOP_CHIP_AT         0x60000000
#define AOP_CHIP_BASE       0x00000000
#define AOP_CHIP_SIZE       (512 * MiB)
#define AOP_RAM_AT          0x80000000
#define AOP_RAM_BASE        0x80000000
#define AOP_RAM_SIZE        (1 * GiB)

/* A guess; only the time of the processor's own timer depends on it */
#define AOP_CLOCK_HZ        100000000

static void aop_run(CPUState *cs, run_on_cpu_data data)
{
    /* The vectors are in memory by now */
    cpu_reset(cs);
    ARM_CPU(cs)->power_state = PSCI_ON;
    cs->halted = 0;
}

static void aop_start(void *opaque, int n, int level)
{
    QcomAopState *s = opaque;

    if (level && !s->started) {
        s->started = true;
        async_run_on_cpu(CPU(s->armv7m.cpu), aop_run, RUN_ON_CPU_NULL);
    }
}

static void aop_map(QcomAopState *s, MemoryRegion *mr, const char *name,
                    hwaddr at, hwaddr base, uint64_t size)
{
    memory_region_init_alias(mr, OBJECT(s), name, s->memory, base, size);
    memory_region_add_subregion(&s->view, at, mr);
}

static void aop_realize(DeviceState *dev, Error **errp)
{
    QcomAopState *s = QCOM_AOP(dev);
    DeviceState *armv7m = DEVICE(&s->armv7m);

    if (!s->memory) {
        error_setg(errp, "property 'memory' is missing");
        return;
    }
    memory_region_init(&s->view, OBJECT(s), "aop.view", 4 * GiB);
    aop_map(s, &s->own, "aop.own", AOP_OWN_AT, AOP_OWN_BASE, AOP_OWN_SIZE);
    aop_map(s, &s->chip, "aop.chip", AOP_CHIP_AT, AOP_CHIP_BASE,
            AOP_CHIP_SIZE);
    aop_map(s, &s->ram, "aop.ram", AOP_RAM_AT, AOP_RAM_BASE, AOP_RAM_SIZE);

    clock_set_hz(s->clock, AOP_CLOCK_HZ);
    qdev_prop_set_string(armv7m, "cpu-type", ARM_CPU_TYPE_NAME("cortex-m3"));
    qdev_prop_set_uint32(armv7m, "num-irq", QCOM_AOP_NUM_IRQS);
    qdev_prop_set_bit(armv7m, "start-powered-off", true);
    qdev_connect_clock_in(armv7m, "cpuclk", s->clock);
    object_property_set_link(OBJECT(armv7m), "memory", OBJECT(&s->view),
                             &error_abort);
    if (!sysbus_realize(SYS_BUS_DEVICE(armv7m), errp) ||
        !qdev_realize(DEVICE(&s->cluster), NULL, errp)) {
        return;
    }
    qdev_pass_gpios(armv7m, dev, NULL);
}

static void aop_reset_hold(Object *obj, ResetType type)
{
    QcomAopState *s = QCOM_AOP(obj);

    s->started = false;
    if (s->armv7m.cpu) {
        cpu_reset(CPU(s->armv7m.cpu));
    }
}

static void aop_init(Object *obj)
{
    QcomAopState *s = QCOM_AOP(obj);

    /* QEMU wants a cluster for each type of processor */
    object_initialize_child(obj, "cluster", &s->cluster, TYPE_CPU_CLUSTER);
    qdev_prop_set_uint32(DEVICE(&s->cluster), "cluster-id", 2);
    object_initialize_child(OBJECT(&s->cluster), "armv7m", &s->armv7m,
                            TYPE_ARMV7M);
    s->clock = clock_new(obj, "clock");
    qdev_init_gpio_in_named(DEVICE(obj), aop_start, "start", 1);
}

static const Property aop_properties[] = {
    DEFINE_PROP_LINK("memory", QcomAopState, memory, TYPE_MEMORY_REGION,
                     MemoryRegion *),
};

static const VMStateDescription aop_vmstate = {
    .name = TYPE_QCOM_AOP,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(started, QcomAopState),
        VMSTATE_END_OF_LIST()
    },
};

static void aop_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "Qualcomm always-on processor";
    dc->realize = aop_realize;
    dc->vmsd = &aop_vmstate;
    device_class_set_props(dc, aop_properties);
    RESETTABLE_CLASS(klass)->phases.hold = aop_reset_hold;
}

static const TypeInfo aop_types[] = {
    {
        .name = TYPE_QCOM_AOP,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(QcomAopState),
        .instance_init = aop_init,
        .class_init = aop_class_init,
    },
};

DEFINE_TYPES(aop_types)

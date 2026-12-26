/*
 * Fairphone 4 (Qualcomm Snapdragon 750G, SM7225): processors, interrupts,
 * timers, debug UART and UFS storage. The phone's own firmware does not run.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Addresses and interrupts come from Linux: sm6350.dtsi, sm7225.dtsi and
 * sm7225-fairphone-fp4.dts in arch/arm64/boot/dts/qcom.
 *
 * What is not known or differs:
 *  - The Kryo 570 cores are the closest ones that QEMU has, Cortex-A55 and
 *    Cortex-A76, and identify themselves as those.
 *  - RAM is one block from 2 GiB on. The bootloader of the phone finds out
 *    how it is really laid out, and Linux does not say.
 *  - The number of interrupt lines is a guess that covers all known ones.
 *  - The boot ROM's address is not known, so nothing starts from it.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/units.h"
#include "hw/arm/boot.h"
#include "hw/arm/bsa.h"
#include "hw/char/qcom_geni_uart.h"
#include "hw/core/boards.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/core/sysbus.h"
#include "hw/cpu/cluster.h"
#include "hw/intc/arm_gicv3.h"
#include "hw/misc/unimp.h"
#include "hw/timer/qct-qtimer.h"
#include "hw/ufs/ufs-sysbus.h"
#include "qobject/qlist.h"
#include "system/address-spaces.h"
#include "system/qtest.h"
#include "system/system.h"
#include "target/arm/cpu.h"
#include "target/arm/cpu-qom.h"
#include "target/arm/gtimer.h"

#define FP4_NUM_LITTLE      6
#define FP4_NUM_CPUS        8
#define FP4_COUNTER_HZ      19200000
#define FP4_NUM_SPIS        960

#define FP4_UFS_BASE        0x01d84000
#define FP4_UFS_SIZE        0x3000
#define FP4_UFS_SPI         265
#define FP4_UART9_BASE      0x0098c000
#define FP4_UART9_SPI       356
#define FP4_IMEM_BASE       0x14680000
#define FP4_IMEM_SIZE       0x2e000
#define FP4_GICD_BASE       0x17a00000
#define FP4_GICR_BASE       0x17a60000
#define FP4_QTIMER_BASE     0x17c20000
#define FP4_RAM_BASE        0x80000000ULL
#define FP4_RAM_MAX         (8 * GiB)

#define FP4_PPI_TIMER_HYP   0
#define FP4_PPI_TIMER_SEC   1
#define FP4_PPI_TIMER_PHYS  2
#define FP4_PPI_TIMER_VIRT  3
#define FP4_PPI_PMU         5
#define FP4_PPI_GIC_MAINT   8

static const struct {
    hwaddr addr;
    int spi;
} fp4_qtimer_frames[] = {
    { 0x17c21000, 8 },
    { 0x17c23000, 9 },
    { 0x17c25000, 10 },
    { 0x17c27000, 11 },
    { 0x17c29000, 12 },
    { 0x17c2b000, 13 },
    { 0x17c2d000, 14 },
};

/* Reads as zero, and -d unimp shows what software wants */
static const struct {
    const char *name;
    hwaddr addr;
    uint64_t size;
} fp4_unimplemented[] = {
    { "fp4.gcc", 0x00100000, 0x1f0000 },
    { "fp4.ipcc", 0x00408000, 0x1000 },
    { "fp4.qfprom", 0x00784000, 0x3000 },
    { "fp4.qup1", 0x009c0000, 0x2000 },
    { "fp4.ufs-phy", 0x01d87000, 0x1000 },
    { "fp4.ufs-ice", 0x01d90000, 0x8000 },
    { "fp4.tcsr-mutex", 0x01f40000, 0x40000 },
    { "fp4.gpu", 0x03d00000, 0x40000 },
    { "fp4.usb", 0x0a600000, 0x100000 },
    { "fp4.display", 0x0ae00000, 0x100000 },
    { "fp4.pdc", 0x0b220000, 0x30000 },
    { "fp4.spmi", 0x0c440000, 0x1100 },
    { "fp4.tlmm", 0x0f100000, 0x300000 },
    { "fp4.smmu", 0x15000000, 0x100000 },
    { "fp4.watchdog", 0x17c10000, 0x1000 },
    { "fp4.rsc", 0x18200000, 0x30000 },
};

static struct arm_boot_info fp4_binfo = {
    .loader_start = FP4_RAM_BASE,
    .psci_conduit = QEMU_PSCI_CONDUIT_SMC,
};

static void fp4_create_cpus(MachineState *machine, DeviceState **cpus)
{
    static const char *const types[] = {
        ARM_CPU_TYPE_NAME("cortex-a55"), ARM_CPU_TYPE_NAME("cortex-a76"),
    };
    DeviceState *clusters[2] = { };

    for (int i = 0; i < machine->smp.cpus; i++) {
        int big = i >= FP4_NUM_LITTLE;

        /*
         * For software all cores are in one cluster. QEMU wants one for each
         * type, as code that it translated for one may not fit the other.
         */
        if (!clusters[big]) {
            clusters[big] = qdev_new(TYPE_CPU_CLUSTER);
            object_property_add_child(OBJECT(machine),
                                      big ? "big" : "little",
                                      OBJECT(clusters[big]));
            qdev_prop_set_uint32(clusters[big], "cluster-id", big);
        }
        cpus[i] = DEVICE(object_new(types[big]));
        object_property_add_child(OBJECT(clusters[big]), "cpu[*]",
                                  OBJECT(cpus[i]));
        qdev_prop_set_uint64(cpus[i], "mp-affinity", i << ARM_AFF1_SHIFT);
        qdev_prop_set_uint64(cpus[i], "cntfrq", FP4_COUNTER_HZ);
        qdev_prop_set_bit(cpus[i], "has_el3", true);
        qdev_prop_set_bit(cpus[i], "has_el2", true);
        qdev_prop_set_bit(cpus[i], "start-powered-off", i > 0);
        qdev_realize_and_unref(cpus[i], NULL, &error_fatal);
    }
    for (int i = 0; i < ARRAY_SIZE(clusters); i++) {
        if (clusters[i]) {
            qdev_realize_and_unref(clusters[i], NULL, &error_fatal);
        }
    }
}

static DeviceState *fp4_create_gic(MachineState *machine, DeviceState **cpus)
{
    static const int timer_ppi[] = {
        [GTIMER_PHYS] = FP4_PPI_TIMER_PHYS,
        [GTIMER_VIRT] = FP4_PPI_TIMER_VIRT,
        [GTIMER_HYP]  = FP4_PPI_TIMER_HYP,
        [GTIMER_SEC]  = FP4_PPI_TIMER_SEC,
    };
    int num = machine->smp.cpus;
    DeviceState *gic = qdev_new(TYPE_ARM_GICV3);
    SysBusDevice *sbd = SYS_BUS_DEVICE(gic);
    QList *regions = qlist_new();

    object_property_add_child(OBJECT(machine), "gic", OBJECT(gic));
    qdev_prop_set_uint32(gic, "num-cpu", num);
    qdev_prop_set_uint32(gic, "num-irq", FP4_NUM_SPIS + GIC_INTERNAL);
    qdev_prop_set_bit(gic, "has-security-extensions", true);
    qlist_append_int(regions, num);
    qdev_prop_set_array(gic, "redist-region-count", regions);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, FP4_GICD_BASE);
    sysbus_mmio_map(sbd, 1, FP4_GICR_BASE);

    for (int i = 0; i < num; i++) {
        int ppi_base = FP4_NUM_SPIS + i * GIC_INTERNAL + GIC_NR_SGIS;

        for (int t = 0; t < ARRAY_SIZE(timer_ppi); t++) {
            qdev_connect_gpio_out(cpus[i], t,
                                  qdev_get_gpio_in(gic,
                                                   ppi_base + timer_ppi[t]));
        }
        qdev_connect_gpio_out_named(cpus[i], "gicv3-maintenance-interrupt", 0,
                                    qdev_get_gpio_in(gic, ppi_base +
                                                     FP4_PPI_GIC_MAINT));
        qdev_connect_gpio_out_named(cpus[i], "pmu-interrupt", 0,
                                    qdev_get_gpio_in(gic, ppi_base +
                                                     FP4_PPI_PMU));
        sysbus_connect_irq(sbd, i, qdev_get_gpio_in(cpus[i], ARM_CPU_IRQ));
        sysbus_connect_irq(sbd, i + num,
                           qdev_get_gpio_in(cpus[i], ARM_CPU_FIQ));
        sysbus_connect_irq(sbd, i + 2 * num,
                           qdev_get_gpio_in(cpus[i], ARM_CPU_VIRQ));
        sysbus_connect_irq(sbd, i + 3 * num,
                           qdev_get_gpio_in(cpus[i], ARM_CPU_VFIQ));
    }
    return gic;
}

static void fp4_create_qtimer(MachineState *machine, DeviceState *gic)
{
    DeviceState *dev = qdev_new(TYPE_QCT_QTIMER);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    object_property_add_child(OBJECT(machine), "qtimer", OBJECT(dev));
    qdev_prop_set_uint32(dev, "freq-hz", FP4_COUNTER_HZ);
    qdev_prop_set_uint32(dev, "nr_frames", ARRAY_SIZE(fp4_qtimer_frames));
    qdev_prop_set_uint32(dev, "nr_views", 1);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, FP4_QTIMER_BASE);

    /* The model has its frames back to back. Frame 0's EL0 view is missing */
    for (int i = 0; i < ARRAY_SIZE(fp4_qtimer_frames); i++) {
        g_autofree char *name = g_strdup_printf("fp4.qtimer-frame%d", i);
        MemoryRegion *frame = g_new(MemoryRegion, 1);

        memory_region_init_alias(frame, OBJECT(machine), name,
                                 sysbus_mmio_get_region(sbd, 1), i * 0x1000,
                                 0x1000);
        memory_region_add_subregion(get_system_memory(),
                                    fp4_qtimer_frames[i].addr, frame);
        sysbus_connect_irq(sbd, i,
                           qdev_get_gpio_in(gic, fp4_qtimer_frames[i].spi));
    }
}

/* Logical units: -device ufs-lu,drive=<id>,lun=<number> */
static void fp4_create_ufs(MachineState *machine, DeviceState *gic)
{
    DeviceState *dev = qdev_new(TYPE_SYSBUS_UFS);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    MemoryRegion *regs = g_new(MemoryRegion, 1);

    object_property_add_child(OBJECT(machine), "ufs", OBJECT(dev));
    qdev_prop_set_uint8(dev, "num-lanes", 2);
    sysbus_realize_and_unref(sbd, &error_fatal);
    /* QEMU's controller has queue registers after those of the phone's */
    memory_region_init_alias(regs, OBJECT(machine), "fp4.ufs",
                             sysbus_mmio_get_region(sbd, 0), 0, FP4_UFS_SIZE);
    memory_region_add_subregion(get_system_memory(), FP4_UFS_BASE, regs);
    sysbus_connect_irq(sbd, 0, qdev_get_gpio_in(gic, FP4_UFS_SPI));
}

static void fp4_init(MachineState *machine)
{
    DeviceState *cpus[FP4_NUM_CPUS], *gic, *uart;
    MemoryRegion *imem = g_new(MemoryRegion, 1);

    if (machine->ram_size > FP4_RAM_MAX) {
        error_report("RAM size above the maximum of 8 GiB");
        exit(1);
    }
    fp4_create_cpus(machine, cpus);
    gic = fp4_create_gic(machine, cpus);
    fp4_create_qtimer(machine, gic);
    fp4_create_ufs(machine, gic);

    uart = qdev_new(TYPE_QCOM_GENI_UART);
    object_property_add_child(OBJECT(machine), "uart9", OBJECT(uart));
    qdev_prop_set_chr(uart, "chardev", serial_hd(0));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(uart), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(uart), 0, FP4_UART9_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(uart), 0,
                       qdev_get_gpio_in(gic, FP4_UART9_SPI));

    for (int i = 0; i < ARRAY_SIZE(fp4_unimplemented); i++) {
        create_unimplemented_device(fp4_unimplemented[i].name,
                                    fp4_unimplemented[i].addr,
                                    fp4_unimplemented[i].size);
    }
    memory_region_init_ram(imem, NULL, "fp4.imem", FP4_IMEM_SIZE,
                           &error_fatal);
    memory_region_add_subregion(get_system_memory(), FP4_IMEM_BASE, imem);
    memory_region_add_subregion(get_system_memory(), FP4_RAM_BASE,
                                machine->ram);

    fp4_binfo.ram_size = machine->ram_size;
    if (!qtest_enabled()) {
        arm_load_kernel(ARM_CPU(cpus[0]), machine, &fp4_binfo);
    }
}

static void fp4_machine_init(MachineClass *mc)
{
    mc->desc = "Fairphone 4 (Snapdragon 750G, first parts only)";
    mc->init = fp4_init;
    mc->min_cpus = 1;
    mc->max_cpus = FP4_NUM_CPUS;
    mc->default_cpus = FP4_NUM_CPUS;
    mc->default_ram_size = 6 * GiB;
    mc->default_ram_id = "fp4.ram";
    mc->no_floppy = 1;
    mc->no_cdrom = 1;
    mc->no_parallel = 1;
}

DEFINE_MACHINE_EXTENDED("fairphone4", MACHINE, MachineState,
                        fp4_machine_init, false, false, NULL)

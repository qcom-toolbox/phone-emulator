/*
 * Fairphone 4 (Qualcomm Snapdragon 750G, SM7225): what mainline Linux needs to
 * start and to find the storage. The phone's own firmware does not run.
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
 *  - The machine leaves the always-on processor's command database in memory,
 *    as that processor does not run. See qcom_rpmh.c.
 *  - Interrupts of the SMMU are not connected.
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
#include "hw/core/loader.h"
#include "hw/core/sysbus.h"
#include "hw/cpu/cluster.h"
#include "hw/gpio/sm6350_tlmm.h"
#include "hw/intc/arm_gicv3.h"
#include "hw/misc/msm_smmu.h"
#include "hw/misc/qcom_pmic_arb.h"
#include "hw/misc/qcom_rpmh.h"
#include "hw/misc/sm6350_gcc.h"
#include "hw/misc/unimp.h"
#include "hw/timer/qct-qtimer.h"
#include "hw/ufs/qcom_ufs.h"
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
#define FP4_UFS_PHY_BASE    0x01d87000
#define FP4_UFS_STREAM      0x80
#define FP4_UFS_SPI         265
#define FP4_UART9_BASE      0x0098c000
#define FP4_UART9_SPI       356
#define FP4_GCC_BASE        0x00100000
#define FP4_PMIC_CORE_BASE  0x0c440000
#define FP4_PMIC_WRITE_BASE 0x0c600000
#define FP4_PMIC_READ_BASE  0x0e600000
#define FP4_TLMM_BASE       0x0f100000
#define FP4_SMMU_BASE       0x15000000
#define FP4_SMMU_BANKS_AT   0x80000
#define FP4_RPMH_BASE       0x18200000
#define FP4_RPMH_SPI        3
#define FP4_COMMAND_DB_BASE 0x80860000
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
    { "fp4.ipcc", 0x00408000, 0x1000 },
    { "fp4.qfprom", 0x00784000, 0x3000 },
    { "fp4.rng", 0x00793000, 0x1000 },
    { "fp4.gpi-dma0", 0x00800000, 0x60000 },
    { "fp4.qup0-engines", 0x00880000, 0x18000 },
    { "fp4.qup0", 0x008c0000, 0x2000 },
    { "fp4.gpi-dma1", 0x00900000, 0x60000 },
    { "fp4.qup1-engines", 0x00980000, 0x18000 },
    { "fp4.qup1", 0x009c0000, 0x2000 },
    { "fp4.config-noc", 0x01500000, 0x28000 },
    { "fp4.system-noc", 0x01620000, 0x17080 },
    { "fp4.aggre1-noc", 0x016e0000, 0x15080 },
    { "fp4.aggre2-noc", 0x01700000, 0x1f880 },
    { "fp4.mmss-noc", 0x01740000, 0x1c100 },
    { "fp4.ufs-ice", 0x01d90000, 0x8000 },
    { "fp4.crypto", 0x01dc4000, 0x3c000 },
    { "fp4.ipa", 0x01e04000, 0x4f000 },
    { "fp4.tcsr-mutex", 0x01f40000, 0x40000 },
    { "fp4.adsp", 0x03000000, 0x10000 },
    { "fp4.gpu", 0x03d00000, 0xa1000 },
    { "fp4.modem", 0x04080000, 0x10000 },
    { "fp4.cdsp", 0x08300000, 0x10000 },
    { "fp4.sd-card", 0x08804000, 0x1000 },
    { "fp4.usb-phy", 0x088e3000, 0x8000 },
    { "fp4.dc-noc", 0x09160000, 0x3200 },
    { "fp4.cache", 0x09200000, 0x50000 },
    { "fp4.cache-broadcast", 0x09600000, 0x50000 },
    { "fp4.gem-noc", 0x09680000, 0x3e200 },
    { "fp4.npu-noc", 0x09990000, 0x1600 },
    { "fp4.bandwidth", 0x090b6000, 0x18000 },
    { "fp4.usb", 0x0a600000, 0x100000 },
    { "fp4.videocc", 0x0aaf0000, 0x10000 },
    { "fp4.camera", 0x0ac4a000, 0xcc000 },
    { "fp4.display", 0x0ae00000, 0x120000 },
    { "fp4.pdc", 0x0b220000, 0x30000 },
    { "fp4.gmu-pdc", 0x0b290000, 0x10000 },
    { "fp4.gmu-seq", 0x0b490000, 0x10000 },
    { "fp4.thermal", 0x0c222000, 0x44000 },
    { "fp4.aoss-qmp", 0x0c300000, 0x1000 },
    { "fp4.rpmh-stats", 0x0c3f0000, 0x1000 },
    { "fp4.watchdog", 0x17c10000, 0x1000 },
    { "fp4.osm-l3", 0x18321000, 0x1000 },
    { "fp4.cpufreq", 0x18323000, 0x4000 },
    { "fp4.wifi", 0x18800000, 0x800000 },
    { "fp4.spmi-config", 0x0c40a000, 0x26000 },
    { "fp4.spmi-irq", 0x0e700000, 0xa0000 },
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
        /* The phone's device tree has its idle states in this format */
        ARM_CPU(cpus[i])->psci_extended_state = true;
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
    DeviceState *smmu = qdev_new(TYPE_MSM_SMMU);
    DeviceState *dev = qdev_new(TYPE_QCOM_UFS);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    MemoryRegion *stream;

    object_property_add_child(OBJECT(machine), "smmu", OBJECT(smmu));
    qdev_prop_set_bit(smmu, "aarch64", true);
    qdev_prop_set_uint32(smmu, "bank-offset", FP4_SMMU_BANKS_AT);
    stream = msm_smmu_add_stream(MSM_SMMU(smmu), "fp4.ufs-dma",
                                 FP4_UFS_STREAM);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(smmu), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(smmu), 0, FP4_SMMU_BASE);

    object_property_add_child(OBJECT(machine), "ufs", OBJECT(dev));
    object_property_set_link(OBJECT(dev), "dma", OBJECT(stream),
                             &error_abort);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, FP4_UFS_BASE);
    sysbus_mmio_map(sbd, 1, FP4_UFS_PHY_BASE);
    sysbus_connect_irq(sbd, 0, qdev_get_gpio_in(gic, FP4_UFS_SPI));
}

static void fp4_create_power(MachineState *machine, DeviceState *gic)
{
    DeviceState *dev = qdev_new(TYPE_QCOM_RPMH);
    g_autofree void *db = NULL;
    size_t size;

    object_property_add_child(OBJECT(machine), "rpmh", OBJECT(dev));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, FP4_RPMH_BASE);
    for (int i = 0; i < QCOM_RPMH_NUM_DRVS; i++) {
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), i,
                           qdev_get_gpio_in(gic, FP4_RPMH_SPI + i));
    }

    dev = qdev_new(TYPE_QCOM_PMIC_ARB);
    object_property_add_child(OBJECT(machine), "pmic-arb", OBJECT(dev));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, FP4_PMIC_CORE_BASE);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 1, FP4_PMIC_WRITE_BASE);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 2, FP4_PMIC_READ_BASE);

    db = qcom_rpmh_command_db(&size);
    rom_add_blob_fixed("fp4.command-db", db, size, FP4_COMMAND_DB_BASE);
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
    fp4_create_power(machine, gic);
    sysbus_create_simple(TYPE_SM6350_GCC, FP4_GCC_BASE, NULL);
    sysbus_create_simple(TYPE_SM6350_TLMM, FP4_TLMM_BASE, NULL);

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
    mc->desc = "Fairphone 4 (Snapdragon 750G, incomplete)";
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

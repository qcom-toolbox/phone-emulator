/*
 * Fairphone 4 (Qualcomm Snapdragon 750G, SM7225): what the phone's own firmware
 * needs up to the Fastboot of its bootloader ABL, and what mainline Linux needs
 * to start and to find the storage.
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
 *  - The boot ROM is a substitute that is loaded with "-bios".
 *  - Without it, the always-on processor does not run, and the machine leaves
 *    a made-up command database in memory for Linux. See qcom_rpmh.c.
 *  - Interrupts of the SMMU are not connected.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/units.h"
#include "hw/arm/boot.h"
#include "hw/arm/bsa.h"
#include "hw/arm/qcom_aop.h"
#include "hw/char/qcom_geni_uart.h"
#include "hw/core/boards.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/core/irq.h"
#include "hw/core/loader.h"
#include "hw/core/sysbus.h"
#include "hw/cpu/cluster.h"
#include "hw/gpio/sm6350_tlmm.h"
#include "hw/intc/arm_gicv3.h"
#include "hw/misc/msm_ce.h"
#include "hw/misc/msm_smmu.h"
#include "hw/misc/qcom_pka.h"
#include "hw/misc/qcom_pmic_arb.h"
#include "hw/misc/qcom_rpmh.h"
#include "hw/misc/sm6350_gcc.h"
#include "hw/misc/sm7225_other.h"
#include "hw/timer/qct-qtimer.h"
#include "hw/ufs/qcom_ufs.h"
#include "hw/usb/qcom_dwc3_udc.h"
#include "elf.h"
#include "qobject/qlist.h"
#include "system/address-spaces.h"
#include "system/qtest.h"
#include "system/system.h"
#include "target/arm/cpu.h"
#include "target/arm/cpu-qom.h"
#include "target/arm/gtimer.h"

#define FP4_NUM_LITTLE      6
#define FP4_NUM_CPUS        8
/* QEMU counts the always-on processor too */
#define FP4_NUM_ALL_CPUS    (FP4_NUM_CPUS + 1)
#define FP4_COUNTER_HZ      19200000
#define FP4_NUM_SPIS        960

#define FP4_UFS_BASE        0x01d84000
#define FP4_UFS_PHY_BASE    0x01d87000
#define FP4_UFS_STREAM      0x80
#define FP4_UFS_SPI         265
/* The bootloader makes the serial number of the phone from that of the UFS */
#define FP4_UFS_SERIAL      "QEMU-FP4"
#define FP4_USB_BASE        0x0a600000
#define FP4_USB_STREAM      0x540
#define FP4_USB_SPI         133
#define FP4_UART9_BASE      0x0098c000
#define FP4_UART9_SPI       356
#define FP4_GCC_BASE        0x00100000
#define FP4_PMIC_CORE_BASE  0x0c440000
#define FP4_PMIC_WRITE_BASE 0x0c600000
#define FP4_PMIC_READ_BASE  0x0e600000
#define FP4_TLMM_BASE       0x0f100000
/* A special cable pulls it low, for XBL to enter the emergency mode (EDL) */
#define FP4_NO_EDL_CABLE_GPIO 87
#define FP4_CE_BAM_BASE     0x01dc4000
#define FP4_CE_BAM_PIPES    16
#define FP4_CE_BAM_SPI      272
#define FP4_PKA_BASE        0x00080000
#define FP4_CE_BASE         0x01dfa000
#define FP4_SMMU_BASE       0x15000000
#define FP4_SMMU_BANKS_AT   0x80000
#define FP4_SMMU_BANKS      80
#define FP4_GPU_SMMU_BASE   0x03d40000
#define FP4_GPU_SMMU_BANKS_AT 0x8000
#define FP4_GPU_SMMU_BANKS  8
#define FP4_RPMH_BASE       0x18200000
#define FP4_RPMH_SPI        3
#define FP4_COMMAND_DB_BASE 0x80860000
#define FP4_IMEM_BASE       0x14680000
#define FP4_IMEM_SIZE       0x2e000
#define FP4_ROM_BASE        0x00300000
#define FP4_ROM_SIZE        0x3c000
#define FP4_BOOT_IMEM_BASE  0x14800000
#define FP4_BOOT_IMEM_SIZE  0x200000
#define FP4_TZ_RAM_BASE     0x1c000000
#define FP4_TZ_RAM_SIZE     0x1000000 /* Room for all parts; a guess */
/* Where the segments of the always-on processor's program go */
#define FP4_AOP_CODE_BASE   0x0b000000
#define FP4_AOP_CODE_SIZE   0x80000
#define FP4_AOP_DATA_BASE   0x0b0e0000
#define FP4_AOP_DATA_SIZE   0x20000
#define FP4_AOP_RPMH_BASE   0x0b0d0000
/* Interrupts of the always-on processor, by what its firmware does on them */
#define FP4_AOP_QTIMER_IRQ  108     /* And one more for each frame */
#define FP4_AOP_MEMORY_IRQ  96
#define FP4_AOP_QTIMER_BASE 0x0b090000
#define FP4_AOP_FRAME(n)    (0x0b0a0000 + (n) * 0x10000)
#define FP4_AOP_NUM_FRAMES  2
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

/* Where the images of the bootloader and of TrustZone are loaded */
static const struct {
    const char *name;
    hwaddr addr;
    uint64_t size;
} fp4_internal_ram[] = {
    { "fp4.rom", FP4_ROM_BASE, FP4_ROM_SIZE },
    { "fp4.imem", FP4_IMEM_BASE, FP4_IMEM_SIZE },
    { "fp4.boot-imem", FP4_BOOT_IMEM_BASE, FP4_BOOT_IMEM_SIZE },
    { "fp4.tz-ram", FP4_TZ_RAM_BASE, FP4_TZ_RAM_SIZE },
    { "fp4.aop-code", FP4_AOP_CODE_BASE, FP4_AOP_CODE_SIZE },
    { "fp4.aop-data", FP4_AOP_DATA_BASE, FP4_AOP_DATA_SIZE },
};

static struct arm_boot_info fp4_binfo = {
    .loader_start = FP4_RAM_BASE,
    .psci_conduit = QEMU_PSCI_CONDUIT_SMC,
};

static int fp4_num_cpus(MachineState *machine)
{
    return MIN(machine->smp.cpus, FP4_NUM_CPUS);
}

static void fp4_create_cpus(MachineState *machine, DeviceState **cpus)
{
    static const char *const types[] = {
        ARM_CPU_TYPE_NAME("cortex-a55"), ARM_CPU_TYPE_NAME("cortex-a76"),
    };
    DeviceState *clusters[2] = { };

    for (int i = 0; i < fp4_num_cpus(machine); i++) {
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
        /* The phone's UEFI fills the table that it runs on */
        qdev_prop_set_bit(cpus[i], "keeps-translations", true);
        qdev_prop_set_bit(cpus[i], "start-powered-off", i > 0);
        if (machine->firmware) {
            qdev_prop_set_uint64(cpus[i], "rvbar", FP4_ROM_BASE);
        }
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
    int num = fp4_num_cpus(machine);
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

/* The always-on processor, which only the phone's own firmware needs */
static DeviceState *fp4_create_aop(MachineState *machine)
{
    DeviceState *dev = qdev_new(TYPE_QCOM_AOP);
    DeviceState *timer = qdev_new(TYPE_QCT_QTIMER);
    DeviceState *rpmh;
    SysBusDevice *sbd = SYS_BUS_DEVICE(timer);

    object_property_add_child(OBJECT(machine), "aop", OBJECT(dev));
    object_property_set_link(OBJECT(dev), "memory",
                             OBJECT(get_system_memory()), &error_abort);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);

    object_property_add_child(OBJECT(machine), "aop-qtimer", OBJECT(timer));
    qdev_prop_set_uint32(timer, "freq-hz", FP4_COUNTER_HZ);
    qdev_prop_set_uint32(timer, "nr_frames", FP4_AOP_NUM_FRAMES);
    qdev_prop_set_uint32(timer, "nr_views", 1);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, FP4_AOP_QTIMER_BASE);
    for (int i = 0; i < FP4_AOP_NUM_FRAMES; i++) {
        g_autofree char *name = g_strdup_printf("fp4.aop-frame%d", i);
        MemoryRegion *frame = g_new(MemoryRegion, 1);

        memory_region_init_alias(frame, OBJECT(machine), name,
                                 sysbus_mmio_get_region(sbd, 1), i * 0x1000,
                                 0x1000);
        memory_region_add_subregion(get_system_memory(), FP4_AOP_FRAME(i),
                                    frame);
        sysbus_connect_irq(sbd, i,
                           qdev_get_gpio_in(dev, FP4_AOP_QTIMER_IRQ + i));
    }

    rpmh = qdev_new(TYPE_QCOM_RPMH);
    object_property_add_child(OBJECT(machine), "aop-rpmh", OBJECT(rpmh));
    qdev_prop_set_uint32(rpmh, "num-drvs", 1);
    qdev_prop_set_uint32(rpmh, "num-tcs", 10);
    qdev_prop_set_uint32(rpmh, "num-commands", 4);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(rpmh), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(rpmh), 0, FP4_AOP_RPMH_BASE);
    return dev;
}

/*
 * Storage and USB, which are behind the SMMU. Returns the storage.
 * Logical units: -device ufs-lu,drive=<id>,lun=<number>
 * Protected memory (RPMB): -global qcom-ufs.rpmb=<id>, or it is new each time
 */
static DeviceState *fp4_create_ufs_usb(MachineState *machine, DeviceState *gic,
                                       DeviceState *pmic)
{
    DeviceState *smmu = qdev_new(TYPE_MSM_SMMU);
    DeviceState *ufs = qdev_new(TYPE_QCOM_UFS), *dev = ufs;
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    MemoryRegion *stream, *usb_stream;
    g_autofree char *serial = NULL;

    object_property_add_child(OBJECT(machine), "smmu", OBJECT(smmu));
    qdev_prop_set_bit(smmu, "aarch64", true);
    qdev_prop_set_uint32(smmu, "bank-offset", FP4_SMMU_BANKS_AT);
    qdev_prop_set_uint32(smmu, "num-banks", FP4_SMMU_BANKS);
    stream = msm_smmu_add_stream(MSM_SMMU(smmu), "fp4.ufs-dma",
                                 FP4_UFS_STREAM);
    usb_stream = msm_smmu_add_stream(MSM_SMMU(smmu), "fp4.usb-dma",
                                     FP4_USB_STREAM);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(smmu), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(smmu), 0, FP4_SMMU_BASE);

    /* Nothing is behind that of the graphics processor yet */
    smmu = qdev_new(TYPE_MSM_SMMU);
    object_property_add_child(OBJECT(machine), "gpu-smmu", OBJECT(smmu));
    qdev_prop_set_bit(smmu, "aarch64", true);
    qdev_prop_set_uint32(smmu, "bank-offset", FP4_GPU_SMMU_BANKS_AT);
    qdev_prop_set_uint32(smmu, "num-banks", FP4_GPU_SMMU_BANKS);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(smmu), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(smmu), 0, FP4_GPU_SMMU_BASE);

    object_property_add_child(OBJECT(machine), "ufs", OBJECT(dev));
    object_property_set_link(OBJECT(dev), "dma", OBJECT(stream),
                             &error_abort);
    serial = object_property_get_str(OBJECT(dev), "serial", &error_abort);
    if (!serial || !*serial) {
        qdev_prop_set_string(dev, "serial", FP4_UFS_SERIAL);
    }
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, FP4_UFS_BASE);
    sysbus_mmio_map(sbd, 1, FP4_UFS_PHY_BASE);
    sysbus_connect_irq(sbd, 0, qdev_get_gpio_in(gic, FP4_UFS_SPI));

    dev = qdev_new(TYPE_QCOM_DWC3_UDC);
    sbd = SYS_BUS_DEVICE(dev);
    object_property_add_child(OBJECT(machine), "usb-device", OBJECT(dev));
    object_property_set_link(OBJECT(dev), "dma", OBJECT(usb_stream),
                             &error_abort);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, FP4_USB_BASE);
    sysbus_connect_irq(sbd, 0, qdev_get_gpio_in(gic, FP4_USB_SPI));
    qdev_connect_gpio_out_named(dev, "cable", 0,
                                qdev_get_gpio_in_named(pmic, "usb-cable", 0));
    return ufs;
}

/* What it reads and writes is not translated by the SMMU */
static void fp4_create_crypto(MachineState *machine, DeviceState *gic)
{
    DeviceState *bam = qdev_new(TYPE_QCOM_BAM);
    DeviceState *dev = qdev_new(TYPE_MSM_CE);

    object_property_add_child(OBJECT(machine), "ce-bam", OBJECT(bam));
    qdev_prop_set_uint32(bam, "num-pipes", FP4_CE_BAM_PIPES);
    qdev_prop_set_uint32(bam, "command-base", FP4_CE_BASE & 0xff000000);
    qdev_prop_set_bit(bam, "wide-addresses", true);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(bam), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(bam), 0, FP4_CE_BAM_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(bam), 0,
                       qdev_get_gpio_in(gic, FP4_CE_BAM_SPI));

    object_property_add_child(OBJECT(machine), "ce", OBJECT(dev));
    object_property_set_link(OBJECT(dev), "bam", OBJECT(bam), &error_abort);
    /* At least 5.4.1, or TrustZone sets half of the state of SHA-384 */
    qdev_prop_set_uint32(dev, "version", 0x05050000);
    qdev_prop_set_bit(dev, "sha512", true);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, FP4_CE_BASE);

    sysbus_create_simple(TYPE_QCOM_PKA, FP4_PKA_BASE, NULL);
}

/* Returns the bus to the power chips */
static DeviceState *fp4_create_power(MachineState *machine, DeviceState *gic)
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

    if (!machine->firmware) {
        db = qcom_rpmh_command_db(&size);
        rom_add_blob_fixed("fp4.command-db", db, size, FP4_COMMAND_DB_BASE);
    }
    return dev;
}

static void fp4_init(MachineState *machine)
{
    DeviceState *cpus[FP4_NUM_CPUS], *gic, *pmic, *ufs, *uart, *tlmm, *other;

    if (machine->ram_size > FP4_RAM_MAX) {
        error_report("RAM size above the maximum of 8 GiB");
        exit(1);
    }
    fp4_create_cpus(machine, cpus);
    gic = fp4_create_gic(machine, cpus);
    fp4_create_qtimer(machine, gic);
    pmic = fp4_create_power(machine, gic);
    ufs = fp4_create_ufs_usb(machine, gic, pmic);
    fp4_create_crypto(machine, gic);
    sysbus_create_simple(TYPE_SM6350_GCC, FP4_GCC_BASE, NULL);
    tlmm = sysbus_create_simple(TYPE_SM6350_TLMM, FP4_TLMM_BASE, NULL);
    qemu_irq_raise(qdev_get_gpio_in(tlmm, FP4_NO_EDL_CABLE_GPIO));

    uart = qdev_new(TYPE_QCOM_GENI_UART);
    object_property_add_child(OBJECT(machine), "uart9", OBJECT(uart));
    qdev_prop_set_chr(uart, "chardev", serial_hd(0));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(uart), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(uart), 0, FP4_UART9_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(uart), 0,
                       qdev_get_gpio_in(gic, FP4_UART9_SPI));

    other = qdev_new(TYPE_SM7225_OTHER);
    object_property_add_child(OBJECT(machine), "other", OBJECT(other));
    qdev_prop_set_uint64(other, "ram-size", machine->ram_size);
    qdev_prop_set_bit(other, "rpmb-has-key", QCOM_UFS(ufs)->ufs.rpmb.key_set);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(other), &error_fatal);
    sysbus_mmio_map_overlap(SYS_BUS_DEVICE(other), 0, 0, -1000);
    if (machine->firmware && machine->smp.cpus == FP4_NUM_ALL_CPUS) {
        DeviceState *aop = fp4_create_aop(machine);

        qdev_connect_gpio_out_named(other, "aop-start", 0,
                                    qdev_get_gpio_in_named(aop, "start", 0));
        qdev_connect_gpio_out_named(other, "memory-done", 0,
                                    qdev_get_gpio_in(aop, FP4_AOP_MEMORY_IRQ));
    }

    for (int i = 0; i < ARRAY_SIZE(fp4_internal_ram); i++) {
        MemoryRegion *mr = g_new(MemoryRegion, 1);

        memory_region_init_ram(mr, NULL, fp4_internal_ram[i].name,
                               fp4_internal_ram[i].size, &error_fatal);
        memory_region_add_subregion(get_system_memory(),
                                    fp4_internal_ram[i].addr, mr);
    }
    memory_region_add_subregion(get_system_memory(), FP4_RAM_BASE,
                                machine->ram);

    if (machine->firmware && !qtest_enabled() &&
        load_elf(machine->firmware, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
                 ELFDATA2LSB, EM_AARCH64, 0, 0) < 0) {
        error_report("could not load the boot ROM '%s'", machine->firmware);
        exit(1);
    }
    fp4_binfo.firmware_loaded = machine->firmware;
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
    mc->max_cpus = FP4_NUM_ALL_CPUS;
    mc->default_cpus = FP4_NUM_ALL_CPUS;
    mc->default_ram_size = 6 * GiB;
    mc->default_ram_id = "fp4.ram";
    mc->no_floppy = 1;
    mc->no_cdrom = 1;
    mc->no_parallel = 1;
}

DEFINE_MACHINE_EXTENDED("fairphone4", MACHINE, MachineState,
                        fp4_machine_init, false, false, NULL)

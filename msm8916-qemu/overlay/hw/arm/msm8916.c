/*
 * Qualcomm MSM8916 / APQ8016 (Snapdragon 410) SoC
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Addresses and interrupt numbers come from the mainline Linux device tree
 * (arch/arm64/boot/dts/qcom/msm8916.dtsi) and from Little Kernel
 * (platform/msm8916/include/platform/iomap.h).
 */

#include "qemu/osdep.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "qemu/units.h"
#include "hw/arm/msm8916.h"
#include "hw/core/boards.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-clock.h"
#include "hw/misc/unimp.h"
#include "hw/timer/qct-qtimer.h"
#include "system/address-spaces.h"
#include "system/system.h"
#include "target/arm/arm-powerctl.h"
#include "target/arm/multiprocessing.h"

#define MSM8916_XO_SYSTEM_COUNTER_HZ    19200000

#define MSM8916_RPM_MSG_RAM_BASE        0x00060000
#define MSM8916_RPM_MSG_RAM_SIZE        (32 * KiB)
/*
 * Sizes as far as the Redmi 2's SBL1 uses them; the real ones are not
 * confirmed. The TCM is the L2 cache, usable as memory early in boot.
 */
#define MSM8916_BOOT_ROM_SIZE           (128 * KiB)
#define MSM8916_RPM_CODE_RAM_BASE       0x00200000
#define MSM8916_RPM_CODE_RAM_SIZE       (144 * KiB)
#define MSM8916_RPM_DATA_RAM_BASE       0x00290000
#define MSM8916_RPM_DATA_RAM_SIZE       (64 * KiB)
/* Addresses the RPM uses for its data RAM and for the rest of the SoC */
#define MSM8916_RPM_VIEW_DATA           0x00090000
#define MSM8916_RPM_VIEW_SOC            0x60000000
#define MSM8916_RPM_NUM_IRQS            64
#define MSM8916_RPM_IRQ_TIMER           50
#define MSM8916_RPM_CSR_BASE            0x00280000
#define MSM8916_RPM_VIEW_CSR            0x00080000

/* Signals from the application cores to the RPM: APCS IPC bit, RPM interrupt */
static const uint8_t msm8916_rpm_ipc_in[][2] = {
    { 0, 8 },           /* Shared memory driver */
    { 1, 9 },           /* Message RAM */
};

/* And back: RPM signal bit, GIC SPI */
static const uint8_t msm8916_rpm_ipc_out[][2] = {
    { 4, 168 },         /* Shared memory driver */
    { 5, 171 },         /* Wake-up interrupts (MPM) */
};
#define MSM8916_TCM_BASE                0x08000000
#define MSM8916_TCM_SIZE                (512 * KiB)
#define MSM8916_IMEM_BASE               0x08600000
#define MSM8916_IMEM_SIZE               (16 * KiB)

#define MSM8916_MPM_BASE                0x004a0000
#define MSM8916_TLMM_BASE               0x01000000
#define MSM8916_TLMM_SPI                208
#define MSM8916_GCC_BASE                0x01800000
#define MSM8916_SPMI_CORE_BASE          0x0200f000
#define MSM8916_SPMI_CHNLS_BASE         0x02400000
#define MSM8916_SPMI_INTR_BASE          0x03800000
#define MSM8916_SPMI_CNFG_BASE          0x0200a000
#define MSM8916_SPMI_SPI                190
#define MSM8916_TSENS_SPI               184
#define MSM8916_SPMI_OBSRVR_BASE        0x02c00000

#define MSM8916_USB_BASE                0x078d9000
#define MSM8916_USB_SPI                 134
#define MSM8916_MDSS_BASE               0x01a00000
#define MSM8916_MDSS_SPI                72
/* Stream and layout from the device tree of the phone's kernel */
#define MSM8916_SMMU_BASE               0x01e00000
#define MSM8916_SMMU_SPI                70
#define MSM8916_SMMU_MDSS_STREAM        0xc00
#define MSM8916_GPU_SMMU_BASE           0x01f00000
#define MSM8916_GPU_SMMU_STREAM         0
#define MSM8916_GPU_BASE                0x01c00000
#define MSM8916_GPU_SPI                 33
#define MSM8916_CE_BAM_BASE             0x00704000
#define MSM8916_CE_BAM_SPI              207
#define MSM8916_BLSP_BAM_BASE           0x07884000
#define MSM8916_BLSP_BAM_SPI            238
#define MSM8916_BLSP_BAM_PIPES          16
/* The serial engines, all wired for I2C here; the UARTs use pipes 0 to 3 */
#define MSM8916_QUP_BASE(n)             (0x078b5000 + (n) * 0x1000)
#define MSM8916_QUP_SPI(n)              (95 + (n))
#define MSM8916_QUP_PIPE(n)             (4 + (n) * 2)
#define MSM8916_CE_BASE                 0x0073a000

#define MSM8916_GIC_DIST_BASE           0x0b000000
#define MSM8916_GIC_HYP_BASE            0x0b001000
#define MSM8916_GIC_CPU_BASE            0x0b002000
#define MSM8916_GIC_VCPU_BASE           0x0b004000
#define MSM8916_QTIMER_BASE             0x0b020000

/* Private peripheral interrupts, relative to the first PPI */
#define MSM8916_PPI_GIC_MAINT           0
#define MSM8916_PPI_TIMER_HYP           1
#define MSM8916_PPI_TIMER_SEC           2
#define MSM8916_PPI_TIMER_PHYS          3
#define MSM8916_PPI_TIMER_VIRT          4

static const struct {
    hwaddr addr;
    int spi;
} msm8916_uarts[MSM8916_NUM_UARTS] = {
    { 0x078af000, 107 },
    { 0x078b0000, 108 },
};

static const struct {
    hwaddr addr;
    int spi;
    int pwr_spi;
} msm8916_sdhcs[MSM8916_NUM_SDHCS] = {
    { 0x07824000, 123, 138 },
    { 0x07864000, 125, 221 },
};

/* Frame 0 is followed by its second view, so frame 1 starts two pages later */
static const struct {
    hwaddr addr;
    int spi;
} msm8916_qtimer_frames[MSM8916_NUM_QTIMER_FRAMES] = {
    { 0x0b021000, 8 },
    { 0x0b023000, 9 },
    { 0x0b024000, 10 },
    { 0x0b025000, 11 },
    { 0x0b026000, 12 },
    { 0x0b027000, 13 },
    { 0x0b028000, 14 },
};

/*
 * Blocks without a model. Naming them makes "-d unimp" show which one the
 * guest needs next.
 */
static const struct {
    const char *name;
    hwaddr addr;
    hwaddr size;
} msm8916_unimp[] = {
    { "msm8916.periph",     0x00000000, 256 * MiB },
    { "msm8916.apps-ss",    0x0b000000, 2 * MiB },
    { "msm8916.spmi",       0x02000000, 0x02000000 },
};

static void msm8916_init(Object *obj)
{
    Msm8916State *s = MSM8916(obj);
    MachineState *ms = MACHINE(qdev_get_machine());
    int i;

    object_initialize_child(obj, "apps-cluster", &s->apps_cluster,
                            TYPE_CPU_CLUSTER);
    qdev_prop_set_uint32(DEVICE(&s->apps_cluster), "cluster-id", 0);
    for (i = 0; i < MIN(ms->smp.cpus, MSM8916_NUM_CPUS); i++) {
        object_initialize_child(OBJECT(&s->apps_cluster), "cpu[*]", &s->cpu[i],
                                ARM_CPU_TYPE_NAME("cortex-a53"));
    }
    s->has_rpm = ms->smp.cpus == MSM8916_MAX_CPUS;
    if (s->has_rpm) {
        object_initialize_child(obj, "rpm-cluster", &s->rpm_cluster,
                                TYPE_CPU_CLUSTER);
        qdev_prop_set_uint32(DEVICE(&s->rpm_cluster), "cluster-id", 1);
        object_initialize_child(OBJECT(&s->rpm_cluster), "rpm", &s->rpm,
                                TYPE_ARMV7M);
        object_initialize_child(obj, "rpm-csr", &s->rpm_csr, TYPE_MSM8916_RPM);
        s->rpm_clk = clock_new(obj, "rpm-clk");
    }
    object_initialize_child(obj, "gic", &s->gic, TYPE_ARM_GIC);
    object_initialize_child(obj, "gcc", &s->gcc, TYPE_MSM8916_GCC);
    object_initialize_child(obj, "tlmm", &s->tlmm, TYPE_MSM8916_TLMM);
    object_initialize_child(obj, "mpm", &s->mpm, TYPE_MSM8916_MPM);
    object_initialize_child(obj, "spmi", &s->spmi, TYPE_MSM_SPMI_ARB);
    object_initialize_child(obj, "usb", &s->usb, TYPE_MSM_CI_UDC);
    object_initialize_child(obj, "mdss", &s->mdss, TYPE_MSM_MDSS);
    object_initialize_child(obj, "gpu", &s->gpu, TYPE_MSM_A3XX);
    object_initialize_child(obj, "smmu", &s->smmu, TYPE_MSM_SMMU);
    object_initialize_child(obj, "gpu-smmu", &s->gpu_smmu, TYPE_MSM_SMMU);
    object_initialize_child(obj, "ce-bam", &s->ce_bam, TYPE_QCOM_BAM);
    object_initialize_child(obj, "blsp-bam", &s->blsp_bam, TYPE_QCOM_BAM);
    for (i = 0; i < MSM8916_NUM_QUPS; i++) {
        object_initialize_child(obj, "i2c[*]", &s->i2c[i], TYPE_MSM_QUP_I2C);
    }
    object_initialize_child(obj, "ce", &s->ce, TYPE_MSM_CE);
    object_initialize_child(obj, "regs", &s->regs, TYPE_MSM8916_REGS);
    object_initialize_child(obj, "pmic", &s->pmic, TYPE_PM8916);
    for (i = 0; i < MSM8916_NUM_SDHCS; i++) {
        object_initialize_child(obj, "sdhc[*]", &s->sdhc[i], TYPE_MSM_SDHCI);
    }
    s->qtimer = qdev_new(TYPE_QCT_QTIMER);
    object_property_add_child(obj, "qtimer", OBJECT(s->qtimer));
    object_unref(OBJECT(s->qtimer));
    for (i = 0; i < MSM8916_NUM_UARTS; i++) {
        object_initialize_child(obj, "uart[*]", &s->uart[i], TYPE_MSM_UARTDM);
    }
}

static bool msm8916_realize_cpus(Msm8916State *s, int num_cpus, Error **errp)
{
    for (int i = 0; i < num_cpus; i++) {
        DeviceState *cpu = DEVICE(&s->cpu[i]);

        qdev_prop_set_uint64(cpu, "cntfrq", MSM8916_XO_SYSTEM_COUNTER_HZ);
        qdev_prop_set_bit(cpu, "has_el3", true);
        qdev_prop_set_bit(cpu, "has_el2", true);
        qdev_prop_set_uint64(cpu, "rvbar", MSM8916_BOOT_ROM_BASE);
        /*
         * On hardware TZ powers up the other cores through the ACC/SAW2
         * blocks, which are not modelled yet.
         */
        qdev_prop_set_bit(cpu, "start-powered-off", i > 0);
        if (!qdev_realize(cpu, NULL, errp)) {
            return false;
        }
    }
    return qdev_realize(DEVICE(&s->apps_cluster), NULL, errp);
}

static bool msm8916_realize_gic(Msm8916State *s, int num_cpus, Error **errp)
{
    static const int timer_ppi[] = {
        [GTIMER_PHYS] = MSM8916_PPI_TIMER_PHYS,
        [GTIMER_VIRT] = MSM8916_PPI_TIMER_VIRT,
        [GTIMER_HYP]  = MSM8916_PPI_TIMER_HYP,
        [GTIMER_SEC]  = MSM8916_PPI_TIMER_SEC,
    };
    DeviceState *gic = DEVICE(&s->gic);
    DeviceState *regs = DEVICE(&s->regs);
    SysBusDevice *sbd = SYS_BUS_DEVICE(&s->gic);

    qdev_prop_set_uint32(gic, "num-irq", MSM8916_NUM_SPIS + GIC_INTERNAL);
    qdev_prop_set_uint32(gic, "revision", 2);
    qdev_prop_set_uint32(gic, "num-cpu", num_cpus);
    qdev_prop_set_bit(gic, "has-security-extensions", true);
    qdev_prop_set_bit(gic, "has-virtualization-extensions", true);
    if (!sysbus_realize(sbd, errp)) {
        return false;
    }
    sysbus_mmio_map(sbd, 0, MSM8916_GIC_DIST_BASE);
    sysbus_mmio_map(sbd, 1, MSM8916_GIC_CPU_BASE);
    sysbus_mmio_map(sbd, 2, MSM8916_GIC_HYP_BASE);
    sysbus_mmio_map(sbd, 3, MSM8916_GIC_VCPU_BASE);

    for (int i = 0; i < num_cpus; i++) {
        DeviceState *cpu = DEVICE(&s->cpu[i]);
        int ppi_base = MSM8916_NUM_SPIS + i * GIC_INTERNAL + GIC_NR_SGIS;

        for (int t = 0; t < ARRAY_SIZE(timer_ppi); t++) {
            qdev_connect_gpio_out(cpu, t,
                                  qdev_get_gpio_in(gic,
                                                   ppi_base + timer_ppi[t]));
        }
        sysbus_connect_irq(sbd, i, qdev_get_gpio_in(cpu, ARM_CPU_IRQ));
        sysbus_connect_irq(sbd, i + num_cpus,
                           qdev_get_gpio_in(cpu, ARM_CPU_FIQ));
        qdev_connect_gpio_out_named(gic, "wake", i,
                                    qdev_get_gpio_in_named(regs,
                                                           MSM8916_REGS_WAKE,
                                                           i));
        sysbus_connect_irq(sbd, i + 2 * num_cpus,
                           qdev_get_gpio_in(cpu, ARM_CPU_VIRQ));
        sysbus_connect_irq(sbd, i + 3 * num_cpus,
                           qdev_get_gpio_in(cpu, ARM_CPU_VFIQ));
        sysbus_connect_irq(sbd, i + 4 * num_cpus,
                           qdev_get_gpio_in(gic,
                                            ppi_base + MSM8916_PPI_GIC_MAINT));
    }
    return true;
}

static bool msm8916_realize_qtimer(Msm8916State *s, Error **errp)
{
    SysBusDevice *sbd = SYS_BUS_DEVICE(s->qtimer);

    qdev_prop_set_uint32(s->qtimer, "freq-hz", MSM8916_XO_SYSTEM_COUNTER_HZ);
    qdev_prop_set_uint32(s->qtimer, "nr_frames", MSM8916_NUM_QTIMER_FRAMES);
    qdev_prop_set_uint32(s->qtimer, "nr_views", 1);
    if (!sysbus_realize(sbd, errp)) {
        return false;
    }
    sysbus_mmio_map(sbd, 0, MSM8916_QTIMER_BASE);

    /*
     * The QTimer model lays its frames out back to back. Alias each one to
     * its MSM8916 address. The second (EL0) view of frame 0 is not modelled.
     */
    for (int i = 0; i < MSM8916_NUM_QTIMER_FRAMES; i++) {
        g_autofree char *name = g_strdup_printf("qtimer-frame%d", i);

        memory_region_init_alias(&s->qtimer_frame[i], OBJECT(s), name,
                                 sysbus_mmio_get_region(sbd, 1),
                                 i * 0x1000, 0x1000);
        memory_region_add_subregion(get_system_memory(),
                                    msm8916_qtimer_frames[i].addr,
                                    &s->qtimer_frame[i]);
        sysbus_connect_irq(sbd, i,
                           qdev_get_gpio_in(DEVICE(&s->gic),
                                            msm8916_qtimer_frames[i].spi));
    }
    return true;
}

static bool msm8916_realize_pmic(Msm8916State *s, Error **errp)
{
    SysBusDevice *mpm = SYS_BUS_DEVICE(&s->mpm);
    SysBusDevice *spmi = SYS_BUS_DEVICE(&s->spmi);

    object_property_set_link(OBJECT(spmi), "pmic", OBJECT(&s->pmic),
                             &error_abort);
    if (!sysbus_realize(SYS_BUS_DEVICE(&s->pmic), errp) ||
        !sysbus_realize(spmi, errp) ||
        !sysbus_realize(mpm, errp)) {
        return false;
    }
    sysbus_mmio_map(spmi, MSM_SPMI_CORE, MSM8916_SPMI_CORE_BASE);
    sysbus_mmio_map(spmi, MSM_SPMI_CHNLS, MSM8916_SPMI_CHNLS_BASE);
    sysbus_mmio_map(spmi, MSM_SPMI_OBSRVR, MSM8916_SPMI_OBSRVR_BASE);
    sysbus_mmio_map(spmi, MSM_SPMI_INTR, MSM8916_SPMI_INTR_BASE);
    sysbus_mmio_map(spmi, MSM_SPMI_CNFG, MSM8916_SPMI_CNFG_BASE);
    sysbus_connect_irq(spmi, 0,
                       qdev_get_gpio_in(DEVICE(&s->gic), MSM8916_SPMI_SPI));
    /* Its pages are interleaved with those of the temperature sensor */
    sysbus_mmio_map_overlap(mpm, 0, MSM8916_MPM_BASE, -600);
    qdev_connect_gpio_out(DEVICE(mpm), 0,
                          qdev_get_gpio_in_named(DEVICE(&s->pmic),
                                                 PM8916_PS_HOLD, 0));
    return true;
}

/*
 * The resource and power manager: a Cortex-M3 which runs the firmware SBL1
 * loaded into its RAM.
 */
static bool msm8916_realize_rpm(Msm8916State *s, Error **errp)
{
    DeviceState *rpm = DEVICE(&s->rpm);

    memory_region_init(&s->rpm_view, OBJECT(s), "msm8916.rpm-view", UINT32_MAX);
    memory_region_init_alias(&s->rpm_view_code, OBJECT(s), "rpm-code",
                             &s->rpm_code_ram, 0, MSM8916_RPM_CODE_RAM_SIZE);
    memory_region_add_subregion(&s->rpm_view, 0, &s->rpm_view_code);
    memory_region_init_alias(&s->rpm_view_data, OBJECT(s), "rpm-data",
                             &s->rpm_data_ram, 0, MSM8916_RPM_DATA_RAM_SIZE);
    memory_region_add_subregion(&s->rpm_view, MSM8916_RPM_VIEW_DATA,
                                &s->rpm_view_data);
    if (!sysbus_realize(SYS_BUS_DEVICE(&s->rpm_csr), errp)) {
        return false;
    }
    sysbus_mmio_map(SYS_BUS_DEVICE(&s->rpm_csr), 0, MSM8916_RPM_CSR_BASE);
    memory_region_init_alias(&s->rpm_view_csr, OBJECT(s), "rpm-csr-view",
                             sysbus_mmio_get_region(
                                 SYS_BUS_DEVICE(&s->rpm_csr), 0),
                             0, MSM8916_RPM_MMIO_SIZE);
    memory_region_add_subregion(&s->rpm_view, MSM8916_RPM_VIEW_CSR,
                                &s->rpm_view_csr);
    memory_region_add_subregion(&s->rpm_view, MSM8916_RPM_VIEW_SOC,
                                sysbus_mmio_get_region(
                                    SYS_BUS_DEVICE(&s->rpm_csr), 1));

    clock_set_hz(s->rpm_clk, MSM8916_XO_SYSTEM_COUNTER_HZ);
    qdev_connect_clock_in(rpm, "cpuclk", s->rpm_clk);
    qdev_connect_clock_in(rpm, "refclk", s->rpm_clk);
    qdev_prop_set_uint32(rpm, "num-irq", MSM8916_RPM_NUM_IRQS);
    qdev_prop_set_string(rpm, "cpu-type", ARM_CPU_TYPE_NAME("cortex-m3"));
    qdev_prop_set_bit(rpm, "start-powered-off", true);
    object_property_set_link(OBJECT(rpm), "memory", OBJECT(&s->rpm_view),
                             &error_abort);
    if (!sysbus_realize(SYS_BUS_DEVICE(rpm), errp) ||
        !qdev_realize(DEVICE(&s->rpm_cluster), NULL, errp)) {
        return false;
    }

    for (int i = 0; i < MSM8916_RPM_NUM_TIMERS; i++) {
        sysbus_connect_irq(SYS_BUS_DEVICE(&s->rpm_csr), i,
                           qdev_get_gpio_in(rpm, MSM8916_RPM_IRQ_TIMER + i));
    }
    for (int i = 0; i < ARRAY_SIZE(msm8916_rpm_ipc_in); i++) {
        qdev_connect_gpio_out(DEVICE(&s->regs), msm8916_rpm_ipc_in[i][0],
                              qdev_get_gpio_in(rpm, msm8916_rpm_ipc_in[i][1]));
    }
    for (int i = 0; i < ARRAY_SIZE(msm8916_rpm_ipc_out); i++) {
        qdev_connect_gpio_out_named(DEVICE(&s->rpm_csr), MSM8916_RPM_IPC,
                                    msm8916_rpm_ipc_out[i][0],
                                    qdev_get_gpio_in(DEVICE(&s->gic),
                                                msm8916_rpm_ipc_out[i][1]));
    }
    return true;
}

/*
 * SBL1 has finished. How hardware releases the RPM from reset is not known:
 * none of the original images was seen writing an obvious control. Start it
 * here, when its firmware is in place.
 */
static void msm8916_sbl_done(void *opaque, int n, int level)
{
    Msm8916State *s = opaque;
    uint32_t *vectors = memory_region_get_ram_ptr(&s->rpm_code_ram);

    if (level && s->has_rpm && !s->rpm_running && vectors[1]) {
        s->rpm_running = true;
        arm_set_cpu_on_and_reset(arm_cpu_mp_affinity(s->rpm.cpu));
    }
}

static void msm8916_reset_hold(Object *obj, ResetType type)
{
    MSM8916(obj)->rpm_running = false;
}

static void msm8916_realize(DeviceState *dev, Error **errp)
{
    Msm8916State *s = MSM8916(dev);
    MachineState *ms = MACHINE(qdev_get_machine());
    int i;

    if (ms->smp.cpus > MSM8916_MAX_CPUS) {
        error_setg(errp, "%s: at most %d CPUs are supported",
                   TYPE_MSM8916, MSM8916_MAX_CPUS);
        return;
    }

    if (!msm8916_realize_cpus(s, MIN(ms->smp.cpus, MSM8916_NUM_CPUS), errp) ||
        !msm8916_realize_gic(s, MIN(ms->smp.cpus, MSM8916_NUM_CPUS), errp) ||
        !msm8916_realize_qtimer(s, errp)) {
        return;
    }

    if (!memory_region_init_ram(&s->rpm_msg_ram, OBJECT(dev),
                                "msm8916.rpm-msg-ram",
                                MSM8916_RPM_MSG_RAM_SIZE, errp) ||
        !memory_region_init_ram(&s->imem, OBJECT(dev), "msm8916.imem",
                                MSM8916_IMEM_SIZE, errp) ||
        !memory_region_init_rom(&s->boot_rom, OBJECT(dev), "msm8916.boot-rom",
                                MSM8916_BOOT_ROM_SIZE, errp) ||
        !memory_region_init_ram(&s->rpm_code_ram, OBJECT(dev),
                                "msm8916.rpm-code-ram",
                                MSM8916_RPM_CODE_RAM_SIZE, errp) ||
        !memory_region_init_ram(&s->rpm_data_ram, OBJECT(dev),
                                "msm8916.rpm-data-ram",
                                MSM8916_RPM_DATA_RAM_SIZE, errp) ||
        !memory_region_init_ram(&s->tcm, OBJECT(dev), "msm8916.tcm",
                                MSM8916_TCM_SIZE, errp)) {
        return;
    }
    memory_region_add_subregion(get_system_memory(), MSM8916_BOOT_ROM_BASE,
                                &s->boot_rom);
    memory_region_add_subregion(get_system_memory(), MSM8916_RPM_CODE_RAM_BASE,
                                &s->rpm_code_ram);
    memory_region_add_subregion(get_system_memory(), MSM8916_RPM_DATA_RAM_BASE,
                                &s->rpm_data_ram);
    memory_region_add_subregion(get_system_memory(), MSM8916_TCM_BASE,
                                &s->tcm);
    memory_region_add_subregion(get_system_memory(), MSM8916_RPM_MSG_RAM_BASE,
                                &s->rpm_msg_ram);
    memory_region_add_subregion(get_system_memory(), MSM8916_IMEM_BASE,
                                &s->imem);

    if (s->has_rpm && !msm8916_realize_rpm(s, errp)) {
        return;
    }

    if (!sysbus_realize(SYS_BUS_DEVICE(&s->gcc), errp)) {
        return;
    }
    qdev_init_gpio_in_named(dev, msm8916_sbl_done, "sbl-done", 1);
    qdev_connect_gpio_out(DEVICE(&s->gcc), 0,
                          qdev_get_gpio_in_named(dev, "sbl-done", 0));
    sysbus_mmio_map(SYS_BUS_DEVICE(&s->gcc), 0, MSM8916_GCC_BASE);

    for (i = 0; i < MSM8916_NUM_UARTS; i++) {
        SysBusDevice *sbd = SYS_BUS_DEVICE(&s->uart[i]);

        if (!sysbus_realize(sbd, errp)) {
            return;
        }
        sysbus_mmio_map(sbd, 0, msm8916_uarts[i].addr);
        sysbus_connect_irq(sbd, 0, qdev_get_gpio_in(DEVICE(&s->gic),
                                                    msm8916_uarts[i].spi));
    }

    if (!msm8916_realize_pmic(s, errp) ||
        !sysbus_realize(SYS_BUS_DEVICE(&s->tlmm), errp)) {
        return;
    }
    sysbus_mmio_map(SYS_BUS_DEVICE(&s->tlmm), 0, MSM8916_TLMM_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(&s->tlmm), 0,
                       qdev_get_gpio_in(DEVICE(&s->gic), MSM8916_TLMM_SPI));
    qdev_connect_gpio_out_named(DEVICE(&s->regs), MSM8916_REGS_TSENS, 0,
                                qdev_get_gpio_in(DEVICE(&s->gic),
                                                 MSM8916_TSENS_SPI));

    for (i = 0; i < MSM8916_NUM_SDHCS; i++) {
        SysBusDevice *sbd = SYS_BUS_DEVICE(&s->sdhc[i]);

        if (!sysbus_realize(sbd, errp)) {
            return;
        }
        sysbus_mmio_map(sbd, 0, msm8916_sdhcs[i].addr);
        sysbus_connect_irq(sbd, 0, qdev_get_gpio_in(DEVICE(&s->gic),
                                                    msm8916_sdhcs[i].spi));
        sysbus_connect_irq(sbd, 1, qdev_get_gpio_in(DEVICE(&s->gic),
                                                    msm8916_sdhcs[i].pwr_spi));
    }

    if (!sysbus_realize(SYS_BUS_DEVICE(&s->usb), errp)) {
        return;
    }
    sysbus_mmio_map(SYS_BUS_DEVICE(&s->usb), 0, MSM8916_USB_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(&s->usb), 0,
                       qdev_get_gpio_in(DEVICE(&s->gic), MSM8916_USB_SPI));

    object_property_set_link(OBJECT(&s->mdss), "dma-mr",
                             OBJECT(msm_smmu_add_stream(&s->smmu, "mdss-smmu",
                                                MSM8916_SMMU_MDSS_STREAM)),
                             &error_abort);
    object_property_set_link(OBJECT(&s->gpu), "dma-mr",
                             OBJECT(msm_smmu_add_stream(&s->gpu_smmu,
                                                "gpu-smmu",
                                                MSM8916_GPU_SMMU_STREAM)),
                             &error_abort);
    qdev_prop_set_uint32(DEVICE(&s->gpu), "base", MSM8916_GPU_BASE);
    qdev_prop_set_uint32(DEVICE(&s->gpu_smmu), "bank-offset", 0x8000);
    qdev_prop_set_uint32(DEVICE(&s->gpu_smmu), "num-banks", 8);
    if (!sysbus_realize(SYS_BUS_DEVICE(&s->smmu), errp) ||
        !sysbus_realize(SYS_BUS_DEVICE(&s->gpu_smmu), errp)) {
        return;
    }
    sysbus_mmio_map(SYS_BUS_DEVICE(&s->smmu), 0, MSM8916_SMMU_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(&s->smmu), 0,
                       qdev_get_gpio_in(DEVICE(&s->gic), MSM8916_SMMU_SPI));
    sysbus_mmio_map(SYS_BUS_DEVICE(&s->gpu_smmu), 0, MSM8916_GPU_SMMU_BASE);

    if (!sysbus_realize(SYS_BUS_DEVICE(&s->mdss), errp)) {
        return;
    }
    sysbus_mmio_map(SYS_BUS_DEVICE(&s->mdss), 0, MSM8916_MDSS_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(&s->mdss), 0,
                       qdev_get_gpio_in(DEVICE(&s->gic), MSM8916_MDSS_SPI));

    if (!sysbus_realize(SYS_BUS_DEVICE(&s->gpu), errp)) {
        return;
    }
    sysbus_mmio_map(SYS_BUS_DEVICE(&s->gpu), 0, MSM8916_GPU_BASE);
    qdev_connect_gpio_out_named(DEVICE(&s->gcc), MSM8916_GCC_GPU_OFF, 0,
                                qdev_get_gpio_in_named(DEVICE(&s->gpu),
                                                       MSM_A3XX_POWER_OFF, 0));
    sysbus_connect_irq(SYS_BUS_DEVICE(&s->gpu), 0,
                       qdev_get_gpio_in(DEVICE(&s->gic), MSM8916_GPU_SPI));

    object_property_set_link(OBJECT(&s->ce), "bam", OBJECT(&s->ce_bam),
                             &error_abort);
    if (!sysbus_realize(SYS_BUS_DEVICE(&s->ce_bam), errp) ||
        !sysbus_realize(SYS_BUS_DEVICE(&s->ce), errp)) {
        return;
    }
    sysbus_mmio_map(SYS_BUS_DEVICE(&s->ce_bam), 0, MSM8916_CE_BAM_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(&s->ce_bam), 0,
                       qdev_get_gpio_in(DEVICE(&s->gic), MSM8916_CE_BAM_SPI));
    sysbus_mmio_map(SYS_BUS_DEVICE(&s->ce), 0, MSM8916_CE_BASE);

    qdev_prop_set_uint32(DEVICE(&s->blsp_bam), "num-pipes",
                         MSM8916_BLSP_BAM_PIPES);
    if (!sysbus_realize(SYS_BUS_DEVICE(&s->blsp_bam), errp)) {
        return;
    }
    sysbus_mmio_map(SYS_BUS_DEVICE(&s->blsp_bam), 0, MSM8916_BLSP_BAM_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(&s->blsp_bam), 0,
                       qdev_get_gpio_in(DEVICE(&s->gic),
                                        MSM8916_BLSP_BAM_SPI));
    for (i = 0; i < MSM8916_NUM_QUPS; i++) {
        SysBusDevice *i2c = SYS_BUS_DEVICE(&s->i2c[i]);

        object_property_set_link(OBJECT(i2c), "bam", OBJECT(&s->blsp_bam),
                                 &error_abort);
        qdev_prop_set_uint32(DEVICE(i2c), "first-pipe", MSM8916_QUP_PIPE(i));
        if (!sysbus_realize(i2c, errp)) {
            return;
        }
        sysbus_mmio_map(i2c, 0, MSM8916_QUP_BASE(i));
        sysbus_connect_irq(i2c, 0,
                           qdev_get_gpio_in(DEVICE(&s->gic),
                                            MSM8916_QUP_SPI(i)));
    }

    if (!sysbus_realize(SYS_BUS_DEVICE(&s->regs), errp)) {
        return;
    }

    /* Later entries sit on top of earlier ones of the same priority */
    for (i = 0; i < ARRAY_SIZE(msm8916_unimp); i++) {
        create_unimplemented_device(msm8916_unimp[i].name,
                                    msm8916_unimp[i].addr,
                                    msm8916_unimp[i].size);
    }
}

static const VMStateDescription vmstate_msm8916 = {
    .name = TYPE_MSM8916,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(rpm_running, Msm8916State),
        VMSTATE_END_OF_LIST()
    }
};

static void msm8916_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.hold = msm8916_reset_hold;
    dc->desc = "Qualcomm MSM8916 SoC";
    dc->vmsd = &vmstate_msm8916;
    dc->realize = msm8916_realize;
    /* Reason: uses the machine's CPU count, maps itself into the system */
    dc->user_creatable = false;
}

static const TypeInfo msm8916_types[] = {
    {
        .name = TYPE_MSM8916,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Msm8916State),
        .instance_init = msm8916_init,
        .class_init = msm8916_class_init,
    },
};

DEFINE_TYPES(msm8916_types)

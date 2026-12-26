/*
 * Qualcomm MSM8916 / APQ8016 (Snapdragon 410) SoC
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_ARM_MSM8916_H
#define HW_ARM_MSM8916_H

#include "hw/arm/armv7m.h"
#include "hw/char/msm_uartdm.h"
#include "hw/core/clock.h"
#include "hw/core/sysbus.h"
#include "hw/cpu/cluster.h"
#include "hw/display/msm_a3xx.h"
#include "hw/display/msm_mdss.h"
#include "hw/dma/qcom_bam.h"
#include "hw/i2c/msm_qup_i2c.h"
#include "hw/gpio/msm8916_tlmm.h"
#include "hw/intc/arm_gic.h"
#include "hw/misc/msm8916_gcc.h"
#include "hw/misc/msm8916_mpm.h"
#include "hw/misc/msm8916_regs.h"
#include "hw/misc/msm8916_rpm.h"
#include "hw/misc/msm_ce.h"
#include "hw/misc/msm_smmu.h"
#include "hw/misc/msm_spmi_arb.h"
#include "hw/misc/pm8916.h"
#include "hw/sd/msm_sdhci.h"
#include "hw/usb/msm_ci_udc.h"
#include "qom/object.h"
#include "target/arm/cpu.h"

#define TYPE_MSM8916 "msm8916"
OBJECT_DECLARE_SIMPLE_TYPE(Msm8916State, MSM8916)

#define MSM8916_NUM_CPUS            4
/* The application cores, then the Cortex-M3 of the RPM */
#define MSM8916_MAX_CPUS            (MSM8916_NUM_CPUS + 1)
#define MSM8916_NUM_UARTS           2
#define MSM8916_NUM_QUPS            6
#define MSM8916_NUM_SDHCS           2
#define MSM8916_NUM_QTIMER_FRAMES   7
#define MSM8916_NUM_SPIS            256

#define MSM8916_BOOT_ROM_BASE   0x00100000
#define MSM8916_RAM_BASE            0x80000000ULL
#define MSM8916_RAM_SIZE_MAX        (2 * GiB)

struct Msm8916State {
    SysBusDevice parent_obj;

    CPUClusterState apps_cluster;
    CPUClusterState rpm_cluster;
    ARMCPU cpu[MSM8916_NUM_CPUS];
    ARMv7MState rpm;
    Msm8916RpmState rpm_csr;
    bool has_rpm;
    bool rpm_running;
    Clock *rpm_clk;
    /* What the RPM sees: its own RAM, and the SoC at an offset */
    MemoryRegion rpm_view;
    MemoryRegion rpm_view_code;
    MemoryRegion rpm_view_data;
    MemoryRegion rpm_view_csr;
    GICState gic;
    DeviceState *qtimer;
    MemoryRegion qtimer_frame[MSM8916_NUM_QTIMER_FRAMES];
    MsmUartdmState uart[MSM8916_NUM_UARTS];
    Msm8916GccState gcc;
    Msm8916TlmmState tlmm;
    Msm8916MpmState mpm;
    MsmSpmiArbState spmi;
    MsmSdhciState sdhc[MSM8916_NUM_SDHCS];
    MsmCiUdcState usb;
    MsmMdssState mdss;
    MsmA3xxState gpu;
    QcomBamState ce_bam;
    QcomBamState blsp_bam;
    MsmSmmuState smmu;
    MsmSmmuState gpu_smmu;
    MsmQupI2cState i2c[MSM8916_NUM_QUPS];
    MsmCeState ce;
    Msm8916RegsState regs;
    /* A separate chip, but every MSM8916 board pairs the SoC with one */
    Pm8916State pmic;
    MemoryRegion imem;
    MemoryRegion boot_rom;
    MemoryRegion rpm_code_ram;
    MemoryRegion rpm_data_ram;
    MemoryRegion tcm;
    MemoryRegion rpm_msg_ram;
};

#endif

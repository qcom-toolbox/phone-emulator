/*
 * Fairphone 4 (Qualcomm Snapdragon 750G, SM7225): what the phone's own firmware
 * needs up to the Fastboot of its bootloader ABL and to its Recovery, and what
 * mainline Linux needs to start and to find the storage.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Addresses and interrupts come from Linux: sm6350.dtsi, sm7225.dtsi and
 * sm7225-fairphone-fp4.dts in arch/arm64/boot/dts/qcom.
 *
 * What is not known or differs:
 *  - The Kryo 570 cores are the closest ones that QEMU has, Cortex-A55 and
 *    Cortex-A76. The latter say that they are a Cortex-A77, on which those of
 *    the phone are based: TrustZone stops on a core that it does not know.
 *  - RAM is one block from 2 GiB on. The bootloader of the phone finds out
 *    how it is really laid out, and Linux does not say.
 *  - The number of interrupt lines is a guess that covers all known ones.
 *  - The boot ROM is a substitute that is loaded with "-bios".
 *  - Without it, the always-on processor does not run, and the machine leaves
 *    a made-up command database in memory for Linux. See qcom_rpmh.c.
 *  - Of the devices behind I2C, only the touch controller and the NFC chip
 *    are there.
 */

#include "qemu/osdep.h"
#include "accel/tcg/cpu-hw.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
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
#include "hw/display/msm_dsi_panel.h"
#include "hw/display/msm_a6xx.h"
#include "hw/display/msm_mdss.h"
#include "hw/gpio/sm6350_tlmm.h"
#include "hw/i2c/qcom_cci.h"
#include "hw/i2c/qcom_geni_i2c.h"
#include "hw/input/hx83112a.h"
#include "hw/misc/sm7225_icp.h"
#include "hw/misc/sm7225_ife.h"
#include "hw/misc/st21nfc.h"
#include "hw/intc/arm_gicv3.h"
#include "hw/misc/msm_ce.h"
#include "hw/misc/msm_smmu.h"
#include "hw/misc/qcom_ipa.h"
#include "hw/misc/qcom_ipcc.h"
#include "hw/misc/qcom_modem.h"
#include "hw/net/qcom_wcn3990.h"
#include "hw/misc/qcom_pdc.h"
#include "hw/misc/qcom_pka.h"
#include "hw/misc/qcom_pmic_arb.h"
#include "hw/misc/qcom_rpmh.h"
#include "hw/misc/sm6350_gcc.h"
#include "hw/misc/camera_chip.h"
#include "hw/misc/pm8008.h"
#include "hw/misc/sm7225_camera.h"
#include "hw/misc/sm7225_cdm.h"
#include "hw/misc/sm7225_other.h"
#include "hw/sd/msm_sdhci.h"
#include "hw/timer/qct-qtimer.h"
#include "hw/ufs/qcom_ufs.h"
#include "hw/usb/qcom_dwc3_udc.h"
#include "elf.h"
#include "qobject/qlist.h"
#include "system/address-spaces.h"
#include "system/cpu-timers.h"
#include "system/qtest.h"
#include "system/system.h"
#include "target/arm/arm-powerctl.h"
#include "target/arm/cpregs.h"
#include "target/arm/cpu.h"
#include "target/arm/cpu-qom.h"
#include "target/arm/gtimer.h"

#define FP4_NUM_LITTLE      6
#define FP4_NUM_CPUS        8
/* QEMU counts the always-on processor too */
#define FP4_NUM_ALL_CPUS    (FP4_NUM_CPUS + 1)
/* On a Mac's own processor its counter cannot be changed */
#define FP4_COUNTER_HZ      (use_m4() ? 24000000 : 19200000)
#define FP4_NUM_SPIS        960

#define FP4_UFS_BASE        0x01d84000
#define FP4_UFS_PHY_BASE    0x01d87000
#define FP4_UFS_ICE_BASE    0x01d90000
#define FP4_UFS_STREAM      0x80
#define FP4_UFS_SPI         265
/* The bootloader makes the serial number of the phone from that of the UFS */
#define FP4_UFS_SERIAL      "QEMU-FP4"
#define FP4_USB_BASE        0x0a600000
#define FP4_USB_STREAM      0x540
#define FP4_USB_SPI         133
#define FP4_UART9_BASE      0x0098c000
#define FP4_UART9_SPI       356
#define FP4_QUP0_STREAM     0x43
#define FP4_QUP1_STREAM     0x4c3
#define FP4_GCC_BASE        0x00100000
#define FP4_PMIC_CORE_BASE  0x0c440000
#define FP4_PMIC_WRITE_BASE 0x0c600000
#define FP4_PMIC_READ_BASE  0x0e600000
#define FP4_PMIC_IRQS_BASE  0x0e700000
#define FP4_PMIC_PDC_PIN    1
#define FP4_PDC_BASE        0x0b220000
#define FP4_TLMM_BASE       0x0f100000
#define FP4_SDHC_BASE       0x08804000
#define FP4_SDHC_SPI        204
#define FP4_SDHC_POWER_SPI  222
#define FP4_NO_SD_CARD_GPIO 94
/* As the default in msm_sdhci.c, without the 8-bit bus */
#define FP4_SDHC_CAPABILITIES 0x3268c8b2
#define FP4_TLMM_SPI        208
#define FP4_TOUCH_ADDRESS   0x48
#define FP4_TOUCH_RESET_GPIO 21
#define FP4_TOUCH_IRQ_GPIO  22
#define FP4_ICP_BASE        0x0ac00000
#define FP4_ICP_SPI         463
#define FP4_ICP_STREAM      0xca2
#define FP4_CDM_BASE        0x0ac48000
#define FP4_CDM_SPI         469
#define FP4_CDM_STREAM      0xc80
#define FP4_IFE_STREAM      0x820
#define FP4_CAMERA_POWER_ADDRESS 0x08
#define FP4_NFC_ADDRESS     0x08
#define FP4_NFC_RESET_GPIO  6
#define FP4_NFC_IRQ_GPIO    9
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
#define FP4_GPU_BASE        0x03d00000
#define FP4_GPU_GMU_BASE    0x03d6a000
#define FP4_GPU_SPI         300
#define FP4_GPU_HFI_SPI     304
#define FP4_GPU_GMU_SPI     305
#define FP4_GPU_STREAM      0
#define FP4_GPU_GMU_STREAM  5
#define FP4_RPMH_BASE       0x18200000
#define FP4_RPMH_SPI        3
#define FP4_DISPLAY_RPMH_BASE 0x0af20000
#define FP4_DISPLAY_RPMH_SPI 129
#define FP4_DISPLAY_BASE    0x0ae00000
#define FP4_DISPLAY_RSCC_BASE 0x0af30000
#define FP4_DISPLAY_SPI     83
#define FP4_DISPLAY_STREAM  0x800
#define FP4_IPCC_BASE       0x00400000
#define FP4_IPCC_SPI        228
#define FP4_IPA_GSI_BASE    0x01e04000
#define FP4_IPA_REG_BASE    0x01e40000
#define FP4_IPA_STREAM      0x440
#define FP4_IPA_SPI         0x137
#define FP4_IPA_GSI_SPI     0x1b0
#define FP4_WLAN_BASE       0x18800000
#define FP4_WLAN_STREAM     0x20
#define FP4_WLAN_CE_SPI     0x19e       /* 12 Copy Engine IRQs: 0x19e..0x1a9 */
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
#define FP4_AOP_IPCC_IRQ    20
#define FP4_AOP_QTIMER_BASE 0x0b090000
#define FP4_AOP_FRAME(n)    (0x0b0a0000 + (n) * 0x10000)
#define FP4_AOP_NUM_FRAMES  2
#define FP4_GICD_BASE       0x17a00000
#define FP4_GICR_BASE       0x17a60000
#define FP4_QTIMER_BASE     0x17c20000
#define FP4_PS_HOLD         0x0c264000
#define FP4_RAM_BASE        0x80000000ULL
#define FP4_RAM_MAX         (8 * GiB)

#define FP4_PPI_TIMER_HYP   0
#define FP4_PPI_TIMER_SEC   1
#define FP4_PPI_TIMER_PHYS  2
#define FP4_PPI_TIMER_VIRT  3
#define FP4_PPI_PMU         5
#define FP4_PPI_GIC_MAINT   8

/* An experiment: 64-bit code of EL1 and EL0 runs on an Apple processor */
static bool use_m4(void)
{
    return cpu_hw_init && getenv("FP4_M4");
}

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

static const struct {
    const char *name;
    hwaddr addr;
    int spi;
} fp4_i2c[] = {
    /* The first two are in block QUP0, the others in QUP1 */
    { "i2c0", 0x00880000, 601 },
    { "i2c2", 0x00888000, 603 },
    { "i2c6", 0x00980000, 353 },
    { "i2c7", 0x00984000, 354 },
    { "i2c8", 0x00988000, 355 },
    { "i2c10", 0x00990000, 357 },
};

static const struct {
    hwaddr addr;
    int spi;
    int unit;
} fp4_camera[] = {
    { 0x0acc4000, 472, SM7225_CAMERA_PICTURES },
    { 0x0ac6b000, 476, SM7225_CAMERA_MOTION },
};

/* Front ends for pictures. Their decoders are right behind them. */
static const struct {
    hwaddr addr;
    int spi;
    int decoder_spi;
} fp4_ife[] = {
    { 0x0acaf000, 465, 464 },
    { 0x0acb6000, 467, 466 },
    { 0x0acbd000, 718, 717 },
};

static const struct {
    hwaddr addr;
    int spi;
} fp4_cci[] = {
    { 0x0ac4a000, 468 },
    { 0x0ac4b000, 462 },
};

/* Chips of the camera modules: controller, its bus, address, and name */
static const struct {
    int cci;
    const char *bus;
    uint8_t addr;
    uint16_t id;
} fp4_camera_chips[] = {
    { 0, "i2c0", 0x1a, 0x0582 },        /* Main camera */
    { 0, "i2c0", 0x50, 0 },             /* Its data, empty */
    { 0, "i2c0", 0x28, 0 },             /* Moves its lens to focus */
    { 0, "i2c0", 0x30, 0 },             /* Moves its lens against shaking */
    { 0, "i2c1", 0x1a, 0x0582 },        /* Ultra-wide camera */
    { 0, "i2c1", 0x50, 0 },             /* Its data, empty */
    { 1, "i2c0", 0x10, 0x0576 },        /* Front camera */
    { 1, "i2c0", 0x50, 0 },             /* Its data, empty */
};

/* Which interrupts the pins of the PDC are */
static const struct {
    int first_pin;
    int first_spi;
    int num;
} fp4_pdc_spis[] = {
    { 0, 480, 94 }, { 94, 609, 31 }, { 125, 63, 1 }, { 126, 655, 12 },
    { 138, 139, 15 },
};

/* GPIOs that are also pins of the PDC, from pinctrl-sm6350.c in Linux */
static const struct {
    uint8_t gpio;
    uint8_t pin;
} fp4_pdc_gpios[] = {
    { 3, 126 }, { 4, 151 }, { 7, 58 }, { 8, 113 }, { 9, 66 }, { 11, 106 },
    { 12, 59 }, { 13, 112 }, { 16, 73 }, { 17, 74 }, { 18, 75 }, { 19, 76 },
    { 21, 130 }, { 22, 96 }, { 23, 146 }, { 24, 114 }, { 25, 83 }, { 27, 84 },
    { 28, 85 }, { 34, 147 }, { 35, 92 }, { 36, 93 }, { 37, 94 }, { 38, 68 },
    { 48, 100 }, { 50, 57 }, { 51, 81 }, { 52, 80 }, { 53, 69 }, { 54, 71 },
    { 55, 70 }, { 57, 152 }, { 58, 115 }, { 59, 116 }, { 60, 117 },
    { 61, 118 }, { 62, 119 }, { 64, 121 }, { 66, 127 }, { 67, 128 },
    { 69, 60 }, { 73, 78 }, { 78, 135 }, { 82, 138 }, { 83, 140 }, { 84, 141 },
    { 85, 98 }, { 87, 88 }, { 88, 107 }, { 89, 109 }, { 90, 110 }, { 91, 111 },
    { 92, 149 }, { 93, 101 }, { 94, 61 }, { 95, 65 }, { 96, 95 }, { 97, 72 },
    { 98, 145 }, { 99, 150 }, { 100, 108 }, { 104, 129 }, { 107, 131 },
    { 110, 132 }, { 112, 133 }, { 114, 134 }, { 116, 136 }, { 118, 137 },
    { 122, 97 }, { 123, 99 }, { 124, 148 }, { 125, 82 }, { 128, 144 },
    { 129, 86 }, { 131, 87 }, { 133, 142 }, { 134, 143 }, { 136, 102 },
    { 137, 91 }, { 138, 77 }, { 139, 79 }, { 140, 90 }, { 142, 103 },
    { 144, 105 }, { 147, 104 }, { 153, 120 }, { 155, 67 },
};

/* Interrupts of the context banks of the SMMU */
static const struct {
    int first_spi;
    int num;
} fp4_smmu_spis[] = {
    { 95, 24 }, { 181, 12 }, { 315, 31 }, { 401, 13 },
};

#define FP4_BIG_MIDR        0x411fd0d0  /* Cortex-A77 r1p0 */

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

/* Registers of the cores that QEMU leaves out. All of them ignore writes. */
#define FP4_CORE_REG(n, op1, m, op2, el) \
    { .name = n, .state = ARM_CP_STATE_AA64, .opc0 = 3, .opc1 = op1, \
      .crn = 15, .crm = m, .opc2 = op2, .access = PL ## el ## _RW, \
      .type = ARM_CP_CONST }
#define FP4_ERROR_REG(n, m, op2) \
    { .name = n, .state = ARM_CP_STATE_AA64, .opc0 = 3, .opc1 = 0, \
      .crn = 5, .crm = m, .opc2 = op2, .access = PL1_RW, \
      .type = ARM_CP_CONST }

/* Errors in caches. There are none. */
static const ARMCPRegInfo fp4_error_regs[] = {
    FP4_ERROR_REG("ERRSELR_EL1", 3, 1),
    FP4_ERROR_REG("ERXFR_EL1", 4, 0),
    FP4_ERROR_REG("ERXCTLR_EL1", 4, 1),
    FP4_ERROR_REG("ERXSTATUS_EL1", 4, 2),
    FP4_ERROR_REG("ERXADDR_EL1", 4, 3),
    FP4_ERROR_REG("ERXMISC0_EL1", 5, 0),
    FP4_ERROR_REG("ERXMISC1_EL1", 5, 1),
};

/*
 * How a Cortex-A55 works inside. TrustZone writes the last one if an interrupt
 * comes just before it removes the power of a core.
 */
static const ARMCPRegInfo fp4_little_regs[] = {
    FP4_CORE_REG("CPUACTLR_EL1", 0, 1, 0, 1),
    FP4_CORE_REG("CPUECTLR_EL1", 0, 1, 4, 1),
    FP4_CORE_REG("CPUPWRCTLR_EL1", 0, 2, 7, 1),
};

/* How a Cortex-A77 works inside, as in QEMU's similar Neoverse N1 */
static const ARMCPRegInfo fp4_big_regs[] = {
    FP4_CORE_REG("CPUACTLR_EL1", 0, 1, 0, 1),
    FP4_CORE_REG("CPUACTLR2_EL1", 0, 1, 1, 1),
    FP4_CORE_REG("CPUACTLR3_EL1", 0, 1, 2, 1),
    FP4_CORE_REG("CPUECTLR_EL1", 0, 1, 4, 1),
    FP4_CORE_REG("CPUPWRCTLR_EL1", 0, 2, 7, 1),
    FP4_CORE_REG("CPUPSELR_EL3", 6, 8, 0, 3),
    FP4_CORE_REG("CPUPCR_EL3", 6, 8, 1, 3),
    FP4_CORE_REG("CPUPOR_EL3", 6, 8, 2, 3),
    FP4_CORE_REG("CPUPMR_EL3", 6, 8, 3, 3),
    /* The cache that all cores share */
    FP4_CORE_REG("CLUSTERCFR_EL1", 0, 3, 0, 1),
    FP4_CORE_REG("CLUSTERACTLR_EL1", 0, 3, 3, 1),
    FP4_CORE_REG("CLUSTERECTLR_EL1", 0, 3, 4, 1),
    FP4_CORE_REG("CLUSTERPWRCTLR_EL1", 0, 3, 5, 1),
    /* TrustZone uses these, too. What they are is not known. */
    FP4_CORE_REG("S3_0_C15_C4_4", 0, 4, 4, 1),
    FP4_CORE_REG("S3_0_C15_C9_0", 0, 9, 0, 1),
    FP4_CORE_REG("S3_3_C15_C0_0", 3, 0, 0, 1),
    FP4_CORE_REG("S3_3_C15_C0_1", 3, 0, 1, 1),
    FP4_CORE_REG("S3_3_C15_C0_2", 3, 0, 2, 1),
    FP4_CORE_REG("S3_3_C15_C0_3", 3, 0, 3, 1),
    FP4_CORE_REG("S3_3_C15_C2_0", 3, 2, 0, 1),
    FP4_CORE_REG("S3_3_C15_C2_1", 3, 2, 1, 1),
    FP4_CORE_REG("S3_3_C15_C2_5", 3, 2, 5, 1),
    FP4_CORE_REG("S3_3_C15_C4_0", 3, 4, 0, 1),
    FP4_CORE_REG("S3_3_C15_C4_1", 3, 4, 1, 1),
    FP4_CORE_REG("S3_3_C15_C4_2", 3, 4, 2, 1),
    FP4_CORE_REG("S3_3_C15_C9_6", 3, 9, 6, 1),
    FP4_CORE_REG("S3_6_C15_C0_0", 6, 0, 0, 3),
    FP4_CORE_REG("S3_6_C15_C0_1", 6, 0, 1, 3),
    FP4_CORE_REG("S3_6_C15_C0_2", 6, 0, 2, 3),
    FP4_CORE_REG("S3_6_C15_C1_0", 6, 1, 0, 3),
    FP4_CORE_REG("S3_6_C15_C1_1", 6, 1, 1, 3),
    FP4_CORE_REG("S3_6_C15_C1_2", 6, 1, 2, 3),
};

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
        if (big) {
            qdev_prop_set_uint64(cpus[i], "midr", FP4_BIG_MIDR);
        }
        /* The phone's device tree has its idle states in this format */
        ARM_CPU(cpus[i])->psci_extended_state = true;
        qdev_prop_set_uint64(cpus[i], "mp-affinity", i << ARM_AFF1_SHIFT);
        qdev_prop_set_bit(cpus[i], "mp-has-threads", true);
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
        define_arm_cp_regs(ARM_CPU(cpus[i]), fp4_error_regs);
        if (big) {
            define_arm_cp_regs(ARM_CPU(cpus[i]), fp4_big_regs);
        } else {
            define_arm_cp_regs(ARM_CPU(cpus[i]), fp4_little_regs);
        }
    }
    for (int i = 0; i < ARRAY_SIZE(clusters); i++) {
        if (clusters[i]) {
            qdev_realize_and_unref(clusters[i], NULL, &error_fatal);
        }
    }
}

/* TrustZone gave power to a core. The first has it from the start. */
static void fp4_core_on(void *opaque, int n, int level)
{
    ARMCPU *cpu = ARM_CPU(qemu_get_cpu(n));

    if (level && n) {
        cpu->rvbar_prop = sm7225_other_core_vector(opaque);
        arm_set_cpu_on_and_reset(arm_cpu_mp_affinity(cpu));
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

static void fp4_create_i2c(MachineState *machine, DeviceState *gic,
                           MemoryRegion *qup0_dma, MemoryRegion *qup1_dma)
{
    for (int i = 0; i < ARRAY_SIZE(fp4_i2c); i++) {
        DeviceState *dev = qdev_new(TYPE_QCOM_GENI_I2C);

        object_property_add_child(OBJECT(machine), fp4_i2c[i].name,
                                  OBJECT(dev));
        object_property_set_link(OBJECT(dev), "dma",
                                 OBJECT(i < 2 ? qup0_dma : qup1_dma),
                                 &error_abort);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, fp4_i2c[i].addr);
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                           qdev_get_gpio_in(gic, fp4_i2c[i].spi));
    }
}

static void fp4_create_display(MachineState *machine, DeviceState *gic,
                               MemoryRegion *dma)
{
    DeviceState *panel = qdev_new(TYPE_HX83112A_PANEL);
    DeviceState *dev = qdev_new(TYPE_MSM_MDSS);

    object_property_add_child(OBJECT(machine), "panel", OBJECT(panel));
    qdev_realize_and_unref(panel, NULL, &error_fatal);

    object_property_add_child(OBJECT(machine), "display", OBJECT(dev));
    object_property_set_link(OBJECT(dev), "panel", OBJECT(panel),
                             &error_abort);
    object_property_set_link(OBJECT(dev), "dma-mr", OBJECT(dma), &error_abort);
    qdev_prop_set_uint8(dev, "chip", MSM_MDSS_SM6350);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, FP4_DISPLAY_BASE);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 1, FP4_DISPLAY_RSCC_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                       qdev_get_gpio_in(gic, FP4_DISPLAY_SPI));
}

/* The graphics processor has an SMMU of its own */
static void fp4_create_gpu(MachineState *machine, DeviceState *gic)
{
    DeviceState *smmu = qdev_new(TYPE_MSM_SMMU);
    DeviceState *dev = qdev_new(TYPE_MSM_A6XX);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    MemoryRegion *stream, *gmu_stream;

    object_property_add_child(OBJECT(machine), "gpu-smmu", OBJECT(smmu));
    qdev_prop_set_bit(smmu, "aarch64", true);
    qdev_prop_set_uint32(smmu, "bank-offset", FP4_GPU_SMMU_BANKS_AT);
    qdev_prop_set_uint32(smmu, "num-banks", FP4_GPU_SMMU_BANKS);
    stream = msm_smmu_add_stream(MSM_SMMU(smmu), "fp4.gpu-dma",
                                 FP4_GPU_STREAM);
    gmu_stream = msm_smmu_add_stream(MSM_SMMU(smmu), "fp4.gmu-dma",
                                     FP4_GPU_GMU_STREAM);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(smmu), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(smmu), 0, FP4_GPU_SMMU_BASE);

    object_property_add_child(OBJECT(machine), "gpu", OBJECT(dev));
    object_property_set_link(OBJECT(dev), "dma-mr", OBJECT(stream),
                             &error_abort);
    object_property_set_link(OBJECT(dev), "gmu-dma-mr", OBJECT(gmu_stream),
                             &error_abort);
    qdev_prop_set_uint32(dev, "smmu-base", FP4_GPU_SMMU_BASE);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, FP4_GPU_BASE);
    sysbus_mmio_map(sbd, 1, FP4_GPU_GMU_BASE);
    sysbus_connect_irq(sbd, 0, qdev_get_gpio_in(gic, FP4_GPU_SPI));
    sysbus_connect_irq(sbd, 1, qdev_get_gpio_in(gic, FP4_GPU_HFI_SPI));
    sysbus_connect_irq(sbd, 2, qdev_get_gpio_in(gic, FP4_GPU_GMU_SPI));
}

static I2CBus *fp4_i2c_bus(MachineState *machine, const char *name)
{
    Object *obj = object_resolve_path_component(OBJECT(machine), name);

    return QCOM_GENI_I2C(obj)->bus;
}

/*
 * Everything that is behind the SMMU. Returns the storage.
 * Logical units: -device ufs-lu,drive=<id>,lun=<number>
 * Protected memory (RPMB): -global qcom-ufs.rpmb=<id>, or it is new each time
 */
static DeviceState *fp4_create_dma_devices(MachineState *machine,
                                           DeviceState *gic, DeviceState *pmic,
                                           MemoryRegion **wlan_stream_out,
                                           MemoryRegion **ipa_stream_out)
{
    DeviceState *smmu = qdev_new(TYPE_MSM_SMMU);
    DeviceState *ufs = qdev_new(TYPE_QCOM_UFS), *dev = ufs;
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    MemoryRegion *stream, *usb_stream, *qup0_stream, *qup1_stream;
    MemoryRegion *display_stream, *icp_stream, *cdm_stream, *ife_stream;
    MemoryRegion *wlan_stream, *ipa_stream;
    int bank = 0;
    g_autofree char *serial = NULL;

    object_property_add_child(OBJECT(machine), "smmu", OBJECT(smmu));
    qdev_prop_set_bit(smmu, "aarch64", true);
    qdev_prop_set_uint32(smmu, "bank-offset", FP4_SMMU_BANKS_AT);
    qdev_prop_set_uint32(smmu, "num-banks", FP4_SMMU_BANKS);
    stream = msm_smmu_add_stream(MSM_SMMU(smmu), "fp4.ufs-dma",
                                 FP4_UFS_STREAM);
    usb_stream = msm_smmu_add_stream(MSM_SMMU(smmu), "fp4.usb-dma",
                                     FP4_USB_STREAM);
    qup0_stream = msm_smmu_add_stream(MSM_SMMU(smmu), "fp4.qup0-dma",
                                      FP4_QUP0_STREAM);
    qup1_stream = msm_smmu_add_stream(MSM_SMMU(smmu), "fp4.qup1-dma",
                                      FP4_QUP1_STREAM);
    display_stream = msm_smmu_add_stream(MSM_SMMU(smmu), "fp4.display-dma",
                                         FP4_DISPLAY_STREAM);
    icp_stream = msm_smmu_add_stream(MSM_SMMU(smmu), "fp4.icp-dma",
                                     FP4_ICP_STREAM);
    cdm_stream = msm_smmu_add_stream(MSM_SMMU(smmu), "fp4.cdm-dma",
                                     FP4_CDM_STREAM);
    ife_stream = msm_smmu_add_stream(MSM_SMMU(smmu), "fp4.ife-dma",
                                     FP4_IFE_STREAM);
    wlan_stream = msm_smmu_add_stream(MSM_SMMU(smmu), "fp4.wlan-dma",
                                      FP4_WLAN_STREAM);
    ipa_stream = msm_smmu_add_stream(MSM_SMMU(smmu), "fp4.ipa-dma",
                                     FP4_IPA_STREAM);
    if (wlan_stream_out) {
        *wlan_stream_out = wlan_stream;
    }
    if (ipa_stream_out) {
        *ipa_stream_out = ipa_stream;
    }
    sysbus_realize_and_unref(SYS_BUS_DEVICE(smmu), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(smmu), 0, FP4_SMMU_BASE);
    for (int i = 0; i < ARRAY_SIZE(fp4_smmu_spis); i++) {
        for (int j = 0; j < fp4_smmu_spis[i].num; j++) {
            qdev_connect_gpio_out_named(smmu, "bank", bank++,
                qdev_get_gpio_in(gic, fp4_smmu_spis[i].first_spi + j));
        }
    }
    fp4_create_i2c(machine, gic, qup0_stream, qup1_stream);
    fp4_create_display(machine, gic, display_stream);

    fp4_create_gpu(machine, gic);

    dev = qdev_new(TYPE_SM7225_ICP);
    object_property_add_child(OBJECT(machine), "icp", OBJECT(dev));
    object_property_set_link(OBJECT(dev), "dma", OBJECT(icp_stream),
                             &error_abort);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, FP4_ICP_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                       qdev_get_gpio_in(gic, FP4_ICP_SPI));

    dev = qdev_new(TYPE_SM7225_CDM);
    object_property_add_child(OBJECT(machine), "cdm", OBJECT(dev));
    object_property_set_link(OBJECT(dev), "dma", OBJECT(cdm_stream),
                             &error_abort);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, FP4_CDM_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                       qdev_get_gpio_in(gic, FP4_CDM_SPI));

    for (int i = 0; i < ARRAY_SIZE(fp4_ife); i++) {
        dev = qdev_new(TYPE_SM7225_IFE);
        object_property_add_child(OBJECT(machine), "ife[*]", OBJECT(dev));
        object_property_set_link(OBJECT(dev), "dma", OBJECT(ife_stream),
                                 &error_abort);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, fp4_ife[i].addr);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 1,
                        fp4_ife[i].addr + SM7225_IFE_SIZE);
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                           qdev_get_gpio_in(gic, fp4_ife[i].spi));
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 1,
                           qdev_get_gpio_in(gic, fp4_ife[i].decoder_spi));
    }

    dev = ufs;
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
    sysbus_mmio_map(sbd, 2, FP4_UFS_ICE_BASE);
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

    dev = qdev_new(TYPE_QCOM_RPMH);
    object_property_add_child(OBJECT(machine), "display-rpmh", OBJECT(dev));
    qdev_prop_set_uint32(dev, "num-drvs", 1);
    qdev_prop_set_uint32(dev, "num-tcs", 2);
    qdev_prop_set_uint32(dev, "tcs-base", 0x1c00);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, FP4_DISPLAY_RPMH_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                       qdev_get_gpio_in(gic, FP4_DISPLAY_RPMH_SPI));

    dev = qdev_new(TYPE_QCOM_PMIC_ARB);
    object_property_add_child(OBJECT(machine), "pmic-arb", OBJECT(dev));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, FP4_PMIC_CORE_BASE);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 1, FP4_PMIC_WRITE_BASE);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 2, FP4_PMIC_READ_BASE);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 3, FP4_PMIC_IRQS_BASE);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 4, FP4_PS_HOLD);

    if (!machine->firmware) {
        db = qcom_rpmh_command_db(&size);
        rom_add_blob_fixed("fp4.command-db", db, size, FP4_COMMAND_DB_BASE);
    }
    return dev;
}

static void fp4_create_pdc(DeviceState *gic, DeviceState *tlmm,
                           DeviceState *pmic)
{
    DeviceState *dev = sysbus_create_simple(TYPE_QCOM_PDC, FP4_PDC_BASE, NULL);

    for (int i = 0; i < ARRAY_SIZE(fp4_pdc_spis); i++) {
        for (int j = 0; j < fp4_pdc_spis[i].num; j++) {
            qdev_connect_gpio_out(dev, fp4_pdc_spis[i].first_pin + j,
                qdev_get_gpio_in(gic, fp4_pdc_spis[i].first_spi + j));
        }
    }
    for (int i = 0; i < ARRAY_SIZE(fp4_pdc_gpios); i++) {
        /* This one is an output, to the touch controller */
        if (fp4_pdc_gpios[i].gpio != FP4_TOUCH_RESET_GPIO) {
            qdev_connect_gpio_out(tlmm, fp4_pdc_gpios[i].gpio,
                qdev_get_gpio_in(dev, fp4_pdc_gpios[i].pin));
        }
    }
    sysbus_connect_irq(SYS_BUS_DEVICE(pmic), 0,
                       qdev_get_gpio_in(dev, FP4_PMIC_PDC_PIN));
}

static void fp4_init(MachineState *machine)
{
    DeviceState *cpus[FP4_NUM_CPUS], *gic, *pmic, *ufs, *uart, *tlmm, *other;
    DeviceState *sdhci, *ipcc, *dev;
    DeviceState *cci[ARRAY_SIZE(fp4_cci)];
    MemoryRegion *wlan_stream = NULL, *ipa_stream = NULL;

    if (use_m4()) {
        cpu_hw_init();
    }
    if (machine->ram_size > FP4_RAM_MAX) {
        error_report("RAM size above the maximum of 8 GiB");
        exit(1);
    }
    fp4_create_cpus(machine, cpus);
    gic = fp4_create_gic(machine, cpus);
    fp4_create_qtimer(machine, gic);
    pmic = fp4_create_power(machine, gic);
    ufs = fp4_create_dma_devices(machine, gic, pmic, &wlan_stream,
                                 &ipa_stream);
    fp4_create_crypto(machine, gic);
    sysbus_create_simple(TYPE_SM6350_GCC, FP4_GCC_BASE, NULL);
    tlmm = sysbus_create_simple(TYPE_SM6350_TLMM, FP4_TLMM_BASE,
                                qdev_get_gpio_in(gic, FP4_TLMM_SPI));
    fp4_create_pdc(gic, tlmm, pmic);
    qemu_irq_raise(qdev_get_gpio_in(tlmm, FP4_NO_EDL_CABLE_GPIO));

    dev = DEVICE(i2c_slave_new(TYPE_HX83112A_TOUCH, FP4_TOUCH_ADDRESS));
    object_property_add_child(OBJECT(machine), "touch", OBJECT(dev));
    i2c_slave_realize_and_unref(I2C_SLAVE(dev), fp4_i2c_bus(machine, "i2c8"),
                                &error_fatal);
    qdev_connect_gpio_out(dev, 0, qdev_get_gpio_in(tlmm, FP4_TOUCH_IRQ_GPIO));
    qdev_connect_gpio_out(tlmm, FP4_TOUCH_RESET_GPIO,
                          qdev_get_gpio_in(dev, 0));

    dev = DEVICE(i2c_slave_new(TYPE_ST21NFC, FP4_NFC_ADDRESS));
    object_property_add_child(OBJECT(machine), "nfc", OBJECT(dev));
    i2c_slave_realize_and_unref(I2C_SLAVE(dev), fp4_i2c_bus(machine, "i2c0"),
                                &error_fatal);
    qdev_connect_gpio_out(dev, 0, qdev_get_gpio_in(tlmm, FP4_NFC_IRQ_GPIO));
    qdev_connect_gpio_out(tlmm, FP4_NFC_RESET_GPIO, qdev_get_gpio_in(dev, 0));

    uart = qdev_new(TYPE_QCOM_GENI_UART);
    object_property_add_child(OBJECT(machine), "uart9", OBJECT(uart));
    qdev_prop_set_chr(uart, "chardev", serial_hd(0));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(uart), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(uart), 0, FP4_UART9_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(uart), 0,
                       qdev_get_gpio_in(gic, FP4_UART9_SPI));

    /* SD card slot, empty */
    sdhci = qdev_new(TYPE_MSM_SDHCI);
    object_property_add_child(OBJECT(machine), "sd-slot", OBJECT(sdhci));
    qdev_prop_set_bit(sdhci, "version5", true);
    qdev_prop_set_uint64(sdhci, "capabilities", FP4_SDHC_CAPABILITIES);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(sdhci), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(sdhci), 0, FP4_SDHC_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(sdhci), 0,
                       qdev_get_gpio_in(gic, FP4_SDHC_SPI));
    sysbus_connect_irq(SYS_BUS_DEVICE(sdhci), 1,
                       qdev_get_gpio_in(gic, FP4_SDHC_POWER_SPI));
    qemu_irq_raise(qdev_get_gpio_in(tlmm, FP4_NO_SD_CARD_GPIO));

    for (int i = 0; i < ARRAY_SIZE(fp4_camera); i++) {
        DeviceState *dev = qdev_new(TYPE_SM7225_CAMERA);

        object_property_add_child(OBJECT(machine), "camera[*]", OBJECT(dev));
        qdev_prop_set_uint8(dev, "unit", fp4_camera[i].unit);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, fp4_camera[i].addr);
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                           qdev_get_gpio_in(gic, fp4_camera[i].spi));
    }

    /* The power of the cameras */
    for (int i = 0; i < 2; i++) {
        i2c_slave_create_simple(fp4_i2c_bus(machine, "i2c10"), TYPE_PM8008,
                                FP4_CAMERA_POWER_ADDRESS + i);
    }
    for (int i = 0; i < ARRAY_SIZE(fp4_cci); i++) {
        cci[i] = sysbus_create_simple(TYPE_QCOM_CCI, fp4_cci[i].addr,
                                      qdev_get_gpio_in(gic, fp4_cci[i].spi));
    }
    for (int i = 0; i < ARRAY_SIZE(fp4_camera_chips); i++) {
        BusState *bus = qdev_get_child_bus(cci[fp4_camera_chips[i].cci],
                                           fp4_camera_chips[i].bus);
        I2CSlave *chip = i2c_slave_new(TYPE_CAMERA_CHIP,
                                       fp4_camera_chips[i].addr);

        qdev_prop_set_uint16(DEVICE(chip), "id", fp4_camera_chips[i].id);
        i2c_slave_realize_and_unref(chip, I2C_BUS(bus), &error_fatal);
    }

    ipcc = sysbus_create_simple(TYPE_QCOM_IPCC, FP4_IPCC_BASE, NULL);
    sysbus_connect_irq(SYS_BUS_DEVICE(ipcc), QCOM_IPCC_APPS,
                       qdev_get_gpio_in(gic, FP4_IPCC_SPI));

    dev = qdev_new(TYPE_QCOM_IPA);
    object_property_add_child(OBJECT(machine), "ipa", OBJECT(dev));
    object_property_set_link(OBJECT(dev), "dma", OBJECT(ipa_stream),
                             &error_abort);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, FP4_IPA_GSI_BASE);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 1, FP4_IPA_REG_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                       qdev_get_gpio_in(gic, FP4_IPA_SPI));
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 1,
                       qdev_get_gpio_in(gic, FP4_IPA_GSI_SPI));

    other = qdev_new(TYPE_SM7225_OTHER);
    object_property_add_child(OBJECT(machine), "other", OBJECT(other));
    qdev_prop_set_uint64(other, "ram-size", machine->ram_size);
    qdev_prop_set_bit(other, "rpmb-has-key", QCOM_UFS(ufs)->ufs.rpmb.key_set);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(other), &error_fatal);
    sysbus_mmio_map_overlap(SYS_BUS_DEVICE(other), 0, 0, -1000);
    for (int i = 0; machine->firmware && i < fp4_num_cpus(machine); i++) {
        qdev_connect_gpio_out_named(other, "core-on", i,
                                    qemu_allocate_irq(fp4_core_on, other, i));
    }
    if (machine->firmware && machine->smp.cpus == FP4_NUM_ALL_CPUS) {
        DeviceState *aop = fp4_create_aop(machine);
        DeviceState *modem = qdev_new(TYPE_QCOM_MODEM);

        qdev_connect_gpio_out_named(other, "aop-start", 0,
                                    qdev_get_gpio_in_named(aop, "start", 0));
        qdev_connect_gpio_out_named(other, "memory-done", 0,
                                    qdev_get_gpio_in(aop, FP4_AOP_MEMORY_IRQ));
        sysbus_connect_irq(SYS_BUS_DEVICE(ipcc), QCOM_IPCC_AOP,
                           qdev_get_gpio_in(aop, FP4_AOP_IPCC_IRQ));

        object_property_add_child(OBJECT(machine), "modem", OBJECT(modem));
        object_property_set_link(OBJECT(modem), "ipcc", OBJECT(ipcc),
                                 &error_abort);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(modem), &error_fatal);
        qdev_connect_gpio_out_named(other, "modem-start", 0,
                                    qdev_get_gpio_in_named(modem, "start", 0));
        sysbus_connect_irq(SYS_BUS_DEVICE(ipcc), QCOM_IPCC_MPSS,
                           qdev_get_gpio_in_named(modem, "ipcc", 0));

        dev = qdev_new(TYPE_QCOM_WCN3990);
        object_property_add_child(OBJECT(machine), "wlan", OBJECT(dev));
        object_property_set_link(OBJECT(dev), "modem", OBJECT(modem),
                                 &error_abort);
        object_property_set_link(OBJECT(dev), "dma", OBJECT(wlan_stream),
                                 &error_abort);
        qemu_configure_nic_device(dev, true, NULL);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, FP4_WLAN_BASE);
        for (int i = 0; i < WCN3990_NUM_CE; i++) {
            sysbus_connect_irq(SYS_BUS_DEVICE(dev), i,
                               qdev_get_gpio_in(gic, FP4_WLAN_CE_SPI + i));
        }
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

static void fp4_get_clock_divisor(Object *obj, Visitor *v, const char *name,
                                  void *opaque, Error **errp)
{
    uint32_t divisor = cpu_clock_divisor;

    visit_type_uint32(v, name, &divisor, errp);
}

static void fp4_set_clock_divisor(Object *obj, Visitor *v, const char *name,
                                  void *opaque, Error **errp)
{
    uint32_t divisor;

    if (!visit_type_uint32(v, name, &divisor, errp)) {
        return;
    }
    if (divisor < 1 || divisor > 100) {
        error_setg(errp, "'%s' must be between 1 and 100", name);
        return;
    }
    cpu_clock_set_divisor(divisor);
}

static void fp4_machine_init(MachineClass *mc)
{
    ObjectClass *oc = OBJECT_CLASS(mc);

    object_class_property_add(oc, "clock-divisor", "uint32", NULL,
                              fp4_get_clock_divisor, fp4_set_clock_divisor,
                              NULL, NULL);
    object_class_property_set_description(oc, "clock-divisor",
        "The phone's clock runs at this fraction of the real speed; can be "
        "changed while it runs");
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

/*
 * Qualcomm SDCC4 SD/eMMC controller: vendor wrapper around SDHCI
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_SD_MSM_SDHCI_H
#define HW_SD_MSM_SDHCI_H

#include "hw/core/sysbus.h"
#include "qom/object.h"
#include "hw/sd/sdhci.h"

#define TYPE_MSM_SDHCI "msm-sdhci"
OBJECT_DECLARE_SIMPLE_TYPE(MsmSdhciState, MSM_SDHCI)

#define MSM_SDHCI_CORE_SIZE     0x900
#define MSM_SDHCI_STD_SIZE      0x100
#define MSM_SDHCI_VENDOR_SIZE   0x100
#define MSM_SDHCI_MMIO_SIZE \
    (MSM_SDHCI_CORE_SIZE + MSM_SDHCI_STD_SIZE + MSM_SDHCI_VENDOR_SIZE)

/*
 * Interrupt 0 is the SDHCI interrupt, interrupt 1 reports power requests.
 * Version 5 has no MCI interface, its standard registers come first, and those
 * that remain are elsewhere.
 */
struct MsmSdhciState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    SDHCIState sdhci;
    qemu_irq pwr_irq;
    bool version5;
    uint64_t capabilities;

    uint32_t core[MSM_SDHCI_CORE_SIZE / 4];
    uint32_t vendor[MSM_SDHCI_VENDOR_SIZE / 4];
    uint32_t pwr_status;
    uint16_t transfer_mode;     /* The generic model drops some bits */
    bool pwr_pending;
    bool bus_on;
};

#endif

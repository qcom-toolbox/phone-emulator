/*
 * Qualcomm RPMh: requests to the always-on processor
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_QCOM_RPMH_H
#define HW_MISC_QCOM_RPMH_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_QCOM_RPMH "qcom-rpmh"
OBJECT_DECLARE_SIMPLE_TYPE(QcomRpmhState, QCOM_RPMH)

#define QCOM_RPMH_NUM_DRVS      3
#define QCOM_RPMH_DRV_SIZE      0x10000
/* Resources have addresses of 20 bits, one register every 4 */
#define QCOM_RPMH_NUM_RESOURCES 0x40000

struct QcomRpmhState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    uint32_t num_drvs;
    uint32_t num_tcs;
    uint32_t num_commands;
    uint32_t tcs_base;
    qemu_irq irq[QCOM_RPMH_NUM_DRVS];
    uint32_t regs[QCOM_RPMH_NUM_DRVS * QCOM_RPMH_DRV_SIZE / 4];
    uint32_t irq_status[QCOM_RPMH_NUM_DRVS];
    uint32_t resources[QCOM_RPMH_NUM_RESOURCES];
};

/*
 * The table with names and addresses of the resources, which the always-on
 * processor leaves in memory. Free with g_free().
 */
void *qcom_rpmh_command_db(size_t *size);

#endif

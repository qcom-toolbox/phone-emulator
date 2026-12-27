/*
 * Camera units of the Qualcomm SM7225, only as far as their reset
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_SM7225_CAMERA_H
#define HW_MISC_SM7225_CAMERA_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_SM7225_CAMERA "sm7225-camera"
OBJECT_DECLARE_SIMPLE_TYPE(Sm7225CameraState, SM7225_CAMERA)

#define SM7225_CAMERA_SIZE      0x1000

/* What kind of unit it is, for property "unit" */
enum {
    SM7225_CAMERA_COMMANDS,     /* Writes registers as told in memory (CDM) */
    SM7225_CAMERA_PICTURES,     /* Front end for pictures (IFE) */
    SM7225_CAMERA_MOTION,       /* Finds motion between pictures (LRME) */
    SM7225_CAMERA_NUM_KINDS
};

/* The first page of one unit, and its interrupt */
struct Sm7225CameraState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    qemu_irq irq;
    uint8_t unit;
    uint32_t regs[SM7225_CAMERA_SIZE / 4];
    uint32_t status;
};

#endif

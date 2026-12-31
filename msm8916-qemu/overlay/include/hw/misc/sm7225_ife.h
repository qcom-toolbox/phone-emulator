/*
 * Front end for pictures (IFE) of the camera of the Qualcomm SM7225
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_SM7225_IFE_H
#define HW_MISC_SM7225_IFE_H

/*
 * Memory region 0 and interrupt 0 belong to the front end itself, region 1 and
 * interrupt 1 to its decoder for what the sensor sends (CSID). Property "dma"
 * is the memory that it puts pictures into.
 */
#define TYPE_SM7225_IFE "sm7225-ife"

#define SM7225_IFE_SIZE         0x4000
#define SM7225_IFE_CSID_SIZE    0x1000

#endif

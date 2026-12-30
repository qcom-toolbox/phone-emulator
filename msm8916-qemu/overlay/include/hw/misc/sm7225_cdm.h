/*
 * Command reader of the camera (CDM) of the Qualcomm SM7225
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_SM7225_CDM_H
#define HW_MISC_SM7225_CDM_H

/*
 * Memory region 0 has its registers, interrupt 0 goes to the processors.
 * Property "dma" is the memory that it reads commands from.
 */
#define TYPE_SM7225_CDM "sm7225-cdm"

#define SM7225_CDM_SIZE         0x1000

#endif

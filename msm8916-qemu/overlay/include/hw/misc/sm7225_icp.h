/*
 * Camera processor (ICP) of the Qualcomm SM7225
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_SM7225_ICP_H
#define HW_MISC_SM7225_ICP_H

/*
 * Memory region 0 has its registers, interrupt 0 goes to the processors.
 * Property "dma" is the memory that it sees.
 */
#define TYPE_SM7225_ICP "sm7225-icp"

#define SM7225_ICP_SIZE         0x1b000

#endif

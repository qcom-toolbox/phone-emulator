/*
 * Chip of a camera module, only its registers
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_CAMERA_CHIP_H
#define HW_MISC_CAMERA_CHIP_H

/*
 * An I2C device. Property "id" is what it calls itself in register 0x16, as
 * image sensors of Sony do.
 */
#define TYPE_CAMERA_CHIP "camera-chip"

#endif

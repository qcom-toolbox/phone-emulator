/*
 * FocalTech FT6436 touch controller
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_INPUT_FT6436_H
#define HW_INPUT_FT6436_H

/*
 * An I2C device. GPIO output 0 is the interrupt (active low), GPIO input 0
 * the reset (active low). Properties "width" and "height" give the size of
 * the panel in pixels. The named inputs are fingers on the keys below the
 * display, from left to right: menu, home, back.
 */
#define TYPE_FT6436 "ft6436"
#define FT6436_KEY "key"
#define FT6436_NUM_KEYS 3

#endif

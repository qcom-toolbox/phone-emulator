/*
 * Himax HX83112A display driver: the touch controller in it
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_INPUT_HX83112A_H
#define HW_INPUT_HX83112A_H

/*
 * An I2C device. GPIO output 0 is the interrupt (active low), GPIO input 0
 * the reset (active low). Properties "width" and "height" give the size of
 * the panel in pixels.
 */
#define TYPE_HX83112A_TOUCH "hx83112a-touch"

#endif

/*
 * Qualcomm camera control interface (CCI)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_I2C_QCOM_CCI_H
#define HW_I2C_QCOM_CCI_H

/*
 * Memory region 0 has its registers, interrupt 0 goes to the processors.
 * The buses of its two masters are "i2c0" and "i2c1".
 */
#define TYPE_QCOM_CCI "qcom-cci"

#define QCOM_CCI_SIZE           0x1000

#endif

/*
 * Qualcomm PM8916 power management chip
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_PM8916_H
#define HW_MISC_PM8916_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_PM8916 "pm8916"
OBJECT_DECLARE_SIMPLE_TYPE(Pm8916State, PM8916)

#define PM8916_NUM_SIDS     2

/* Named GPIO inputs; the keys are 1 while pressed */
#define PM8916_PWRKEY       "pwrkey"
#define PM8916_RESIN        "resin"
#define PM8916_PS_HOLD      "ps-hold"

/* A peripheral, as in pm8916_periphs, raises interrupts */
typedef void Pm8916IrqFunc(void *opaque, uint16_t periph, uint8_t mask);

struct Pm8916State {
    SysBusDevice parent_obj;

    Pm8916IrqFunc *irq_func;
    void *irq_opaque;
    QEMUTimer *alarm;
    int64_t rtc_offset;         /* Seconds from the host's clock */

    uint8_t regs[PM8916_NUM_SIDS][0x10000];
    /* Properties that can change at any time */
    int32_t usb_present;
    int32_t vbat_uv;
    int32_t temperature;
    uint32_t board_id_uv;
    uint8_t keys;
    bool ps_hold;
    uint8_t reset_type;
};

/* Peripherals present on the chip, as (slave ID << 8 | peripheral ID) */
extern const uint16_t pm8916_periphs[];
extern const int pm8916_num_periphs;

void pm8916_set_irq_func(Pm8916State *s, Pm8916IrqFunc *func, void *opaque);
uint8_t pm8916_read(Pm8916State *s, unsigned sid, uint16_t addr);
void pm8916_write(Pm8916State *s, unsigned sid, uint16_t addr, uint8_t val);

#endif

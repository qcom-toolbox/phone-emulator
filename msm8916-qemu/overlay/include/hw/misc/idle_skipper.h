/*
 * Skips the time in which the whole machine sleeps
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_IDLE_SKIPPER_H
#define HW_MISC_IDLE_SKIPPER_H

#include "hw/core/qdev.h"
#include "qom/object.h"

#define TYPE_IDLE_SKIPPER "idle-skipper"
OBJECT_DECLARE_SIMPLE_TYPE(IdleSkipperState, IDLE_SKIPPER)

struct IdleSkipperState {
    DeviceState parent_obj;

    QEMUTimer *timer;
    /* Works for so long on the machine's clock; 0 is off */
    int32_t seconds;
    int64_t end_ns;
    int64_t skipped_ns;
    /* A device that computes in a thread of its own */
    bool (*busy)(void *opaque);
    void *busy_opaque;
};

#endif

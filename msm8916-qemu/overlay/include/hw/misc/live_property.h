/*
 * Device properties that describe the surroundings of the phone, such as the
 * battery level or the light, and can be changed while it runs
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_LIVE_PROPERTY_H
#define HW_MISC_LIVE_PROPERTY_H

#include "qom/object.h"

typedef struct LiveProperty {
    const char *name;
    const char *desc;
    size_t offset;              /* Of the int32_t in the instance */
    int32_t min;
    int32_t max;
    int32_t def;
    bool boolean;
} LiveProperty;

/* Called after a property of a realized device got another value */
typedef void LivePropertyChanged(Object *obj, const LiveProperty *prop);

/* For class_init, the array must stay */
void live_properties_add(ObjectClass *klass, const LiveProperty *props,
                         int num, LivePropertyChanged *changed);
/* For instance_init: sets the defaults */
void live_properties_init(Object *obj, const LiveProperty *props, int num);

#endif

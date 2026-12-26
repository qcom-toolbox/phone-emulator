/*
 * Device properties that can be changed while the machine runs
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/core/qdev.h"
#include "hw/misc/live_property.h"
#include "qapi/error.h"
#include "qapi/qapi-builtin-type-infos.h"
#include "qapi/visitor.h"

typedef struct LivePropertyInfo {
    const LiveProperty *prop;
    LivePropertyChanged *changed;
} LivePropertyInfo;

static int32_t *live_property_value(Object *obj, const LiveProperty *prop)
{
    return (int32_t *)((char *)obj + prop->offset);
}

static void live_property_get(Object *obj, Visitor *v, const char *name,
                              void *opaque, Error **errp)
{
    const LiveProperty *prop = ((LivePropertyInfo *)opaque)->prop;
    int32_t value = *live_property_value(obj, prop);

    if (prop->boolean) {
        bool on = value;

        visit_type_bool(v, name, &on, errp);
    } else {
        visit_type_int32(v, name, &value, errp);
    }
}

static void live_property_set(Object *obj, Visitor *v, const char *name,
                              void *opaque, Error **errp)
{
    LivePropertyInfo *info = opaque;
    const LiveProperty *prop = info->prop;
    int32_t *field = live_property_value(obj, prop);
    int32_t value;

    if (prop->boolean) {
        bool on;

        if (!visit_type_bool(v, name, &on, errp)) {
            return;
        }
        value = on;
    } else {
        if (!visit_type_int32(v, name, &value, errp)) {
            return;
        }
        if (value < prop->min || value > prop->max) {
            error_setg(errp, "%s must be between %d and %d", prop->name,
                       prop->min, prop->max);
            return;
        }
    }
    if (*field != value) {
        *field = value;
        if (DEVICE(obj)->realized) {
            info->changed(obj, prop);
        }
    }
}

void live_properties_add(ObjectClass *klass, const LiveProperty *props,
                         int num, LivePropertyChanged *changed)
{
    for (int i = 0; i < num; i++) {
        LivePropertyInfo *info = g_new(LivePropertyInfo, 1);

        info->prop = &props[i];
        info->changed = changed;
        object_class_property_add(klass, props[i].name,
                                  props[i].boolean ? "bool" : "int32",
                                  props[i].boolean ? &bool_type_info
                                                   : &int32_type_info,
                                  live_property_get, live_property_set, NULL,
                                  info);
        object_class_property_set_description(klass, props[i].name,
                                              props[i].desc);
    }
}

void live_properties_init(Object *obj, const LiveProperty *props, int num)
{
    for (int i = 0; i < num; i++) {
        *live_property_value(obj, &props[i]) = props[i].def;
    }
}

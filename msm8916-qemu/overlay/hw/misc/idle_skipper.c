/*
 * Skips the time in which the whole machine sleeps
 *
 * Software that waits for missing hardware can sleep for minutes while it
 * starts. When all CPUs sleep and no device works, nothing can happen before
 * the next timer, so the machine's clock is put forward to it. The guest
 * cannot tell: no timer is late, and none is left out. Its time of day is
 * ahead afterwards; the clock then runs a little slower until it is right.
 *
 * This is not hardware. It is off unless somebody sets the property.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/core/cpu.h"
#include "hw/misc/idle_skipper.h"
#include "hw/misc/live_property.h"
#include "qemu/timer.h"
#include "system/cpu-timers.h"
#include "system/cpus.h"
#include "system/runstate.h"

#define LOOK_NS         (1 * SCALE_MS)
#define LOOK_AGAIN_NS   (100 * SCALE_US)    /* After it was asleep */
#define WORTH_NS        (200 * SCALE_US)

/*
 * TLB flushes do not wake a halted CPU, they stay in its queue. It would count
 * as busy until something else wakes it, so let it do them now.
 */
static bool idle_skipper_all_asleep(void)
{
    CPUState *cpu;
    bool asleep = true;

    CPU_FOREACH(cpu) {
        if (!cpu_thread_is_idle(cpu)) {
            asleep = false;
            if (cpu->halted && !cpu_has_work(cpu)) {
                qemu_cpu_kick(cpu);
            }
        }
    }
    return asleep;
}

static void idle_skipper_look(void *opaque)
{
    IdleSkipperState *s = opaque;
    int64_t end = s->end_ns;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int64_t next = LOOK_NS;

    if (now >= end) {
        s->seconds = 0;
        cpu_clock_repay(s->skipped_ns);
        s->skipped_ns = 0;
        return;
    }
    if (runstate_is_running() && idle_skipper_all_asleep() &&
        !(s->busy && s->busy(s->busy_opaque))) {
        int64_t left = qemu_clock_deadline_ns_all(QEMU_CLOCK_VIRTUAL,
                                                  QEMU_TIMER_ATTR_ALL);

        if (left > WORTH_NS) {
            left = MIN(left, end - now);
            cpu_clock_skip(left);
            s->skipped_ns += left;
            qemu_clock_notify(QEMU_CLOCK_VIRTUAL);
        }
        next = LOOK_AGAIN_NS;
    }
    timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_REALTIME) + next);
}

static void idle_skipper_changed(Object *obj, const LiveProperty *prop)
{
    IdleSkipperState *s = IDLE_SKIPPER(obj);

    s->end_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                s->seconds * NANOSECONDS_PER_SECOND;
    timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_REALTIME));
}

static const LiveProperty idle_skipper_live[] = {
    {
        .name = "seconds",
        .desc = "Skip idle time for so long on the machine's clock",
        .offset = offsetof(IdleSkipperState, seconds),
        .min = 0, .max = 3600,
    },
};

static void idle_skipper_init(Object *obj)
{
    IDLE_SKIPPER(obj)->timer = timer_new_ns(QEMU_CLOCK_REALTIME,
                                            idle_skipper_look, obj);
    live_properties_init(obj, idle_skipper_live,
                         ARRAY_SIZE(idle_skipper_live));
}

static void idle_skipper_finalize(Object *obj)
{
    timer_free(IDLE_SKIPPER(obj)->timer);
}

static void idle_skipper_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "Skips the time in which the whole machine sleeps";
    /* Reason: the board tells it which devices to ask */
    dc->user_creatable = false;
    live_properties_add(klass, idle_skipper_live,
                        ARRAY_SIZE(idle_skipper_live), idle_skipper_changed);
}

static const TypeInfo idle_skipper_types[] = {
    {
        .name = TYPE_IDLE_SKIPPER,
        .parent = TYPE_DEVICE,
        .instance_size = sizeof(IdleSkipperState),
        .instance_init = idle_skipper_init,
        .instance_finalize = idle_skipper_finalize,
        .class_init = idle_skipper_class_init,
    },
};

DEFINE_TYPES(idle_skipper_types)

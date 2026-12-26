/*
 * Boards with the Qualcomm Snapdragon 410:
 *  - 96Boards DragonBoard 410c (APQ8016E)
 *  - Xiaomi Redmi 2, made by Wingtech as WT88047 (MSM8916)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qapi/qapi-builtin-type-infos.h"
#include "qapi/visitor.h"
#include "qobject/qobject.h"
#include "qom/qom-qobject.h"
#include "qemu/error-report.h"
#include "qemu/units.h"
#include "hw/arm/boot.h"
#include "hw/arm/msm8916.h"
#include "hw/core/boards.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/i2c/i2c.h"
#include "hw/input/ft6436.h"
#include "hw/misc/idle_skipper.h"
#include "hw/misc/smb1360.h"
#include "hw/misc/wt88047_sensors.h"
#include "hw/sd/sd.h"
#include "standard-headers/linux/input-event-codes.h"
#include "system/address-spaces.h"
#include "system/block-backend.h"
#include "system/blockdev.h"
#include "system/qtest.h"
#include "system/system.h"
#include "ui/input.h"

/* The debug console of both boards is BLSP UART2: it gets the first -serial */
#define MSM8916_CONSOLE_UART 1

/* Volume up pulls this SoC pin to ground; the other keys go to the PMIC */
#define MSM8916_VOLUME_UP_GPIO 107

/* From the device tree of the phone */
#define WT88047_CHARGER_BUS         3
#define WT88047_CHARGER_ADDR        0x14
#define WT88047_CHARGER_IRQ_GPIO    62
#define WT88047_TOUCH_BUS           4
#define WT88047_TOUCH_ADDR          0x38
#define WT88047_TOUCH_RESET_GPIO    12
#define WT88047_TOUCH_IRQ_GPIO      13

#define TYPE_MSM8916_KEYS "msm8916-keys"
OBJECT_DECLARE_SIMPLE_TYPE(Msm8916KeysState, MSM8916_KEYS)

enum {
    MSM8916_KEY_POWER,
    MSM8916_KEY_VOLUME_DOWN,
    MSM8916_KEY_VOLUME_UP,
    MSM8916_KEY_MENU,           /* The last three are on the touch panel */
    MSM8916_KEY_HOME,
    MSM8916_KEY_BACK,
    MSM8916_NUM_KEYS
};

struct Msm8916KeysState {
    SysBusDevice parent_obj;

    qemu_irq out[MSM8916_NUM_KEYS];
};

static void msm8916_keys_event(DeviceState *dev, QemuConsole *src,
                              QemuInputEvent *evt)
{
    Msm8916KeysState *s = MSM8916_KEYS(dev);

    switch (evt->key.key) {
    case KEY_POWER:
        qemu_set_irq(s->out[MSM8916_KEY_POWER], evt->key.down);
        break;
    case KEY_VOLUMEDOWN:
        qemu_set_irq(s->out[MSM8916_KEY_VOLUME_DOWN], evt->key.down);
        break;
    case KEY_VOLUMEUP:
        /* The switch either grounds the pad or leaves it to the pull-up */
        qemu_set_irq(s->out[MSM8916_KEY_VOLUME_UP], evt->key.down ? 0 : -1);
        break;
    case KEY_MENU:
        qemu_set_irq(s->out[MSM8916_KEY_MENU], evt->key.down);
        break;
    case KEY_HOMEPAGE:
        qemu_set_irq(s->out[MSM8916_KEY_HOME], evt->key.down);
        break;
    case KEY_BACK:
        qemu_set_irq(s->out[MSM8916_KEY_BACK], evt->key.down);
        break;
    }
}

static const QemuInputHandler msm8916_keys_handler = {
    .name = "MSM8916 board buttons",
    .mask = INPUT_EVENT_MASK_KEY,
    .event = msm8916_keys_event,
};

static void msm8916_keys_init(Object *obj)
{
    qdev_init_gpio_out(DEVICE(obj), MSM8916_KEYS(obj)->out, MSM8916_NUM_KEYS);
}

static void msm8916_keys_realize(DeviceState *dev, Error **errp)
{
    /* The handler lives as long as the machine */
    (void)!qemu_input_handler_register(dev, &msm8916_keys_handler);
}

static void msm8916_keys_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "MSM8916 board buttons";
    dc->realize = msm8916_keys_realize;
    /* Reason: wired up by the board */
    dc->user_creatable = false;
}

static const TypeInfo msm8916_board_types[] = {
    {
        .name = TYPE_MSM8916_KEYS,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Msm8916KeysState),
        .instance_init = msm8916_keys_init,
        .class_init = msm8916_keys_class_init,
    },
};

DEFINE_TYPES(msm8916_board_types)

static void msm8916_create_keys(Msm8916State *s)
{
    DeviceState *keys = sysbus_create_simple(TYPE_MSM8916_KEYS, -1, NULL);
    DeviceState *pmic = DEVICE(&s->pmic);

    qdev_connect_gpio_out(keys, MSM8916_KEY_POWER,
                          qdev_get_gpio_in_named(pmic, PM8916_PWRKEY, 0));
    qdev_connect_gpio_out(keys, MSM8916_KEY_VOLUME_DOWN,
                          qdev_get_gpio_in_named(pmic, PM8916_RESIN, 0));
    qdev_connect_gpio_out(keys, MSM8916_KEY_VOLUME_UP,
                          qdev_get_gpio_in(DEVICE(&s->tlmm),
                                           MSM8916_VOLUME_UP_GPIO));
}

/*
 * An eMMC has two boot partitions and one for replay protected data (RPMB)
 * besides the user area. QEMU keeps them in front of it in the same image.
 * Images without them work too: look where the partition table is.
 */
#define EMMC_BOOT_SIZE      (4 * MiB)
#define EMMC_RPMB_SIZE      (4 * MiB)

static bool msm8916_emmc_has_hw_partitions(BlockBackend *blk)
{
    char magic[8] = "";

    return blk_pread(blk, 2 * EMMC_BOOT_SIZE + EMMC_RPMB_SIZE + 512,
                     sizeof(magic), magic, 0) >= 0 &&
           !memcmp(magic, "EFI PART", sizeof(magic));
}

/* The first "-drive if=sd" is the eMMC, the second is the SD card slot */
static void msm8916_attach_storage(Msm8916State *s)
{
    for (int i = 0; i < MSM8916_NUM_SDHCS; i++) {
        DriveInfo *di = drive_get(IF_SD, 0, i);
        DeviceState *card;

        if (!di) {
            continue;
        }
        card = qdev_new(i == 0 ? TYPE_EMMC : TYPE_SD_CARD);
        qdev_prop_set_drive_err(card, "drive", blk_by_legacy_dinfo(di),
                                &error_fatal);
        if (i == 0 &&
            msm8916_emmc_has_hw_partitions(blk_by_legacy_dinfo(di))) {
            qdev_prop_set_uint64(card, "boot-partition-size", EMMC_BOOT_SIZE);
            qdev_prop_set_uint64(card, "rpmb-partition-size", EMMC_RPMB_SIZE);
        }
        qdev_realize_and_unref(card, BUS(&s->sdhc[i].sdhci.sdbus),
                               &error_fatal);
    }
}

static struct arm_boot_info msm8916_binfo = {
    .loader_start = MSM8916_RAM_BASE,
    .board_id = -1,
    /* Stands in for the PSCI service that TZ provides on hardware */
    .psci_conduit = QEMU_PSCI_CONDUIT_SMC,
};

static Msm8916State *msm8916_board_init(MachineState *machine,
                                        const char *panel_type,
                                        uint32_t board_id_uv)
{
    Msm8916State *s;

    if (machine->ram_size > MSM8916_RAM_SIZE_MAX) {
        error_report("RAM size above the maximum of 2 GiB");
        exit(1);
    }

    s = MSM8916(object_new(TYPE_MSM8916));
    object_property_add_child(OBJECT(machine), "soc", OBJECT(s));
    for (int i = 0; i < MSM8916_NUM_UARTS; i++) {
        int uart = (MSM8916_CONSOLE_UART + i) % MSM8916_NUM_UARTS;

        qdev_prop_set_chr(DEVICE(&s->uart[uart]), "chardev", serial_hd(i));
    }
    if (panel_type) {
        DeviceState *panel = qdev_new(panel_type);

        object_property_add_child(OBJECT(machine), "panel", OBJECT(panel));
        qdev_realize_and_unref(panel, NULL, &error_fatal);
        object_property_set_link(OBJECT(&s->mdss), "panel", OBJECT(panel),
                                 &error_abort);
    }
    qdev_prop_set_uint32(DEVICE(&s->pmic), "board-id-microvolts", board_id_uv);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(s), &error_fatal);

    msm8916_create_keys(s);
    msm8916_attach_storage(s);

    memory_region_add_subregion(get_system_memory(), MSM8916_RAM_BASE,
                                machine->ram);

    msm8916_binfo.ram_size = machine->ram_size;
    if (!qtest_enabled()) {
        arm_load_kernel(&s->cpu[0], machine, &msm8916_binfo);
    }
    return s;
}

static void msm8916_board_class_init(MachineClass *mc)
{
    mc->min_cpus = 1;
    /* The Cortex-M3 of the RPM has small MPU regions */
    mc->minimum_page_bits = 10;
    mc->max_cpus = MSM8916_MAX_CPUS;
    mc->default_cpus = MSM8916_MAX_CPUS;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-a53");
    mc->default_ram_size = 1 * GiB;
    mc->default_ram_id = "msm8916.ram";
    mc->block_default_type = IF_SD;
    mc->no_floppy = 1;
    mc->no_cdrom = 1;
    mc->no_parallel = 1;
}

static void db410c_init(MachineState *machine)
{
    msm8916_board_init(machine, NULL, 0);
}

static void db410c_machine_init(MachineClass *mc)
{
    msm8916_board_class_init(mc);
    mc->desc = "96Boards DragonBoard 410c (Snapdragon 410, incomplete)";
    mc->init = db410c_init;
}

DEFINE_MACHINE_EXTENDED("dragonboard410c", MACHINE, MachineState,
                        db410c_machine_init, false, false, NULL)

/* From the phone's device tree */
#define WT88047_SENSOR_BUS          1
#define WT88047_MOTION_IRQ_GPIO     115
#define WT88047_LIGHT_IRQ_GPIO      113
#define WT88047_LED_BUS             5

/*
 * What surrounds the phone can be changed while it runs, with properties of
 * the machine. Two of them concern more than one chip.
 */
static const char *const wt88047_shared[] = {
    "usb-cable", "battery-microvolts",
};

static void wt88047_get_shared(Object *obj, Visitor *v, const char *name,
                               void *opaque, Error **errp)
{
    object_property_get(opaque, name, v, errp);
}

static void wt88047_set_shared(Object *obj, Visitor *v, const char *name,
                               void *opaque, Error **errp)
{
    QObject *value;

    if (!object_property_set(opaque, name, v, errp)) {
        return;
    }
    value = object_property_get_qobject(opaque, name, &error_abort);
    object_property_set_qobject(
        object_resolve_type_unambiguous(TYPE_PM8916, &error_abort), name,
        value, &error_abort);
    if (!strcmp(name, "usb-cable")) {
        object_property_set_qobject(
            object_resolve_type_unambiguous(TYPE_MSM_CI_UDC, &error_abort),
            name, value, &error_abort);
    }
    qobject_unref(value);
}

static void wt88047_add_properties(MachineState *machine, Object *charger,
                                   Object *motion, Object *compass,
                                   Object *light, Object *led)
{
    static const char *const motion_props[] = {
        "acceleration-x", "acceleration-y", "acceleration-z",
        "rotation-x", "rotation-y", "rotation-z",
    };
    static const char *const compass_props[] = {
        "magnetic-x", "magnetic-y", "magnetic-z",
    };
    Object *obj = OBJECT(machine);

    for (int i = 0; i < ARRAY_SIZE(wt88047_shared); i++) {
        object_property_add(obj, wt88047_shared[i], i ? "int32" : "bool",
                            i ? &int32_type_info : &bool_type_info,
                            wt88047_get_shared, wt88047_set_shared, NULL,
                            charger);
    }
    object_property_add_alias(obj, "wall-charger",
                              object_resolve_type_unambiguous(TYPE_MSM_CI_UDC,
                                                              &error_abort),
                              "wall-charger");
    object_property_add_alias(obj, "battery-percent", charger,
                              "battery-percent");
    object_property_add_alias(obj, "battery-temperature", charger,
                              "battery-temperature");
    object_property_add_alias(obj, "pmic-temperature",
                              object_resolve_type_unambiguous(TYPE_PM8916,
                                                              &error_abort),
                              "temperature");
    object_property_add_alias(obj, "cpu-temperature",
                              object_resolve_type_unambiguous(TYPE_MSM8916_REGS,
                                                              &error_abort),
                              "temperature");
    for (int i = 0; i < ARRAY_SIZE(motion_props); i++) {
        object_property_add_alias(obj, motion_props[i], motion,
                                  motion_props[i]);
    }
    for (int i = 0; i < ARRAY_SIZE(compass_props); i++) {
        object_property_add_alias(obj, compass_props[i], compass,
                                  compass_props[i]);
    }
    object_property_add_alias(obj, "light", light, "light");
    object_property_add_alias(obj, "proximity", light, "proximity");
    object_property_add_alias(obj, "led-color", led, "color");
}

static bool wt88047_gpu_busy(void *opaque)
{
    MsmA3xxState *gpu = opaque;

    return gpu->kicked || gpu->busy;
}

static void wt88047_create_idle_skipper(MachineState *machine)
{
    DeviceState *dev = qdev_new(TYPE_IDLE_SKIPPER);
    IdleSkipperState *skipper = IDLE_SKIPPER(dev);

    skipper->busy = wt88047_gpu_busy;
    skipper->busy_opaque = object_resolve_type_unambiguous(TYPE_MSM_A3XX,
                                                           &error_abort);
    object_property_add_child(OBJECT(machine), "idle-skipper", OBJECT(dev));
    qdev_realize_and_unref(dev, NULL, &error_fatal);
    object_property_add_alias(OBJECT(machine), "skip-idle-seconds",
                              OBJECT(dev), "seconds");
}

static void wt88047_init(MachineState *machine)
{
    /* The original bootloader takes 480 to 758 mV as board "S88047A1" */
    Msm8916State *s = msm8916_board_init(machine, TYPE_NT35521, 620000);
    DeviceState *tlmm = DEVICE(&s->tlmm);
    DeviceState *touch, *charger, *motion, *light;
    I2CSlave *compass, *led;
    Object *keys = object_resolve_type_unambiguous(TYPE_MSM8916_KEYS,
                                                   &error_abort);

    charger = DEVICE(i2c_slave_create_simple(s->i2c[WT88047_CHARGER_BUS].bus,
                                             TYPE_SMB1360,
                                             WT88047_CHARGER_ADDR));
    qdev_connect_gpio_out(charger, 0,
                          qdev_get_gpio_in(tlmm, WT88047_CHARGER_IRQ_GPIO));
    touch = DEVICE(i2c_slave_create_simple(s->i2c[WT88047_TOUCH_BUS].bus,
                                           TYPE_FT6436, WT88047_TOUCH_ADDR));
    qdev_connect_gpio_out(touch, 0,
                          qdev_get_gpio_in(tlmm, WT88047_TOUCH_IRQ_GPIO));
    qdev_connect_gpio_out(tlmm, WT88047_TOUCH_RESET_GPIO,
                          qdev_get_gpio_in(touch, 0));
    for (int i = 0; i < FT6436_NUM_KEYS; i++) {
        qdev_connect_gpio_out(DEVICE(keys), MSM8916_KEY_MENU + i,
                              qdev_get_gpio_in_named(touch, FT6436_KEY, i));
    }

    motion = DEVICE(i2c_slave_create_simple(s->i2c[WT88047_SENSOR_BUS].bus,
                                            TYPE_MPU6050, 0x68));
    qdev_connect_gpio_out(motion, 0,
                          qdev_get_gpio_in(tlmm, WT88047_MOTION_IRQ_GPIO));
    compass = i2c_slave_create_simple(s->i2c[WT88047_SENSOR_BUS].bus,
                                      TYPE_AK09911, 0x0c);
    light = DEVICE(i2c_slave_create_simple(s->i2c[WT88047_SENSOR_BUS].bus,
                                           TYPE_LTR559, 0x23));
    qdev_connect_gpio_out(light, 0,
                          qdev_get_gpio_in(tlmm, WT88047_LIGHT_IRQ_GPIO));
    led = i2c_slave_create_simple(s->i2c[WT88047_LED_BUS].bus, TYPE_AW2013,
                                  0x45);
    wt88047_add_properties(machine, OBJECT(charger), OBJECT(motion),
                           OBJECT(compass), OBJECT(light), OBJECT(led));
    wt88047_create_idle_skipper(machine);
}

static void wt88047_machine_init(MachineClass *mc)
{
    msm8916_board_class_init(mc);
    /* What the original SBL1 finds; the phone was also sold with 1 GiB */
    mc->default_ram_size = 2 * GiB;
    mc->desc = "Xiaomi Redmi 2 (Wingtech WT88047, Snapdragon 410, incomplete)";
    mc->init = wt88047_init;
}

DEFINE_MACHINE_EXTENDED("wt88047", MACHINE, MachineState,
                        wt88047_machine_init, false, false, NULL)

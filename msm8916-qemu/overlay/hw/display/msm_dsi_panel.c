/*
 * Display panels on a Qualcomm DSI link
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Only commands with a visible effect or an answer are modelled. The panel
 * identification matches what the Redmi 2's original bootloader expects.
 */

#include "qemu/osdep.h"
#include "hw/display/msm_dsi_panel.h"
#include "migration/vmstate.h"
#include "qemu/module.h"

#define DCS_ENTER_SLEEP     0x10
#define DCS_EXIT_SLEEP      0x11
#define DCS_DISPLAY_OFF     0x28
#define DCS_DISPLAY_ON      0x29
#define DCS_GET_POWER_MODE  0x0a

bool msm_dsi_panel_visible(MsmDsiPanelState *s)
{
    return s && s->awake && s->display_on;
}

void msm_dsi_panel_write(MsmDsiPanelState *s, const uint8_t *data,
                         unsigned len)
{
    if (!len) {
        return;
    }
    switch (data[0]) {
    case DCS_ENTER_SLEEP:
        s->awake = false;
        break;
    case DCS_EXIT_SLEEP:
        s->awake = true;
        break;
    case DCS_DISPLAY_OFF:
        s->display_on = false;
        break;
    case DCS_DISPLAY_ON:
        s->display_on = true;
        break;
    }
    MSM_DSI_PANEL_GET_CLASS(s)->write(s, data, len);
}

static void msm_dsi_panel_reset(DeviceState *dev)
{
    MsmDsiPanelState *s = MSM_DSI_PANEL(dev);

    s->awake = false;
    s->display_on = false;
}

static void msm_dsi_panel_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    device_class_set_legacy_reset(dc, msm_dsi_panel_reset);
    /* Reason: wired up by the board */
    dc->user_creatable = false;
}

/* Novatek NT35521 driver chip, 720x1280 AUO glass */
OBJECT_DECLARE_SIMPLE_TYPE(Nt35521State, NT35521)

struct Nt35521State {
    MsmDsiPanelState parent_obj;

    /* Manufacturer commands are banked; -1 while they are locked */
    int32_t page;
};

static void nt35521_write(MsmDsiPanelState *panel, const uint8_t *data,
                          unsigned len)
{
    static const uint8_t unlock[] = { 0xf0, 0x55, 0xaa, 0x52, 0x08 };
    Nt35521State *s = NT35521(panel);

    if (data[0] == 0xf0) {
        s->page = len > sizeof(unlock) &&
                  !memcmp(data, unlock, sizeof(unlock)) ?
                  data[sizeof(unlock)] : -1;
    }
}

static unsigned nt35521_read(MsmDsiPanelState *panel, uint8_t cmd,
                             uint8_t *data, unsigned max)
{
    Nt35521State *s = NT35521(panel);

    if (cmd == DCS_GET_POWER_MODE) {
        data[0] = 0x80 | panel->awake << 4 | 1 << 3 | panel->display_on << 2;
        return 1;
    }
    if (cmd == 0xc5 && s->page == 1 && max >= 2) {
        /* Chip identification */
        data[0] = 0x55;
        data[1] = 0x21;
        return 2;
    }
    data[0] = 0;
    return 1;
}

static void nt35521_reset(DeviceState *dev)
{
    msm_dsi_panel_reset(dev);
    NT35521(dev)->page = -1;
}

static const VMStateDescription vmstate_nt35521 = {
    .name = TYPE_NT35521,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(parent_obj.awake, Nt35521State),
        VMSTATE_BOOL(parent_obj.display_on, Nt35521State),
        VMSTATE_INT32(page, Nt35521State),
        VMSTATE_END_OF_LIST()
    }
};

static void nt35521_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    MsmDsiPanelClass *pc = MSM_DSI_PANEL_CLASS(klass);

    dc->desc = "Novatek NT35521 720x1280 DSI panel";
    dc->vmsd = &vmstate_nt35521;
    device_class_set_legacy_reset(dc, nt35521_reset);
    pc->write = nt35521_write;
    pc->read = nt35521_read;
}

/* Himax HX83112A driver chip, 1080x2340 AUO glass; hx83112a.c has its touch */
static void hx83112a_write(MsmDsiPanelState *panel, const uint8_t *data,
                           unsigned len)
{
}

static unsigned hx83112a_read(MsmDsiPanelState *panel, uint8_t cmd,
                              uint8_t *data, unsigned max)
{
    data[0] = cmd != DCS_GET_POWER_MODE ? 0 :
              0x80 | panel->awake << 4 | 1 << 3 | panel->display_on << 2;
    return 1;
}

static const VMStateDescription vmstate_hx83112a = {
    .name = TYPE_HX83112A_PANEL,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(awake, MsmDsiPanelState),
        VMSTATE_BOOL(display_on, MsmDsiPanelState),
        VMSTATE_END_OF_LIST()
    }
};

static void hx83112a_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    MsmDsiPanelClass *pc = MSM_DSI_PANEL_CLASS(klass);

    dc->desc = "Himax HX83112A 1080x2340 DSI panel";
    dc->vmsd = &vmstate_hx83112a;
    pc->write = hx83112a_write;
    pc->read = hx83112a_read;
}

static const TypeInfo msm_dsi_panel_types[] = {
    {
        .name = TYPE_MSM_DSI_PANEL,
        .parent = TYPE_DEVICE,
        .instance_size = sizeof(MsmDsiPanelState),
        .class_size = sizeof(MsmDsiPanelClass),
        .class_init = msm_dsi_panel_class_init,
        .abstract = true,
    },
    {
        .name = TYPE_NT35521,
        .parent = TYPE_MSM_DSI_PANEL,
        .instance_size = sizeof(Nt35521State),
        .class_init = nt35521_class_init,
    },
    {
        .name = TYPE_HX83112A_PANEL,
        .parent = TYPE_MSM_DSI_PANEL,
        .class_init = hx83112a_class_init,
    },
};

DEFINE_TYPES(msm_dsi_panel_types)

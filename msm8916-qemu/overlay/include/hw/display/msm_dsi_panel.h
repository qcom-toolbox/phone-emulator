/*
 * Display panels on a Qualcomm DSI link
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_DISPLAY_MSM_DSI_PANEL_H
#define HW_DISPLAY_MSM_DSI_PANEL_H

#include "hw/core/qdev.h"
#include "qom/object.h"

#define TYPE_MSM_DSI_PANEL "msm-dsi-panel"
OBJECT_DECLARE_TYPE(MsmDsiPanelState, MsmDsiPanelClass, MSM_DSI_PANEL)

#define TYPE_NT35521 "nt35521"
#define TYPE_HX83112A_PANEL "hx83112a-panel"

struct MsmDsiPanelState {
    DeviceState parent_obj;

    bool awake;
    bool display_on;
};

struct MsmDsiPanelClass {
    DeviceClass parent_class;

    /* A DCS or generic write; data[0] is the command */
    void (*write)(MsmDsiPanelState *s, const uint8_t *data, unsigned len);
    /* Returns how many bytes the panel answers with, at most max */
    unsigned (*read)(MsmDsiPanelState *s, uint8_t cmd, uint8_t *data,
                     unsigned max);
};

/* What the glass shows; a missing panel shows nothing */
bool msm_dsi_panel_visible(MsmDsiPanelState *s);
void msm_dsi_panel_write(MsmDsiPanelState *s, const uint8_t *data,
                         unsigned len);

#endif

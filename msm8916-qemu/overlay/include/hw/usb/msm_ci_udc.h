/*
 * Qualcomm MSM USB controller (ChipIdea core), device mode, exported by USB/IP
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_USB_MSM_CI_UDC_H
#define HW_USB_MSM_CI_UDC_H

#include "chardev/char-fe.h"
#include "hw/core/sysbus.h"
#include "qemu/queue.h"
#include "qom/object.h"

#define TYPE_MSM_CI_UDC "msm-ci-udc"
OBJECT_DECLARE_SIMPLE_TYPE(MsmCiUdcState, MSM_CI_UDC)

#define MSM_CI_UDC_MMIO_SIZE    0x400
#define MSM_CI_UDC_NUM_EPS      16

typedef struct UsbipUrb UsbipUrb;

/* One direction of one endpoint; index is number * 2 + is_in */
typedef struct MsmCiPipe {
    QTAILQ_HEAD(, UsbipUrb) urbs;
    bool primed;
    uint32_t td;            /* Address of the active transfer descriptor */
    uint32_t td_done;       /* Bytes it has moved so far */
} MsmCiPipe;

struct MsmCiUdcState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    qemu_irq irq;
    CharFrontend chr;
    QEMUTimer *bus_timer;

    uint32_t regs[MSM_CI_UDC_MMIO_SIZE / 4];
    uint8_t ulpi[256];
    MsmCiPipe pipe[MSM_CI_UDC_NUM_EPS * 2];

    /* USB/IP server */
    GByteArray *rx;
    int bus_state;
    int ctrl_stage;
    int enum_step;
    uint32_t pending_op;
    int32_t cable;              /* Whether it is plugged in */
    int32_t wall_charger;       /* What is at its other end */
    bool client;
    bool imported;
    bool saved_imported;
    bool pumping;
    size_t queued_bytes;
    uint8_t dev_desc[18];
    uint8_t cfg_desc[1024];
    uint32_t cfg_len;
};

#endif

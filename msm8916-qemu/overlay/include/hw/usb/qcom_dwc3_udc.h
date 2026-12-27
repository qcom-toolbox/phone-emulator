/*
 * Synopsys DWC3 USB controller, device mode, exported by USB/IP
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_USB_QCOM_DWC3_UDC_H
#define HW_USB_QCOM_DWC3_UDC_H

#include "hw/core/sysbus.h"
#include "hw/usb/usbip_export.h"
#include "qom/object.h"

#define TYPE_QCOM_DWC3_UDC "qcom-dwc3-udc"
OBJECT_DECLARE_SIMPLE_TYPE(QcomDwc3State, QCOM_DWC3_UDC)

#define QCOM_DWC3_MMIO_SIZE     0xd000
/* The registers that are not of the host half start here */
#define QCOM_DWC3_GLOBALS       0xc000

/* A physical endpoint: one direction; the index is number * 2 + is_in */
typedef struct QcomDwc3Endpoint {
    bool active;                /* A transfer is started */
    bool stalled;
    bool told_not_ready;
    uint32_t maxpkt;
    uint32_t events;            /* Those that the guest wants */
    uint64_t trb;               /* Address of the current descriptor */
    uint32_t trb_done;          /* Bytes it has moved so far */
} QcomDwc3Endpoint;

struct QcomDwc3State {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    MemoryRegion *dma;
    AddressSpace dma_as;
    qemu_irq irq;
    qemu_irq cable_out;         /* To the chip that sees its power */
    UsbipExport usb;
    QEMUTimer *bus_timer;

    uint32_t regs[(QCOM_DWC3_MMIO_SIZE - QCOM_DWC3_GLOBALS) / 4];
    QcomDwc3Endpoint ep[USBIP_NUM_EPS * 2];
    uint32_t event_pos;         /* Where the next event goes */
    int bus_state;
    int32_t cable;              /* Whether it is plugged in */
    bool saved_imported;
};

#endif

/*
 * USB/IP server for USB controllers in device mode
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_USB_USBIP_EXPORT_H
#define HW_USB_USBIP_EXPORT_H

#include "chardev/char-fe.h"
#include "qemu/queue.h"

#define USBIP_NUM_EPS           16

/* Errors on the wire are Linux numbers, whatever the build host is */
#define USBIP_EPIPE             (-32)
#define USBIP_EOVERFLOW         (-75)
#define USBIP_ECONNRESET        (-104)

/* Stages of a control transfer */
enum {
    CTRL_IDLE,
    CTRL_DATA_IN,
    CTRL_DATA_OUT,
    CTRL_STATUS_IN,
    CTRL_STATUS_OUT,
};

/* One transfer that the host wants */
typedef struct UsbipUrb {
    QTAILQ_ENTRY(UsbipUrb) next;
    int pipe;
    bool internal;
    bool in;
    bool zero_packet;       /* OUT: a zero-length packet must still follow */
    uint32_t seqnum;
    uint32_t len;
    uint32_t done;
    uint8_t setup[8];
    uint8_t *data;
} UsbipUrb;

/* What the controller does for the server */
typedef struct UsbipExportOps {
    const char *name;
    /* The guest is on the bus and the cable is plugged in */
    bool (*connected)(void *opaque);
    /* Reset the bus, and call usbip_export_enumerate() when it is over */
    void (*bus_reset)(void *opaque);
    /* Move data of the queued transfers; false if nothing could be done */
    bool (*step)(void *opaque);
    /* The host is gone, or a new one is there that has done nothing yet */
    void (*host_gone)(void *opaque, bool was_imported);
} UsbipExportOps;

typedef struct UsbipExport {
    CharFrontend chr;
    const UsbipExportOps *ops;
    void *opaque;

    /*
     * One queue for each direction of each endpoint; the index is
     * number * 2 + is_in. Control transfers are all in the first one.
     */
    QTAILQ_HEAD(, UsbipUrb) urbs[USBIP_NUM_EPS * 2];
    int ctrl_stage;             /* Of the first control transfer */

    GByteArray *rx;
    int enum_step;
    uint32_t pending_op;
    bool client;
    bool imported;
    bool pumping;
    size_t queued_bytes;
    uint8_t dev_desc[18];
    uint8_t cfg_desc[1024];
    uint32_t cfg_len;
} UsbipExport;

void usbip_export_init(UsbipExport *u, const UsbipExportOps *ops,
                       void *opaque);
void usbip_export_realize(UsbipExport *u);
void usbip_export_finalize(UsbipExport *u);

/* Move data until nothing is left to do */
void usbip_export_pump(UsbipExport *u);
/* The bus is ready: ask the guest for its descriptors */
void usbip_export_enumerate(UsbipExport *u);
void usbip_export_complete(UsbipExport *u, UsbipUrb *urb, int status);
void usbip_export_drop_urbs(UsbipExport *u);
/* The guest left the bus: to the host this looks like an unplugged cable */
void usbip_export_detach(UsbipExport *u);
/* After loading a state, in which a host was there or not */
void usbip_export_loaded(UsbipExport *u, bool imported);

#endif

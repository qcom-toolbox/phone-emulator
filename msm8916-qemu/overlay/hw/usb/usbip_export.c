/*
 * USB/IP server for USB controllers in device mode
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The guest is the USB device. Instead of a cable there is a USB/IP server on
 * a character device, so that the "vhci-hcd" driver of a Linux host can plug
 * the emulated phone in. This file has the network protocol and the queues of
 * what the host wants; the controller moves the data.
 *
 * Isochronous transfers are not modelled.
 *
 * Protocol from the Linux document Documentation/usb/usbip_protocol.rst.
 */

#include "qemu/osdep.h"
#include "hw/usb/usbip_export.h"
#include "qemu/bswap.h"
#include "qemu/cutils.h"
#include "qemu/log.h"

/* USB/IP */
#define USBIP_VERSION           0x0111
#define OP_REQ_IMPORT           0x8003
#define OP_REP_IMPORT           0x0003
#define OP_REQ_DEVLIST          0x8005
#define OP_REP_DEVLIST          0x0005
#define OP_HEADER_SIZE          8
#define OP_BUSID_SIZE           32
#define USBIP_BUSID             "1-1"
#define USBIP_DEVID             (1 << 16 | 2)
#define USBIP_SPEED_HIGH        3
#define USBIP_CMD_SUBMIT        1
#define USBIP_CMD_UNLINK        2
#define USBIP_RET_SUBMIT        3
#define USBIP_RET_UNLINK        4
#define USBIP_HEADER_SIZE       48
#define URB_ZERO_PACKET         0x40
#define USBIP_MAX_URB           (16 * 1024 * 1024)
#define USBIP_MAX_QUEUED        (4 * 1024 * 1024)

/* The exporter has to know the descriptors before the host asks for them */
enum {
    ENUM_NONE,
    ENUM_DEVICE,
    ENUM_ADDRESS,
    ENUM_CONFIG_HEADER,
    ENUM_CONFIG,
    ENUM_DONE,
};

static void usbip_enum_done(UsbipExport *u, UsbipUrb *urb, int status);

static void usbip_send(UsbipExport *u, const void *buf, size_t len)
{
    qemu_chr_fe_write_all(&u->chr, buf, len);
}

static void usbip_reply(UsbipExport *u, uint32_t command, uint32_t seqnum,
                        int32_t status, const uint8_t *data, uint32_t actual)
{
    uint8_t hdr[USBIP_HEADER_SIZE] = { };
    g_autoptr(GByteArray) out = g_byte_array_new();

    stl_be_p(hdr, command);
    stl_be_p(hdr + 4, seqnum);
    stl_be_p(hdr + 20, status);
    stl_be_p(hdr + 24, actual);
    g_byte_array_append(out, hdr, sizeof(hdr));
    if (data) {
        g_byte_array_append(out, data, actual);
    }
    usbip_send(u, out->data, out->len);
}

static void urb_free(UsbipExport *u, UsbipUrb *urb)
{
    QTAILQ_REMOVE(&u->urbs[urb->pipe], urb, next);
    u->queued_bytes -= urb->len;
    g_free(urb->data);
    g_free(urb);
}

void usbip_export_complete(UsbipExport *u, UsbipUrb *urb, int status)
{
    if (urb->internal) {
        usbip_enum_done(u, urb, status);
    } else {
        usbip_reply(u, USBIP_RET_SUBMIT, urb->seqnum, status,
                    urb->in ? urb->data : NULL, urb->done);
    }
    urb_free(u, urb);
}

void usbip_export_drop_urbs(UsbipExport *u)
{
    for (int p = 0; p < ARRAY_SIZE(u->urbs); p++) {
        UsbipUrb *urb, *tmp;

        QTAILQ_FOREACH_SAFE(urb, &u->urbs[p], next, tmp) {
            urb_free(u, urb);
        }
    }
    u->ctrl_stage = CTRL_IDLE;
}

void usbip_export_pump(UsbipExport *u)
{
    if (u->pumping) {
        return;
    }
    u->pumping = true;
    while (u->ops->step(u->opaque)) {
        /* Go on */
    }
    u->pumping = false;
    if (u->client) {
        qemu_chr_fe_accept_input(&u->chr);
    }
}

static void usbip_control_internal(UsbipExport *u, uint8_t type,
                                 uint8_t request, uint16_t value, uint16_t len)
{
    UsbipUrb *urb = g_new0(UsbipUrb, 1);

    urb->internal = true;
    urb->pipe = 0;
    urb->in = type & 0x80;
    urb->len = len;
    urb->data = g_malloc0(len);
    urb->setup[0] = type;
    urb->setup[1] = request;
    stw_le_p(urb->setup + 2, value);
    stw_le_p(urb->setup + 6, len);
    u->queued_bytes += len;
    QTAILQ_INSERT_TAIL(&u->urbs[0], urb, next);
}

static void usbip_enum_request(UsbipExport *u)
{
    switch (u->enum_step) {
    case ENUM_DEVICE:
        usbip_control_internal(u, 0x80, 6, 0x0100, sizeof(u->dev_desc));
        break;
    case ENUM_ADDRESS:
        usbip_control_internal(u, 0x00, 5, USBIP_DEVID & 0x7f, 0);
        break;
    case ENUM_CONFIG_HEADER:
        usbip_control_internal(u, 0x80, 6, 0x0200, 9);
        break;
    case ENUM_CONFIG:
        usbip_control_internal(u, 0x80, 6, 0x0200, u->cfg_len);
        break;
    }
}

void usbip_export_enumerate(UsbipExport *u)
{
    u->enum_step = ENUM_DEVICE;
    usbip_enum_request(u);
    usbip_export_pump(u);
}

static void usbip_op_header(uint8_t *hdr, uint16_t code, uint32_t status)
{
    stw_be_p(hdr, USBIP_VERSION);
    stw_be_p(hdr + 2, code);
    stl_be_p(hdr + 4, status);
}

static void usbip_append_device(UsbipExport *u, GByteArray *out)
{
    uint8_t dev[312] = { };

    pstrcpy((char *)dev, 256, "/sys/devices/qemu/");
    pstrcat((char *)dev, 256, u->ops->name);
    pstrcpy((char *)dev + 256, OP_BUSID_SIZE, USBIP_BUSID);
    stl_be_p(dev + 288, USBIP_DEVID >> 16);
    stl_be_p(dev + 292, USBIP_DEVID & 0xffff);
    stl_be_p(dev + 296, USBIP_SPEED_HIGH);
    stw_be_p(dev + 300, lduw_le_p(u->dev_desc + 8));
    stw_be_p(dev + 302, lduw_le_p(u->dev_desc + 10));
    stw_be_p(dev + 304, lduw_le_p(u->dev_desc + 12));
    memcpy(dev + 306, u->dev_desc + 4, 3);
    dev[309] = 0;                       /* Not configured yet */
    dev[310] = u->dev_desc[17];
    dev[311] = u->cfg_desc[4];
    g_byte_array_append(out, dev, sizeof(dev));
}

/* Answer the request that was waiting for the descriptors */
static void usbip_finish_op(UsbipExport *u, bool ok)
{
    g_autoptr(GByteArray) out = g_byte_array_new();
    uint8_t hdr[OP_HEADER_SIZE];

    if (u->pending_op == OP_REQ_IMPORT) {
        usbip_op_header(hdr, OP_REP_IMPORT, ok ? 0 : 1);
        g_byte_array_append(out, hdr, sizeof(hdr));
        if (ok) {
            usbip_append_device(u, out);
            u->imported = true;
        }
    } else {
        uint8_t count[4] = { 0, 0, 0, ok };

        usbip_op_header(hdr, OP_REP_DEVLIST, 0);
        g_byte_array_append(out, hdr, sizeof(hdr));
        g_byte_array_append(out, count, sizeof(count));
        if (ok) {
            unsigned listed = 0;

            usbip_append_device(u, out);
            for (uint32_t i = 0; i + 9 <= u->cfg_len && u->cfg_desc[i];
                 i += u->cfg_desc[i]) {
                if (u->cfg_desc[i + 1] == 4 && u->cfg_desc[i + 3] == 0 &&
                    listed < u->cfg_desc[4]) {
                    uint8_t intf[4] = { };

                    memcpy(intf, &u->cfg_desc[i + 5], 3);
                    g_byte_array_append(out, intf, sizeof(intf));
                    listed++;
                }
            }
        }
    }
    u->pending_op = 0;
    usbip_send(u, out->data, out->len);
}

static void usbip_enum_done(UsbipExport *u, UsbipUrb *urb, int status)
{
    bool ok = !status && urb->done == urb->len;

    switch (u->enum_step) {
    case ENUM_DEVICE:
        if (ok) {
            memcpy(u->dev_desc, urb->data, sizeof(u->dev_desc));
        }
        break;
    case ENUM_CONFIG_HEADER:
        if (ok) {
            u->cfg_len = MIN(lduw_le_p(urb->data + 2), sizeof(u->cfg_desc));
            ok = u->cfg_len >= 9;
        }
        break;
    case ENUM_CONFIG:
        if (ok) {
            memcpy(u->cfg_desc, urb->data, u->cfg_len);
        }
        break;
    }
    u->enum_step = ok ? u->enum_step + 1 : ENUM_NONE;
    if (!ok) {
        qemu_log_mask(LOG_GUEST_ERROR, "%s: guest failed enumeration\n",
                      u->ops->name);
    }
    if (!ok || u->enum_step == ENUM_DONE) {
        if (u->pending_op) {
            usbip_finish_op(u, ok);
        }
    } else {
        usbip_enum_request(u);
    }
}

static void usbip_start_op(UsbipExport *u, uint16_t code)
{
    u->pending_op = code;
    if (!u->ops->connected(u->opaque)) {
        usbip_finish_op(u, false);
    } else {
        u->ops->bus_reset(u->opaque);
    }
}

static void usbip_unlink(UsbipExport *u, uint32_t seqnum, uint32_t target)
{
    for (int p = 0; p < ARRAY_SIZE(u->urbs); p++) {
        UsbipUrb *urb;

        QTAILQ_FOREACH(urb, &u->urbs[p], next) {
            if (!urb->internal && urb->seqnum == target) {
                if (p == 0 && urb == QTAILQ_FIRST(&u->urbs[0])) {
                    u->ctrl_stage = CTRL_IDLE;
                }
                urb_free(u, urb);
                usbip_reply(u, USBIP_RET_UNLINK, seqnum, USBIP_ECONNRESET,
                            NULL, 0);
                return;
            }
        }
    }
    usbip_reply(u, USBIP_RET_UNLINK, seqnum, 0, NULL, 0);
}

/* Handle one message from the start of the buffer. Returns its size or 0. */
static size_t usbip_parse(UsbipExport *u, const uint8_t *buf, size_t avail)
{
    if (u->pending_op) {
        return 0;
    }
    if (!u->imported) {
        uint16_t code;

        if (avail < OP_HEADER_SIZE) {
            return 0;
        }
        code = lduw_be_p(buf + 2);
        if (code == OP_REQ_DEVLIST) {
            usbip_start_op(u, code);
            return OP_HEADER_SIZE;
        }
        if (code != OP_REQ_IMPORT) {
            qemu_log_mask(LOG_GUEST_ERROR, "%s: bad USB/IP request 0x%04x\n",
                          u->ops->name, code);
            qemu_chr_fe_disconnect(&u->chr);
            return avail;
        }
        if (avail < OP_HEADER_SIZE + OP_BUSID_SIZE) {
            return 0;
        }
        usbip_start_op(u, code);
        return OP_HEADER_SIZE + OP_BUSID_SIZE;
    }

    if (avail < USBIP_HEADER_SIZE) {
        return 0;
    }
    if (ldl_be_p(buf) == USBIP_CMD_UNLINK) {
        usbip_unlink(u, ldl_be_p(buf + 4), ldl_be_p(buf + 20));
        return USBIP_HEADER_SIZE;
    }
    if (ldl_be_p(buf) == USBIP_CMD_SUBMIT) {
        bool in = ldl_be_p(buf + 12);
        uint32_t ep = ldl_be_p(buf + 16) & 0xf;
        uint32_t len = ldl_be_p(buf + 24);
        size_t total = USBIP_HEADER_SIZE + (in ? 0 : len);
        UsbipUrb *urb;

        if (len <= USBIP_MAX_URB) {
            if (avail < total) {
                return 0;
            }
            urb = g_new0(UsbipUrb, 1);
            urb->seqnum = ldl_be_p(buf + 4);
            urb->in = in;
            urb->pipe = ep ? ep * 2 + in : 0;
            urb->zero_packet = !in && len &&
                               (ldl_be_p(buf + 20) & URB_ZERO_PACKET);
            urb->len = len;
            urb->data = g_malloc0(len);
            memcpy(urb->setup, buf + 40, 8);
            if (!in) {
                memcpy(urb->data, buf + USBIP_HEADER_SIZE, len);
            }
            u->queued_bytes += len;
            QTAILQ_INSERT_TAIL(&u->urbs[urb->pipe], urb, next);
            return total;
        }
    }
    qemu_log_mask(LOG_GUEST_ERROR, "%s: bad USB/IP message\n",
                  u->ops->name);
    qemu_chr_fe_disconnect(&u->chr);
    return avail;
}

static int usbip_can_receive(void *opaque)
{
    UsbipExport *u = opaque;

    return u->queued_bytes > USBIP_MAX_QUEUED ? 0 : 64 * 1024;
}

static void usbip_receive(void *opaque, const uint8_t *buf, int size)
{
    UsbipExport *u = opaque;
    size_t used = 0, n;

    g_byte_array_append(u->rx, buf, size);
    while (u->client && used < u->rx->len &&
           (n = usbip_parse(u, u->rx->data + used, u->rx->len - used))) {
        used += n;
    }
    if (u->client && used) {
        g_byte_array_remove_range(u->rx, 0, MIN(used, u->rx->len));
    }
    usbip_export_pump(u);
}

static void usbip_event(void *opaque, QEMUChrEvent event)
{
    UsbipExport *u = opaque;
    bool imported = u->imported;

    if (event != CHR_EVENT_OPENED && event != CHR_EVENT_CLOSED) {
        return;
    }
    /* Either way the host is gone, or not there yet */
    usbip_export_drop_urbs(u);
    g_byte_array_set_size(u->rx, 0);
    u->client = event == CHR_EVENT_OPENED;
    u->pending_op = 0;
    u->enum_step = ENUM_NONE;
    u->imported = false;
    u->ops->host_gone(u->opaque, imported);
}

void usbip_export_detach(UsbipExport *u)
{
    if (u->client && (u->imported || u->pending_op)) {
        qemu_chr_fe_disconnect(&u->chr);
    }
}

void usbip_export_loaded(UsbipExport *u, bool imported)
{
    if (u->client) {
        /* Connected before loading: a new client starts from nothing */
        u->imported = false;
        qemu_chr_fe_disconnect(&u->chr);
    }
    u->imported = imported;
    usbip_event(u, CHR_EVENT_CLOSED);
}

void usbip_export_init(UsbipExport *u, const UsbipExportOps *ops, void *opaque)
{
    u->ops = ops;
    u->opaque = opaque;
    u->rx = g_byte_array_new();
    for (int p = 0; p < ARRAY_SIZE(u->urbs); p++) {
        QTAILQ_INIT(&u->urbs[p]);
    }
}

void usbip_export_realize(UsbipExport *u)
{
    qemu_chr_fe_set_handlers(&u->chr, usbip_can_receive, usbip_receive,
                             usbip_event, NULL, u, NULL, true);
}

void usbip_export_finalize(UsbipExport *u)
{
    usbip_export_drop_urbs(u);
    g_byte_array_unref(u->rx);
}

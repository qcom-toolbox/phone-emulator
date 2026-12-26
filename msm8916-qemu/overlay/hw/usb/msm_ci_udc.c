/*
 * Qualcomm MSM USB controller (ChipIdea core), device mode, exported by USB/IP
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The guest is the USB device. Instead of a cable there is a USB/IP server on
 * a character device, so that the "vhci-hcd" driver of a Linux host can plug
 * the emulated phone in:
 *
 *   -chardev socket,id=usb,host=127.0.0.1,port=3240,server=on,wait=off
 *   -global msm-ci-udc.chardev=usb
 *
 * Bus resets, control stages, packets sizes and transfer descriptors follow
 * the hardware. Host mode, isochronous transfers and suspend are not modelled.
 *
 * Register layout from Little Kernel (platform/msm_shared/hsusb.h) and the
 * mainline Linux driver (drivers/usb/chipidea). Protocol from the Linux
 * document Documentation/usb/usbip_protocol.rst.
 */

#include "qemu/osdep.h"
#include "hw/usb/msm_ci_udc.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/misc/live_property.h"
#include "migration/vmstate.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/cutils.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "system/dma.h"

#define USB_ID                  0x000
#define USB_HWDEVICE            0x00c
#define USB_CAPLENGTH           0x100
#define USB_DCIVERSION          0x120
#define USB_DCCPARAMS           0x124
#define USB_USBCMD              0x140
#define USB_USBSTS              0x144
#define USB_USBINTR             0x148
#define USB_FRINDEX             0x14c
#define USB_DEVICEADDR          0x154
#define USB_ENDPOINTLISTADDR    0x158
#define USB_ULPI_VIEWPORT       0x170
#define USB_PORTSC              0x184

/* Registers of the PHY, behind the viewport */
#define ULPI_FUNC_CTRL          0x04
#define ULPI_TERM_SELECT        BIT(2)
#define ULPI_DEBUG              0x15
/* Charger detection: bit 0 is a wall charger, bit 1 is data contact */
#define ULPI_CHG_DET_OUTPUT     0x87
#define ULPI_CHG_DET_OUT        BIT(0)
#define ULPI_CHG_DCD_OUT        BIT(1)
#define ULPI_LINE_STATE_DP      BIT(0)

#define USB_OTGSC               0x1a4
#define USB_USBMODE             0x1a8
#define USB_ENDPTSETUPSTAT      0x1ac
#define USB_ENDPTPRIME          0x1b0
#define USB_ENDPTFLUSH          0x1b4
#define USB_ENDPTSTAT           0x1b8
#define USB_ENDPTCOMPLETE       0x1bc
#define USB_ENDPTCTRL0          0x1c0

#define CMD_RUN                 BIT(0)
#define CMD_RESET               BIT(1)
#define CMD_SETUP_TRIPWIRE      BIT(13)

#define STS_UI                  BIT(0)
#define STS_PCI                 BIT(2)
#define STS_URI                 BIT(6)
#define STS_SLI                 BIT(8)

#define PORTSC_CCS              BIT(0)
#define PORTSC_PE               BIT(2)
#define PORTSC_HSP              BIT(9)
#define PORTSC_PSPD_HIGH        (2u << 26)
#define PORTSC_STATUS           (PORTSC_CCS | PORTSC_PE | PORTSC_HSP | \
                                 (3u << 26))

/* B device, and with a cable a valid session */
#define OTGSC_ID                BIT(8)
#define OTGSC_SESSION           (BIT(10) | BIT(11))

#define MODE_CM(mode)           extract32(mode, 0, 2)
#define MODE_CM_DEVICE          2

#define ULPI_RUN                BIT(30)
#define ULPI_WRITE              BIT(29)
#define ULPI_SYNC_NORMAL        BIT(27)

#define EPCTRL_RXS              BIT(0)
#define EPCTRL_TXS              BIT(16)

/* Queue head and transfer descriptor, both little-endian in guest memory */
#define QH_SIZE                 0x40
#define QH_CONFIG               0x00
#define QH_CURRENT              0x04
#define QH_NEXT                 0x08
#define QH_SETUP                0x28
#define QH_MAXPKT(cfg)          extract32(cfg, 16, 11)
#define TD_NEXT                 0x00
#define TD_TOKEN                0x04
#define TD_PAGE0                0x08
#define TD_TERMINATE            BIT(0)
#define TOKEN_ACTIVE            BIT(7)
#define TOKEN_IOC               BIT(15)
#define TOKEN_BYTES(token)      extract32(token, 16, 15)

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

/* Errors on the wire are Linux numbers, whatever the build host is */
#define USBIP_EPIPE             (-32)
#define USBIP_EOVERFLOW         (-75)
#define USBIP_ECONNRESET        (-104)

#define BUS_RESET_MS            10
#define BUS_RECOVERY_MS         10

enum {
    BUS_IDLE,
    BUS_RESETTING,
    BUS_RECOVERING,
    BUS_READY,
};

enum {
    CTRL_IDLE,
    CTRL_DATA_IN,
    CTRL_DATA_OUT,
    CTRL_STATUS_IN,
    CTRL_STATUS_OUT,
};

/* The exporter has to know the descriptors before the host asks for them */
enum {
    ENUM_NONE,
    ENUM_DEVICE,
    ENUM_ADDRESS,
    ENUM_CONFIG_HEADER,
    ENUM_CONFIG,
    ENUM_DONE,
};

struct UsbipUrb {
    QTAILQ_ENTRY(UsbipUrb) next;
    bool internal;
    bool in;
    bool zero_packet;       /* OUT: a zero-length packet must still follow */
    uint32_t seqnum;
    uint32_t len;
    uint32_t done;
    uint8_t setup[8];
    uint8_t *data;
};

static void udc_pump(MsmCiUdcState *s);
static void udc_enum_done(MsmCiUdcState *s, UsbipUrb *urb, int status);

static uint32_t *udc_reg(MsmCiUdcState *s, hwaddr addr)
{
    return &s->regs[addr / 4];
}

static void udc_update_irq(MsmCiUdcState *s)
{
    qemu_set_irq(s->irq, *udc_reg(s, USB_USBSTS) & *udc_reg(s, USB_USBINTR));
}

static void udc_raise(MsmCiUdcState *s, uint32_t sts)
{
    *udc_reg(s, USB_USBSTS) |= sts;
    udc_update_irq(s);
}

static bool udc_running(MsmCiUdcState *s)
{
    return (*udc_reg(s, USB_USBCMD) & CMD_RUN) &&
           MODE_CM(*udc_reg(s, USB_USBMODE)) == MODE_CM_DEVICE;
}

/* Bit of a pipe in ENDPTPRIME, ENDPTSTAT and ENDPTCOMPLETE */
static uint32_t udc_pipe_bit(int p)
{
    return BIT(p / 2 + (p & 1 ? 16 : 0));
}

static uint32_t udc_ldl(uint32_t addr)
{
    uint32_t val = 0;

    ldl_le_dma(&address_space_memory, addr, &val, MEMTXATTRS_UNSPECIFIED);
    return val;
}

static void udc_stl(uint32_t addr, uint32_t val)
{
    stl_le_dma(&address_space_memory, addr, val, MEMTXATTRS_UNSPECIFIED);
}

static uint32_t udc_qh(MsmCiUdcState *s, int p)
{
    return (*udc_reg(s, USB_ENDPOINTLISTADDR) & ~0x7ff) + p * QH_SIZE;
}

/* Copy to or from the buffer of a descriptor: five pages, any start offset */
static void udc_td_copy(uint32_t td, uint32_t offset, uint8_t *buf,
                        uint32_t len, bool to_guest)
{
    offset += udc_ldl(td + TD_PAGE0) & 0xfff;
    while (len) {
        uint32_t page = offset / 0x1000;
        uint32_t chunk = MIN(len, 0x1000 - offset % 0x1000);
        uint32_t addr;

        if (page > 4) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "%s: descriptor 0x%08x longer than its pages\n",
                          TYPE_MSM_CI_UDC, td);
            return;
        }
        addr = (udc_ldl(td + TD_PAGE0 + page * 4) & ~0xfff) + offset % 0x1000;
        dma_memory_rw(&address_space_memory, addr, buf, chunk,
                      to_guest ? DMA_DIRECTION_FROM_DEVICE
                               : DMA_DIRECTION_TO_DEVICE,
                      MEMTXATTRS_UNSPECIFIED);
        buf += chunk;
        offset += chunk;
        len -= chunk;
    }
}

/* Make the next active descriptor of a primed pipe current */
static bool udc_td_load(MsmCiUdcState *s, int p, uint32_t next)
{
    MsmCiPipe *pipe = &s->pipe[p];

    if ((next & TD_TERMINATE) ||
        !(udc_ldl((next & ~0x1f) + TD_TOKEN) & TOKEN_ACTIVE)) {
        pipe->primed = false;
        return false;
    }
    pipe->td = next & ~0x1f;
    pipe->td_done = 0;
    pipe->primed = true;
    udc_stl(udc_qh(s, p) + QH_CURRENT, pipe->td);
    return true;
}

static void udc_td_retire(MsmCiUdcState *s, int p)
{
    MsmCiPipe *pipe = &s->pipe[p];
    uint32_t token = udc_ldl(pipe->td + TD_TOKEN);
    uint32_t left = TOKEN_BYTES(token) - pipe->td_done;
    uint32_t next = udc_ldl(pipe->td + TD_NEXT);

    udc_stl(pipe->td + TD_TOKEN, deposit32(token, 16, 15, left) & ~0xff);
    udc_stl(udc_qh(s, p) + QH_NEXT, next);
    if (token & TOKEN_IOC) {
        *udc_reg(s, USB_ENDPTCOMPLETE) |= udc_pipe_bit(p);
        udc_raise(s, STS_UI);
    }
    udc_td_load(s, p, next);
}

static void udc_prime(MsmCiUdcState *s, uint32_t bits)
{
    for (int p = 0; p < ARRAY_SIZE(s->pipe); p++) {
        if ((bits & udc_pipe_bit(p)) && !s->pipe[p].primed) {
            udc_td_load(s, p, udc_ldl(udc_qh(s, p) + QH_NEXT));
        }
    }
}

static void udc_flush(MsmCiUdcState *s, uint32_t bits)
{
    for (int p = 0; p < ARRAY_SIZE(s->pipe); p++) {
        if (bits & udc_pipe_bit(p)) {
            s->pipe[p].primed = false;
        }
    }
}

static bool udc_stalled(MsmCiUdcState *s, int p)
{
    return *udc_reg(s, USB_ENDPTCTRL0 + p / 2 * 4) &
           (p & 1 ? EPCTRL_TXS : EPCTRL_RXS);
}

/*
 * Move one packet between the host's buffer and the current descriptor.
 * Returns false when the endpoint answers NAK.
 */
static bool udc_packet(MsmCiUdcState *s, int p, UsbipUrb *urb, uint32_t *size,
                       int *error)
{
    MsmCiPipe *pipe = &s->pipe[p];
    uint32_t maxpkt = QH_MAXPKT(udc_ldl(udc_qh(s, p) + QH_CONFIG));
    uint32_t left, len;

    if (!pipe->primed || !maxpkt) {
        return false;
    }
    left = TOKEN_BYTES(udc_ldl(pipe->td + TD_TOKEN)) - pipe->td_done;
    if (p & 1) {
        len = MIN(left, maxpkt);
        if (len > urb->len - urb->done) {
            *error = USBIP_EOVERFLOW;
            return true;
        }
    } else {
        len = MIN(urb->len - urb->done, maxpkt);
        if (len > left) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "%s: endpoint %d descriptor too short\n",
                          TYPE_MSM_CI_UDC, p / 2);
            *error = USBIP_EOVERFLOW;
            return true;
        }
    }
    udc_td_copy(pipe->td, pipe->td_done, urb->data + urb->done, len, !(p & 1));
    pipe->td_done += len;
    urb->done += len;
    if (len == left || len < maxpkt) {
        udc_td_retire(s, p);
    }
    *size = len;
    return true;
}

static void usbip_send(MsmCiUdcState *s, const void *buf, size_t len)
{
    qemu_chr_fe_write_all(&s->chr, buf, len);
}

static void usbip_reply(MsmCiUdcState *s, uint32_t command, uint32_t seqnum,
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
    usbip_send(s, out->data, out->len);
}

static void urb_free(MsmCiUdcState *s, int p, UsbipUrb *urb)
{
    QTAILQ_REMOVE(&s->pipe[p].urbs, urb, next);
    s->queued_bytes -= urb->len;
    g_free(urb->data);
    g_free(urb);
}

static void urb_complete(MsmCiUdcState *s, int p, UsbipUrb *urb, int status)
{
    if (urb->internal) {
        udc_enum_done(s, urb, status);
    } else {
        usbip_reply(s, USBIP_RET_SUBMIT, urb->seqnum, status,
                    urb->in ? urb->data : NULL, urb->done);
    }
    urb_free(s, p, urb);
}

static void udc_drop_urbs(MsmCiUdcState *s)
{
    for (int p = 0; p < ARRAY_SIZE(s->pipe); p++) {
        UsbipUrb *urb, *tmp;

        QTAILQ_FOREACH_SAFE(urb, &s->pipe[p].urbs, next, tmp) {
            urb_free(s, p, urb);
        }
    }
    s->ctrl_stage = CTRL_IDLE;
}

/* Returns true if anything happened */
static bool udc_pump_control(MsmCiUdcState *s)
{
    UsbipUrb *urb = QTAILQ_FIRST(&s->pipe[0].urbs);
    uint32_t size = 0;
    int error = 0;

    if (!urb) {
        return false;
    }
    if (s->ctrl_stage == CTRL_IDLE) {
        /* A real host is slower than the guest's completion handler */
        if ((*udc_reg(s, USB_ENDPTSETUPSTAT) & 1) ||
            (*udc_reg(s, USB_ENDPTCOMPLETE) & 0x10001)) {
            return false;
        }
        udc_flush(s, 0x10001);
        *udc_reg(s, USB_ENDPTCTRL0) &= ~(EPCTRL_RXS | EPCTRL_TXS);
        dma_memory_write(&address_space_memory, udc_qh(s, 0) + QH_SETUP,
                         urb->setup, 8, MEMTXATTRS_UNSPECIFIED);
        *udc_reg(s, USB_USBCMD) &= ~CMD_SETUP_TRIPWIRE;
        *udc_reg(s, USB_ENDPTSETUPSTAT) |= 1;
        s->ctrl_stage = !urb->len ? CTRL_STATUS_IN :
                        urb->in ? CTRL_DATA_IN : CTRL_DATA_OUT;
        udc_raise(s, STS_UI);
        return true;
    }
    /* Nothing moves until the guest has taken the setup packet */
    if (*udc_reg(s, USB_ENDPTSETUPSTAT) & 1) {
        return false;
    }
    if (udc_stalled(s, 0) || udc_stalled(s, 1)) {
        s->ctrl_stage = CTRL_IDLE;
        urb_complete(s, 0, urb, USBIP_EPIPE);
        return true;
    }

    switch (s->ctrl_stage) {
    case CTRL_DATA_IN:
        if (!udc_packet(s, 1, urb, &size, &error)) {
            return false;
        }
        if (error) {
            break;
        }
        if (urb->done == urb->len ||
            size < QH_MAXPKT(udc_ldl(udc_qh(s, 1) + QH_CONFIG))) {
            s->ctrl_stage = CTRL_STATUS_OUT;
        }
        return true;
    case CTRL_DATA_OUT:
        if (!udc_packet(s, 0, urb, &size, &error)) {
            return false;
        }
        if (error) {
            break;
        }
        if (urb->done == urb->len) {
            s->ctrl_stage = CTRL_STATUS_IN;
        }
        return true;
    case CTRL_STATUS_IN:
    case CTRL_STATUS_OUT: {
        int p = s->ctrl_stage == CTRL_STATUS_IN;

        if (!s->pipe[p].primed) {
            return false;
        }
        udc_td_retire(s, p);
        break;
    }
    }
    s->ctrl_stage = CTRL_IDLE;
    urb_complete(s, 0, urb, error);
    return true;
}

static bool udc_pump_pipe(MsmCiUdcState *s, int p)
{
    UsbipUrb *urb = QTAILQ_FIRST(&s->pipe[p].urbs);
    uint32_t maxpkt, size = 0;
    int error = 0;

    if (!urb) {
        return false;
    }
    if (udc_stalled(s, p)) {
        urb_complete(s, p, urb, USBIP_EPIPE);
        return true;
    }
    maxpkt = QH_MAXPKT(udc_ldl(udc_qh(s, p) + QH_CONFIG));
    if (!udc_packet(s, p, urb, &size, &error)) {
        return false;
    }
    if (error) {
        urb_complete(s, p, urb, error);
    } else if (urb->done == urb->len) {
        if (urb->zero_packet && size == maxpkt) {
            urb->zero_packet = false;
        } else {
            urb_complete(s, p, urb, 0);
        }
    } else if (urb->in && size < maxpkt) {
        urb_complete(s, p, urb, 0);
    }
    return true;
}

static void udc_pump(MsmCiUdcState *s)
{
    bool progress;

    if (s->pumping) {
        return;
    }
    s->pumping = true;
    do {
        progress = false;
        if (s->bus_state == BUS_READY && udc_running(s)) {
            progress = udc_pump_control(s);
            for (int p = 2; p < ARRAY_SIZE(s->pipe); p++) {
                progress |= udc_pump_pipe(s, p);
            }
        }
    } while (progress);
    s->pumping = false;
    if (s->client) {
        qemu_chr_fe_accept_input(&s->chr);
    }
}

static void udc_bus_reset(MsmCiUdcState *s)
{
    udc_drop_urbs(s);
    s->bus_state = BUS_RESETTING;
    *udc_reg(s, USB_DEVICEADDR) = 0;
    *udc_reg(s, USB_PORTSC) &= ~PORTSC_STATUS;
    udc_raise(s, STS_URI);
    timer_mod(s->bus_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) +
                            BUS_RESET_MS);
}

static void udc_control_internal(MsmCiUdcState *s, uint8_t type,
                                 uint8_t request, uint16_t value, uint16_t len)
{
    UsbipUrb *urb = g_new0(UsbipUrb, 1);

    urb->internal = true;
    urb->in = type & 0x80;
    urb->len = len;
    urb->data = g_malloc0(len);
    urb->setup[0] = type;
    urb->setup[1] = request;
    stw_le_p(urb->setup + 2, value);
    stw_le_p(urb->setup + 6, len);
    s->queued_bytes += len;
    QTAILQ_INSERT_TAIL(&s->pipe[0].urbs, urb, next);
}

static void udc_enum_request(MsmCiUdcState *s)
{
    switch (s->enum_step) {
    case ENUM_DEVICE:
        udc_control_internal(s, 0x80, 6, 0x0100, sizeof(s->dev_desc));
        break;
    case ENUM_ADDRESS:
        udc_control_internal(s, 0x00, 5, USBIP_DEVID & 0x7f, 0);
        break;
    case ENUM_CONFIG_HEADER:
        udc_control_internal(s, 0x80, 6, 0x0200, 9);
        break;
    case ENUM_CONFIG:
        udc_control_internal(s, 0x80, 6, 0x0200, s->cfg_len);
        break;
    }
}

static void udc_bus_timer(void *opaque)
{
    MsmCiUdcState *s = opaque;

    if (s->bus_state == BUS_RESETTING) {
        s->bus_state = BUS_RECOVERING;
        *udc_reg(s, USB_PORTSC) |= PORTSC_CCS | PORTSC_PE | PORTSC_HSP |
                                   PORTSC_PSPD_HIGH;
        udc_raise(s, STS_PCI);
        timer_mod(s->bus_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) +
                                BUS_RECOVERY_MS);
    } else if (s->bus_state == BUS_RECOVERING) {
        s->bus_state = BUS_READY;
        s->enum_step = ENUM_DEVICE;
        udc_enum_request(s);
        udc_pump(s);
    }
}

static void usbip_op_header(uint8_t *hdr, uint16_t code, uint32_t status)
{
    stw_be_p(hdr, USBIP_VERSION);
    stw_be_p(hdr + 2, code);
    stl_be_p(hdr + 4, status);
}

static void usbip_append_device(MsmCiUdcState *s, GByteArray *out)
{
    uint8_t dev[312] = { };

    pstrcpy((char *)dev, 256, "/sys/devices/qemu/" TYPE_MSM_CI_UDC);
    pstrcpy((char *)dev + 256, OP_BUSID_SIZE, USBIP_BUSID);
    stl_be_p(dev + 288, USBIP_DEVID >> 16);
    stl_be_p(dev + 292, USBIP_DEVID & 0xffff);
    stl_be_p(dev + 296, USBIP_SPEED_HIGH);
    stw_be_p(dev + 300, lduw_le_p(s->dev_desc + 8));
    stw_be_p(dev + 302, lduw_le_p(s->dev_desc + 10));
    stw_be_p(dev + 304, lduw_le_p(s->dev_desc + 12));
    memcpy(dev + 306, s->dev_desc + 4, 3);
    dev[309] = 0;                       /* Not configured yet */
    dev[310] = s->dev_desc[17];
    dev[311] = s->cfg_desc[4];
    g_byte_array_append(out, dev, sizeof(dev));
}

/* Answer the request that was waiting for the descriptors */
static void usbip_finish_op(MsmCiUdcState *s, bool ok)
{
    g_autoptr(GByteArray) out = g_byte_array_new();
    uint8_t hdr[OP_HEADER_SIZE];

    if (s->pending_op == OP_REQ_IMPORT) {
        usbip_op_header(hdr, OP_REP_IMPORT, ok ? 0 : 1);
        g_byte_array_append(out, hdr, sizeof(hdr));
        if (ok) {
            usbip_append_device(s, out);
            s->imported = true;
        }
    } else {
        uint8_t count[4] = { 0, 0, 0, ok };

        usbip_op_header(hdr, OP_REP_DEVLIST, 0);
        g_byte_array_append(out, hdr, sizeof(hdr));
        g_byte_array_append(out, count, sizeof(count));
        if (ok) {
            unsigned listed = 0;

            usbip_append_device(s, out);
            for (uint32_t i = 0; i + 9 <= s->cfg_len && s->cfg_desc[i];
                 i += s->cfg_desc[i]) {
                if (s->cfg_desc[i + 1] == 4 && s->cfg_desc[i + 3] == 0 &&
                    listed < s->cfg_desc[4]) {
                    uint8_t intf[4] = { };

                    memcpy(intf, &s->cfg_desc[i + 5], 3);
                    g_byte_array_append(out, intf, sizeof(intf));
                    listed++;
                }
            }
        }
    }
    s->pending_op = 0;
    usbip_send(s, out->data, out->len);
}

static void udc_enum_done(MsmCiUdcState *s, UsbipUrb *urb, int status)
{
    bool ok = !status && urb->done == urb->len;

    switch (s->enum_step) {
    case ENUM_DEVICE:
        if (ok) {
            memcpy(s->dev_desc, urb->data, sizeof(s->dev_desc));
        }
        break;
    case ENUM_CONFIG_HEADER:
        if (ok) {
            s->cfg_len = MIN(lduw_le_p(urb->data + 2), sizeof(s->cfg_desc));
            ok = s->cfg_len >= 9;
        }
        break;
    case ENUM_CONFIG:
        if (ok) {
            memcpy(s->cfg_desc, urb->data, s->cfg_len);
        }
        break;
    }
    s->enum_step = ok ? s->enum_step + 1 : ENUM_NONE;
    if (!ok) {
        qemu_log_mask(LOG_GUEST_ERROR, "%s: guest failed enumeration\n",
                      TYPE_MSM_CI_UDC);
    }
    if (!ok || s->enum_step == ENUM_DONE) {
        if (s->pending_op) {
            usbip_finish_op(s, ok);
        }
    } else {
        udc_enum_request(s);
    }
}

static void usbip_start_op(MsmCiUdcState *s, uint16_t code)
{
    s->pending_op = code;
    if (!udc_running(s) || !s->cable) {
        usbip_finish_op(s, false);
    } else {
        udc_bus_reset(s);
    }
}

static void usbip_unlink(MsmCiUdcState *s, uint32_t seqnum, uint32_t target)
{
    for (int p = 0; p < ARRAY_SIZE(s->pipe); p++) {
        UsbipUrb *urb;

        QTAILQ_FOREACH(urb, &s->pipe[p].urbs, next) {
            if (!urb->internal && urb->seqnum == target) {
                if (p == 0 && urb == QTAILQ_FIRST(&s->pipe[0].urbs)) {
                    s->ctrl_stage = CTRL_IDLE;
                }
                urb_free(s, p, urb);
                usbip_reply(s, USBIP_RET_UNLINK, seqnum, USBIP_ECONNRESET,
                            NULL, 0);
                return;
            }
        }
    }
    usbip_reply(s, USBIP_RET_UNLINK, seqnum, 0, NULL, 0);
}

/* Handle one message from the start of the buffer. Returns its size or 0. */
static size_t usbip_parse(MsmCiUdcState *s, const uint8_t *buf, size_t avail)
{
    if (s->pending_op) {
        return 0;
    }
    if (!s->imported) {
        uint16_t code;

        if (avail < OP_HEADER_SIZE) {
            return 0;
        }
        code = lduw_be_p(buf + 2);
        if (code == OP_REQ_DEVLIST) {
            usbip_start_op(s, code);
            return OP_HEADER_SIZE;
        }
        if (code != OP_REQ_IMPORT) {
            qemu_log_mask(LOG_GUEST_ERROR, "%s: bad USB/IP request 0x%04x\n",
                          TYPE_MSM_CI_UDC, code);
            qemu_chr_fe_disconnect(&s->chr);
            return avail;
        }
        if (avail < OP_HEADER_SIZE + OP_BUSID_SIZE) {
            return 0;
        }
        usbip_start_op(s, code);
        return OP_HEADER_SIZE + OP_BUSID_SIZE;
    }

    if (avail < USBIP_HEADER_SIZE) {
        return 0;
    }
    if (ldl_be_p(buf) == USBIP_CMD_UNLINK) {
        usbip_unlink(s, ldl_be_p(buf + 4), ldl_be_p(buf + 20));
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
            urb->zero_packet = !in && len &&
                               (ldl_be_p(buf + 20) & URB_ZERO_PACKET);
            urb->len = len;
            urb->data = g_malloc0(len);
            memcpy(urb->setup, buf + 40, 8);
            if (!in) {
                memcpy(urb->data, buf + USBIP_HEADER_SIZE, len);
            }
            s->queued_bytes += len;
            /* Control transfers use both directions of endpoint 0 */
            QTAILQ_INSERT_TAIL(&s->pipe[ep ? ep * 2 + in : 0].urbs, urb, next);
            return total;
        }
    }
    qemu_log_mask(LOG_GUEST_ERROR, "%s: bad USB/IP message\n",
                  TYPE_MSM_CI_UDC);
    qemu_chr_fe_disconnect(&s->chr);
    return avail;
}

static int usbip_can_receive(void *opaque)
{
    MsmCiUdcState *s = opaque;

    return s->queued_bytes > USBIP_MAX_QUEUED ? 0 : 64 * 1024;
}

static void usbip_receive(void *opaque, const uint8_t *buf, int size)
{
    MsmCiUdcState *s = opaque;
    size_t used = 0, n;

    g_byte_array_append(s->rx, buf, size);
    while (s->client && used < s->rx->len &&
           (n = usbip_parse(s, s->rx->data + used, s->rx->len - used))) {
        used += n;
    }
    if (s->client && used) {
        g_byte_array_remove_range(s->rx, 0, MIN(used, s->rx->len));
    }
    udc_pump(s);
}

static void usbip_event(void *opaque, QEMUChrEvent event)
{
    MsmCiUdcState *s = opaque;

    if (event != CHR_EVENT_OPENED && event != CHR_EVENT_CLOSED) {
        return;
    }
    /* Either way the host is gone, or not there yet */
    udc_drop_urbs(s);
    timer_del(s->bus_timer);
    g_byte_array_set_size(s->rx, 0);
    s->client = event == CHR_EVENT_OPENED;
    s->pending_op = 0;
    s->enum_step = ENUM_NONE;
    if (s->imported && udc_running(s)) {
        udc_raise(s, STS_SLI);
    }
    s->imported = false;
    s->bus_state = BUS_IDLE;
}

/* The guest left the bus: to the host this looks like an unplugged cable */
static void udc_detach(MsmCiUdcState *s)
{
    if (s->client && (s->imported || s->pending_op)) {
        qemu_chr_fe_disconnect(&s->chr);
    }
}

static const LiveProperty udc_live[] = {
    { "usb-cable", "The cable is plugged in", offsetof(MsmCiUdcState, cable),
      0, 1, 1, .boolean = true },
    /*
     * The guest will charge, but not offer its USB functions. It finds out
     * when the cable is plugged in.
     */
    { "wall-charger", "The cable leads to a charger, not to a computer",
      offsetof(MsmCiUdcState, wall_charger), 0, 1, 0, .boolean = true },
};

/* The guest learns this from the chips that see the power of the cable */
static void udc_cable_changed(Object *obj, const LiveProperty *prop)
{
    if (!MSM_CI_UDC(obj)->cable) {
        udc_detach(MSM_CI_UDC(obj));
    }
}

static void udc_reset_regs(MsmCiUdcState *s)
{
    memset(s->regs, 0, sizeof(s->regs));
    /* The core revision is not confirmed against hardware */
    *udc_reg(s, USB_ID) = 0x0042fa05;
    *udc_reg(s, USB_HWDEVICE) = MSM_CI_UDC_NUM_EPS << 1 | 1;
    *udc_reg(s, USB_CAPLENGTH) = 0x01000040;
    *udc_reg(s, USB_DCIVERSION) = 1;
    *udc_reg(s, USB_DCCPARAMS) = BIT(7) | MSM_CI_UDC_NUM_EPS;
    *udc_reg(s, USB_USBCMD) = 0x80000;
    udc_flush(s, 0xffffffff);
    udc_update_irq(s);
}

static uint64_t udc_read(void *opaque, hwaddr addr, unsigned size)
{
    MsmCiUdcState *s = opaque;
    uint32_t val = *udc_reg(s, addr);

    switch (addr & ~3) {
    case USB_FRINDEX:
        val = (qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) / 125) & 0x3fff;
        break;
    case USB_OTGSC:
        val |= OTGSC_ID | (s->cable ? OTGSC_SESSION : 0);
        break;
    case USB_ENDPTPRIME:
    case USB_ENDPTFLUSH:
        val = 0;
        break;
    case USB_ENDPTSTAT:
        val = 0;
        for (int p = 0; p < ARRAY_SIZE(s->pipe); p++) {
            val |= s->pipe[p].primed ? udc_pipe_bit(p) : 0;
        }
        break;
    }
    return extract32(val, (addr & 3) * 8, size * 8);
}

static uint8_t ulpi_read(MsmCiUdcState *s, uint8_t reg)
{
    if (reg == ULPI_DEBUG) {
        /*
         * D+ is high while the full speed pull-up is on. Boot loaders check
         * this to detect a cable that ties D+ to ground.
         */
        return s->ulpi[ULPI_FUNC_CTRL] & ULPI_TERM_SELECT
               ? ULPI_LINE_STATE_DP : 0;
    }
    if (reg == ULPI_CHG_DET_OUTPUT) {
        /* Otherwise the cable leads to a computer */
        return ULPI_CHG_DCD_OUT | (s->wall_charger ? ULPI_CHG_DET_OUT : 0);
    }
    return s->ulpi[reg];
}

static void udc_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    MsmCiUdcState *s = opaque;
    uint32_t *reg = udc_reg(s, addr);
    uint32_t val = value;
    bool was_running = udc_running(s);

    switch (addr) {
    case USB_ID ... USB_HWDEVICE:
    case USB_CAPLENGTH ... USB_DCCPARAMS:
    case USB_ENDPTSTAT:
        return;
    case USB_USBCMD:
        if (val & CMD_RESET) {
            udc_reset_regs(s);
        } else {
            *reg = val;
        }
        break;
    case USB_USBSTS:
        *reg &= ~val;
        break;
    case USB_ENDPTSETUPSTAT:
    case USB_ENDPTCOMPLETE:
        *reg &= ~val;
        break;
    case USB_ENDPTPRIME:
        udc_prime(s, val);
        break;
    case USB_ENDPTFLUSH:
        udc_flush(s, val);
        break;
    case USB_PORTSC:
        *reg = (val & ~PORTSC_STATUS) | (*reg & PORTSC_STATUS);
        break;
    case USB_ULPI_VIEWPORT: {
        uint8_t ulpi_reg = extract32(val, 16, 8);

        if (val & ULPI_RUN) {
            if (val & ULPI_WRITE) {
                s->ulpi[ulpi_reg] = val;
            }
            val = deposit32(val, 8, 8, ulpi_read(s, ulpi_reg)) & ~ULPI_RUN;
        }
        *reg = val | ULPI_SYNC_NORMAL;
        break;
    }
    default:
        *reg = val;
        break;
    }
    udc_update_irq(s);
    if (was_running && !udc_running(s)) {
        udc_detach(s);
    }
    udc_pump(s);
}

static const MemoryRegionOps udc_ops = {
    .read = udc_read,
    .write = udc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
    .impl = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
};

static void udc_reset_hold(Object *obj, ResetType type)
{
    MsmCiUdcState *s = MSM_CI_UDC(obj);

    udc_detach(s);
    udc_reset_regs(s);
    memset(s->ulpi, 0, sizeof(s->ulpi));
}

static void udc_realize(DeviceState *dev, Error **errp)
{
    MsmCiUdcState *s = MSM_CI_UDC(dev);

    qemu_chr_fe_set_handlers(&s->chr, usbip_can_receive, usbip_receive,
                             usbip_event, NULL, s, NULL, true);
}

static void udc_init(Object *obj)
{
    MsmCiUdcState *s = MSM_CI_UDC(obj);

    live_properties_init(obj, udc_live, ARRAY_SIZE(udc_live));
    memory_region_init_io(&s->iomem, obj, &udc_ops, s, TYPE_MSM_CI_UDC,
                          MSM_CI_UDC_MMIO_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    s->bus_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, udc_bus_timer, s);
    s->rx = g_byte_array_new();
    for (int p = 0; p < ARRAY_SIZE(s->pipe); p++) {
        QTAILQ_INIT(&s->pipe[p].urbs);
    }
}

static void udc_finalize(Object *obj)
{
    MsmCiUdcState *s = MSM_CI_UDC(obj);

    udc_drop_urbs(s);
    timer_free(s->bus_timer);
    g_byte_array_unref(s->rx);
}

static const Property udc_properties[] = {
    DEFINE_PROP_CHR("chardev", MsmCiUdcState, chr),
};

/*
 * The connection to a USB/IP client cannot be moved: the guest finds the
 * cable unplugged.
 */
static int udc_post_load(void *opaque, int version_id)
{
    MsmCiUdcState *s = opaque;
    bool imported = s->saved_imported;

    if (s->client) {
        /* Connected before loading: a new client starts from nothing */
        s->imported = false;
        qemu_chr_fe_disconnect(&s->chr);
    }
    s->imported = imported;
    usbip_event(s, CHR_EVENT_CLOSED);
    return 0;
}

static int udc_pre_save(void *opaque)
{
    MsmCiUdcState *s = opaque;

    s->saved_imported = s->imported;
    return 0;
}

static const VMStateDescription vmstate_udc_pipe = {
    .name = TYPE_MSM_CI_UDC "/pipe",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(primed, MsmCiPipe),
        VMSTATE_UINT32(td, MsmCiPipe),
        VMSTATE_UINT32(td_done, MsmCiPipe),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_udc = {
    .name = TYPE_MSM_CI_UDC,
    .version_id = 2,
    .minimum_version_id = 1,
    .pre_save = udc_pre_save,
    .post_load = udc_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, MsmCiUdcState, MSM_CI_UDC_MMIO_SIZE / 4),
        VMSTATE_UINT8_ARRAY(ulpi, MsmCiUdcState, 256),
        VMSTATE_STRUCT_ARRAY(pipe, MsmCiUdcState, MSM_CI_UDC_NUM_EPS * 2, 1,
                             vmstate_udc_pipe, MsmCiPipe),
        VMSTATE_BOOL(saved_imported, MsmCiUdcState),
        VMSTATE_INT32_V(cable, MsmCiUdcState, 2),
        VMSTATE_END_OF_LIST()
    }
};

static void udc_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->desc = "Qualcomm MSM USB controller, device mode over USB/IP";
    dc->realize = udc_realize;
    dc->vmsd = &vmstate_udc;
    device_class_set_props(dc, udc_properties);
    live_properties_add(klass, udc_live, ARRAY_SIZE(udc_live),
                        udc_cable_changed);
    rc->phases.hold = udc_reset_hold;
}

static const TypeInfo udc_types[] = {
    {
        .name = TYPE_MSM_CI_UDC,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(MsmCiUdcState),
        .instance_init = udc_init,
        .instance_finalize = udc_finalize,
        .class_init = udc_class_init,
    },
};

DEFINE_TYPES(udc_types)

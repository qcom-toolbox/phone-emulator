/*
 * Synopsys DWC3 USB controller, device mode, exported by USB/IP
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The guest is the USB device. Instead of a cable there is the USB/IP server of
 * usbip_export.c, so that a Linux host can plug the emulated phone in:
 *
 *   -chardev socket,id=usb,host=127.0.0.1,port=3240,server=on,wait=off
 *   -global qcom-dwc3-udc.chardev=usb
 *
 * Bus resets, control stages, packet sizes, transfer descriptors (TRB) and
 * events follow the hardware. It always connects with high speed (USB 2), as
 * a phone does on a USB 2 cable. Host mode, isochronous transfers, streams and
 * suspend are not modelled. Every command to an endpoint succeeds at once.
 *
 * Registers, descriptors and events from Linux (drivers/usb/dwc3, mainly core.h
 * and gadget.c). The version of the controller in the SM7225 and what it says
 * about its size are not confirmed against hardware.
 */

#include "qemu/osdep.h"
#include "hw/usb/qcom_dwc3_udc.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/misc/live_property.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "system/dma.h"

#define GSTS                    0xc118
#define GSNPSID                 0xc120
#define GSNPSID_VALUE           0x5533300a
#define GHWPARAMS(n)            (0xc140 + (n) * 4)
#define GHWPARAMS0_DUAL_ROLE    2
#define GHWPARAMS1_ONE_EVENT_BUFFER BIT(15)
#define GHWPARAMS3_VALUE        (USBIP_NUM_EPS << 18 | \
                                 (USBIP_NUM_EPS * 2) << 12 | 1 << 2 | 1)
#define GEVNTADRLO              0xc400
#define GEVNTADRHI              0xc404
#define GEVNTSIZ                0xc408
#define GEVNTSIZ_MASKED         BIT(31)
#define GEVNTCOUNT              0xc40c
#define DCFG                    0xc700
#define DCFG_ADDRESS            (0x7f << 3)
#define DCTL                    0xc704
#define DCTL_RUN                BIT(31)
#define DCTL_SOFT_RESET         BIT(30)
#define DEVTEN                  0xc708
#define DSTS                    0xc70c
#define DSTS_HALTED             BIT(22)
#define DSTS_LINK_DISCONNECTED  (4 << 18)
#define DSTS_FIFO_EMPTY         BIT(17)
#define DGCMD                   0xc714
#define DALEPENA                0xc720
#define DEPCMDPAR2(n)           (0xc800 + (n) * 0x10)
#define DEPCMDPAR1(n)           (0xc804 + (n) * 0x10)
#define DEPCMDPAR0(n)           (0xc808 + (n) * 0x10)
#define DEPCMD(n)               (0xc80c + (n) * 0x10)

/* Commands to the device and to endpoints */
#define CMD_ACTIVE              BIT(10)
#define CMD_EVENT               BIT(8)
#define CMD_RESULT              0xfffff000
#define EPCMD_CONFIGURE         1
#define EPCMD_STALL             4
#define EPCMD_CLEAR_STALL       5
#define EPCMD_START             6
#define EPCMD_END               8

#define EPCFG0_MAXPKT(val)      extract32(val, 3, 11)
#define EPCFG1_EVENTS(val)      extract32(val, 8, 8)

/* Events of an endpoint; the numbers are also the bits in EPCFG1 plus one */
#define EPEVT_COMPLETE          1
#define EPEVT_PROGRESS          2
#define EPEVT_NOT_READY         3
#define EPEVT_COMMAND           7
#define EPEVT_STATUS_DATA       1       /* What is not ready */
#define EPEVT_STATUS_STATUS     2
#define EPEVT_STATUS_SHORT      2
#define EPEVT_STATUS_IOC        4
#define EPEVT_STATUS_LAST       8

/* Events of the device; the numbers are also the bits in DEVTEN */
#define DEVT_DISCONNECT         0
#define DEVT_RESET              1
#define DEVT_CONNECTED          2

#define TRB_SIZE                16
#define TRB_BYTES(size)         extract32(size, 0, 24)
#define TRB_SETUP_PENDING       (2 << 28)
#define TRB_OWNED               BIT(0)
#define TRB_LAST                BIT(1)
#define TRB_CHAIN               BIT(2)
#define TRB_CONTINUE_ON_SHORT   BIT(3)
#define TRB_TYPE(ctrl)          extract32(ctrl, 4, 6)
#define TRB_TYPE_SETUP          2
#define TRB_TYPE_STATUS2        3
#define TRB_TYPE_STATUS3        4
#define TRB_TYPE_LINK           8
#define TRB_EVENT_ON_SHORT      BIT(10)
#define TRB_EVENT               BIT(11)

#define BUS_RESET_MS            10
#define BUS_RECOVERY_MS         10

enum {
    BUS_IDLE,
    BUS_RESETTING,
    BUS_RECOVERING,
    BUS_READY,
};

typedef struct Trb {
    uint64_t addr;
    uint64_t buffer;
    uint32_t size;
    uint32_t ctrl;
} Trb;

static uint32_t *dwc_reg(QcomDwc3State *s, hwaddr addr)
{
    return &s->regs[(addr - QCOM_DWC3_GLOBALS) / 4];
}

static bool dwc_running(QcomDwc3State *s)
{
    return *dwc_reg(s, DCTL) & DCTL_RUN;
}

static void dwc_update_irq(QcomDwc3State *s)
{
    qemu_set_irq(s->irq, *dwc_reg(s, GEVNTCOUNT) &&
                         !(*dwc_reg(s, GEVNTSIZ) & GEVNTSIZ_MASKED));
}

static void dwc_event(QcomDwc3State *s, uint32_t event)
{
    uint64_t base = *dwc_reg(s, GEVNTADRLO) |
                    (uint64_t)*dwc_reg(s, GEVNTADRHI) << 32;
    uint32_t size = extract32(*dwc_reg(s, GEVNTSIZ), 0, 16);
    uint32_t *count = dwc_reg(s, GEVNTCOUNT);

    if (*count + 4 > size) {
        qemu_log_mask(LOG_GUEST_ERROR, "%s: no room for event 0x%08x\n",
                      TYPE_QCOM_DWC3_UDC, event);
        return;
    }
    if (s->event_pos >= size) {
        s->event_pos = 0;
    }
    stl_le_dma(&s->dma_as, base + s->event_pos, event, MEMTXATTRS_UNSPECIFIED);
    s->event_pos += 4;
    *count += 4;
    dwc_update_irq(s);
}

static void dwc_device_event(QcomDwc3State *s, uint32_t type)
{
    if (*dwc_reg(s, DEVTEN) & BIT(type)) {
        dwc_event(s, type << 8 | 1);
    }
}

static void dwc_ep_event(QcomDwc3State *s, int p, uint32_t type,
                         uint32_t status)
{
    if (s->ep[p].events & BIT(type - 1)) {
        dwc_event(s, status << 12 | type << 6 | p << 1);
    }
}

/* Read the current descriptor of an endpoint, and follow links to it */
static bool trb_load(QcomDwc3State *s, int p, Trb *trb)
{
    QcomDwc3Endpoint *ep = &s->ep[p];

    if (!ep->active) {
        return false;
    }
    for (int links = 0; links < 2; links++) {
        uint32_t raw[4];

        if (dma_memory_read(&s->dma_as, ep->trb, raw, sizeof(raw),
                            MEMTXATTRS_UNSPECIFIED)) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "%s: no descriptor at 0x%" PRIx64 "\n",
                          TYPE_QCOM_DWC3_UDC, ep->trb);
            return false;
        }
        trb->addr = ep->trb;
        trb->buffer = le32_to_cpu(raw[0]) |
                      (uint64_t)le32_to_cpu(raw[1]) << 32;
        trb->size = le32_to_cpu(raw[2]);
        trb->ctrl = le32_to_cpu(raw[3]);
        if (!(trb->ctrl & TRB_OWNED)) {
            return false;
        }
        if (TRB_TYPE(trb->ctrl) != TRB_TYPE_LINK) {
            return true;
        }
        ep->trb = trb->buffer;
    }
    return false;
}

/* Give a descriptor back to the guest, and go on to the next one */
static void trb_retire(QcomDwc3State *s, int p, const Trb *trb, bool is_short,
                       uint32_t trb_status)
{
    QcomDwc3Endpoint *ep = &s->ep[p];
    uint32_t left = TRB_BYTES(trb->size) - ep->trb_done;
    uint32_t status = (is_short ? EPEVT_STATUS_SHORT : 0) |
                      (trb->ctrl & TRB_EVENT ? EPEVT_STATUS_IOC : 0);
    Trb rest = *trb;

    stl_le_dma(&s->dma_as, trb->addr + 8, left | trb_status,
               MEMTXATTRS_UNSPECIFIED);
    stl_le_dma(&s->dma_as, trb->addr + 12, trb->ctrl & ~TRB_OWNED,
               MEMTXATTRS_UNSPECIFIED);
    ep->trb = trb->addr + TRB_SIZE;
    ep->trb_done = 0;

    if ((trb->ctrl & TRB_LAST) ||
        (is_short && !(trb->ctrl & TRB_CONTINUE_ON_SHORT))) {
        ep->active = false;
        dwc_ep_event(s, p, EPEVT_COMPLETE,
                     status | (trb->ctrl & TRB_LAST ? EPEVT_STATUS_LAST : 0));
        return;
    }
    if (is_short) {
        /* The rest of the chain was for data that does not come */
        while ((rest.ctrl & TRB_CHAIN) && trb_load(s, p, &rest)) {
            ep->trb = rest.addr + TRB_SIZE;
        }
    }
    if ((trb->ctrl & TRB_EVENT) ||
        (is_short && (trb->ctrl & TRB_EVENT_ON_SHORT))) {
        dwc_ep_event(s, p, EPEVT_PROGRESS, status);
    }
}

static void trb_copy(QcomDwc3State *s, int p, const Trb *trb, uint8_t *buf,
                     uint32_t len)
{
    dma_memory_rw(&s->dma_as, trb->buffer + s->ep[p].trb_done, buf, len,
                  p & 1 ? DMA_DIRECTION_TO_DEVICE : DMA_DIRECTION_FROM_DEVICE,
                  MEMTXATTRS_UNSPECIFIED);
    s->ep[p].trb_done += len;
}

/* The host wants something, but there is no transfer for it */
static bool dwc_not_ready(QcomDwc3State *s, int p, uint32_t status)
{
    QcomDwc3Endpoint *ep = &s->ep[p];

    if (!ep->active && !ep->told_not_ready) {
        ep->told_not_ready = true;
        dwc_ep_event(s, p, EPEVT_NOT_READY, status);
    }
    return false;
}

/*
 * Move one packet between the host's buffer and the descriptors, which are
 * more than one if they are chained. Returns false when the endpoint answers
 * NAK.
 */
static bool dwc_packet(QcomDwc3State *s, int p, UsbipUrb *urb, uint32_t *size,
                       int *error)
{
    QcomDwc3Endpoint *ep = &s->ep[p];
    uint32_t room = urb->len - urb->done;
    uint32_t len = MIN(room, ep->maxpkt), done = 0;
    bool in = p & 1;
    Trb trb;

    if (!ep->maxpkt || !trb_load(s, p, &trb)) {
        return dwc_not_ready(s, p, p < 2 ? EPEVT_STATUS_DATA : 0);
    }
    do {
        uint32_t left = TRB_BYTES(trb.size) - ep->trb_done;
        uint32_t chunk = MIN(left, (in ? ep->maxpkt : len) - done);

        if (in && chunk > room - done) {
            *error = USBIP_EOVERFLOW;
            return true;
        }
        trb_copy(s, p, &trb, urb->data + urb->done + done, chunk);
        done += chunk;
        if (!in && done == len && len < ep->maxpkt) {
            trb_retire(s, p, &trb, true, 0);
            break;
        }
        if (chunk == left) {
            trb_retire(s, p, &trb, false, 0);
            if (!(trb.ctrl & TRB_CHAIN)) {
                if (!in && done < len) {
                    qemu_log_mask(LOG_GUEST_ERROR,
                                  "%s: endpoint %d descriptor too short\n",
                                  TYPE_QCOM_DWC3_UDC, p / 2);
                    *error = USBIP_EOVERFLOW;
                }
                break;
            }
        }
    } while (done < (in ? ep->maxpkt : len) && trb_load(s, p, &trb));
    urb->done += done;
    *size = done;
    return true;
}

static void dwc_next_stage(QcomDwc3State *s, int stage)
{
    s->usb.ctrl_stage = stage;
    s->ep[0].told_not_ready = false;
    s->ep[1].told_not_ready = false;
}

static bool dwc_step_control(QcomDwc3State *s)
{
    UsbipUrb *urb = QTAILQ_FIRST(&s->usb.urbs[0]);
    uint32_t size = 0;
    int error = 0;
    Trb trb;

    if (!urb) {
        return false;
    }
    if (s->usb.ctrl_stage == CTRL_IDLE) {
        /* A new transfer ends what is left of the one before */
        for (int p = 0; p < 2; p++) {
            if (trb_load(s, p, &trb) && TRB_TYPE(trb.ctrl) != TRB_TYPE_SETUP) {
                trb_retire(s, p, &trb, false, TRB_SETUP_PENDING);
            }
        }
        if (!trb_load(s, 0, &trb)) {
            return false;
        }
        s->ep[0].stalled = false;
        s->ep[1].stalled = false;
        dwc_next_stage(s, !urb->len ? CTRL_STATUS_IN :
                          urb->in ? CTRL_DATA_IN : CTRL_DATA_OUT);
        trb_copy(s, 0, &trb, urb->setup, sizeof(urb->setup));
        trb_retire(s, 0, &trb, false, 0);
        return true;
    }
    if (s->ep[0].stalled || s->ep[1].stalled) {
        dwc_next_stage(s, CTRL_IDLE);
        usbip_export_complete(&s->usb, urb, USBIP_EPIPE);
        return true;
    }

    switch (s->usb.ctrl_stage) {
    case CTRL_DATA_IN:
        if (!dwc_packet(s, 1, urb, &size, &error)) {
            return false;
        }
        if (error) {
            break;
        }
        if (urb->done == urb->len || size < s->ep[1].maxpkt) {
            dwc_next_stage(s, CTRL_STATUS_OUT);
        }
        return true;
    case CTRL_DATA_OUT:
        if (!dwc_packet(s, 0, urb, &size, &error)) {
            return false;
        }
        if (error) {
            break;
        }
        if (urb->done == urb->len) {
            dwc_next_stage(s, CTRL_STATUS_IN);
        }
        return true;
    case CTRL_STATUS_IN:
    case CTRL_STATUS_OUT: {
        int p = s->usb.ctrl_stage == CTRL_STATUS_IN;

        if (!trb_load(s, p, &trb) ||
            (TRB_TYPE(trb.ctrl) != TRB_TYPE_STATUS2 &&
             TRB_TYPE(trb.ctrl) != TRB_TYPE_STATUS3)) {
            return dwc_not_ready(s, p, EPEVT_STATUS_STATUS);
        }
        trb_retire(s, p, &trb, false, 0);
        break;
    }
    }
    dwc_next_stage(s, CTRL_IDLE);
    usbip_export_complete(&s->usb, urb, error);
    return true;
}

static bool dwc_step_pipe(QcomDwc3State *s, int p)
{
    UsbipUrb *urb = QTAILQ_FIRST(&s->usb.urbs[p]);
    uint32_t size = 0;
    int error = 0;

    if (!urb || !(*dwc_reg(s, DALEPENA) & BIT(p))) {
        return false;
    }
    if (s->ep[p].stalled) {
        usbip_export_complete(&s->usb, urb, USBIP_EPIPE);
        return true;
    }
    if (!dwc_packet(s, p, urb, &size, &error)) {
        return false;
    }
    if (error) {
        usbip_export_complete(&s->usb, urb, error);
    } else if (urb->done == urb->len) {
        if (urb->zero_packet && size == s->ep[p].maxpkt) {
            urb->zero_packet = false;
        } else {
            usbip_export_complete(&s->usb, urb, 0);
        }
    } else if (urb->in && size < s->ep[p].maxpkt) {
        usbip_export_complete(&s->usb, urb, 0);
    }
    return true;
}

static bool dwc_step(void *opaque)
{
    QcomDwc3State *s = opaque;
    bool progress = false;

    if (s->bus_state == BUS_READY && dwc_running(s)) {
        progress = dwc_step_control(s);
        for (int p = 2; p < ARRAY_SIZE(s->ep); p++) {
            progress |= dwc_step_pipe(s, p);
        }
    }
    return progress;
}

static bool dwc_connected(void *opaque)
{
    QcomDwc3State *s = opaque;

    return dwc_running(s) && s->cable;
}

static void dwc_bus_reset(void *opaque)
{
    QcomDwc3State *s = opaque;

    usbip_export_drop_urbs(&s->usb);
    s->bus_state = BUS_RESETTING;
    *dwc_reg(s, DCFG) &= ~DCFG_ADDRESS;
    dwc_device_event(s, DEVT_RESET);
    timer_mod(s->bus_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) +
                            BUS_RESET_MS);
}

static void dwc_bus_timer(void *opaque)
{
    QcomDwc3State *s = opaque;

    if (s->bus_state == BUS_RESETTING) {
        s->bus_state = BUS_RECOVERING;
        dwc_device_event(s, DEVT_CONNECTED);
        timer_mod(s->bus_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) +
                                BUS_RECOVERY_MS);
    } else if (s->bus_state == BUS_RECOVERING) {
        s->bus_state = BUS_READY;
        usbip_export_enumerate(&s->usb);
    }
}

static void dwc_host_gone(void *opaque, bool was_imported)
{
    QcomDwc3State *s = opaque;

    timer_del(s->bus_timer);
    s->bus_state = BUS_IDLE;
    if (was_imported && dwc_running(s)) {
        dwc_device_event(s, DEVT_DISCONNECT);
    }
}

static const UsbipExportOps dwc_export_ops = {
    .name = TYPE_QCOM_DWC3_UDC,
    .connected = dwc_connected,
    .bus_reset = dwc_bus_reset,
    .step = dwc_step,
    .host_gone = dwc_host_gone,
};

static void dwc_ep_command(QcomDwc3State *s, int p, uint32_t cmd)
{
    QcomDwc3Endpoint *ep = &s->ep[p];
    uint32_t par0 = *dwc_reg(s, DEPCMDPAR0(p));
    uint32_t par1 = *dwc_reg(s, DEPCMDPAR1(p));

    switch (cmd & 0xf) {
    case EPCMD_CONFIGURE:
        ep->maxpkt = EPCFG0_MAXPKT(par0);
        ep->events = EPCFG1_EVENTS(par1);
        break;
    case EPCMD_STALL:
        ep->stalled = true;
        break;
    case EPCMD_CLEAR_STALL:
        ep->stalled = false;
        break;
    case EPCMD_START:
        ep->active = true;
        ep->told_not_ready = false;
        ep->trb = (uint64_t)par0 << 32 | par1;
        ep->trb_done = 0;
        /* The number of the transfer, for later commands */
        *dwc_reg(s, DEPCMD(p)) |= (p + 1) << 16;
        break;
    case EPCMD_END:
        ep->active = false;
        ep->told_not_ready = false;
        break;
    }
    if (cmd & CMD_EVENT) {
        dwc_event(s, (cmd & 0xf) << 24 | EPEVT_COMMAND << 6 | p << 1);
    }
}

static void dwc_reset_device(QcomDwc3State *s)
{
    memset(s->ep, 0, sizeof(s->ep));
    s->event_pos = 0;
    memset(dwc_reg(s, DCFG), 0, QCOM_DWC3_MMIO_SIZE - DCFG);
    *dwc_reg(s, GEVNTCOUNT) = 0;
    dwc_update_irq(s);
}

static uint64_t dwc_read(void *opaque, hwaddr addr, unsigned size)
{
    QcomDwc3State *s = opaque;

    if (addr < QCOM_DWC3_GLOBALS) {
        qemu_log_mask(LOG_UNIMP, "%s: read of the host half, 0x%"
                      HWADDR_PRIx "\n", TYPE_QCOM_DWC3_UDC, addr);
        return 0;
    }
    if (addr == DSTS) {
        uint32_t frame = qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) / 125;

        return (dwc_running(s) ? 0 : DSTS_HALTED) | DSTS_FIFO_EMPTY |
               (s->bus_state > BUS_RESETTING ? 0 : DSTS_LINK_DISCONNECTED) |
               (frame & 0x3fff) << 3;
    }
    return *dwc_reg(s, addr);
}

static void dwc_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    QcomDwc3State *s = opaque;
    bool was_running = dwc_running(s);
    uint32_t val = value;

    if (addr < QCOM_DWC3_GLOBALS) {
        qemu_log_mask(LOG_UNIMP, "%s: write to the host half, 0x%"
                      HWADDR_PRIx "\n", TYPE_QCOM_DWC3_UDC, addr);
        return;
    }
    switch (addr) {
    case GSTS:
    case GSNPSID:
    case GHWPARAMS(0) ... GHWPARAMS(7):
    case DSTS:
        return;
    case GEVNTADRLO:
        *dwc_reg(s, addr) = val;
        s->event_pos = 0;
        break;
    case GEVNTCOUNT:
        val = extract32(val, 0, 16);
        *dwc_reg(s, addr) -= MIN(val, *dwc_reg(s, addr));
        break;
    case DCTL:
        if (val & DCTL_SOFT_RESET) {
            dwc_reset_device(s);
            val &= ~(DCTL_SOFT_RESET | DCTL_RUN);
        }
        *dwc_reg(s, addr) = val;
        break;
    case DGCMD:
        *dwc_reg(s, addr) = val & ~(CMD_ACTIVE | CMD_RESULT);
        break;
    default:
        *dwc_reg(s, addr) = val;
        if (addr >= DEPCMDPAR2(0) && addr < DEPCMDPAR2(ARRAY_SIZE(s->ep)) &&
            (addr & 0xf) == 0xc) {
            *dwc_reg(s, addr) = val & ~(CMD_ACTIVE | CMD_RESULT);
            if (val & CMD_ACTIVE) {
                dwc_ep_command(s, (addr - DEPCMD(0)) / 0x10, val);
            }
        }
        break;
    }
    dwc_update_irq(s);
    if (was_running && !dwc_running(s)) {
        usbip_export_detach(&s->usb);
    }
    usbip_export_pump(&s->usb);
}

static const MemoryRegionOps dwc_ops = {
    .read = dwc_read,
    .write = dwc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static const LiveProperty dwc_live[] = {
    { "usb-cable", "The cable is plugged in", offsetof(QcomDwc3State, cable),
      0, 1, 1, .boolean = true },
};

static void dwc_cable_changed(Object *obj, const LiveProperty *prop)
{
    QcomDwc3State *s = QCOM_DWC3_UDC(obj);

    if (!s->cable) {
        usbip_export_detach(&s->usb);
    }
    qemu_set_irq(s->cable_out, s->cable);
}

static void dwc_reset_hold(Object *obj, ResetType type)
{
    QcomDwc3State *s = QCOM_DWC3_UDC(obj);

    usbip_export_detach(&s->usb);
    memset(s->regs, 0, sizeof(s->regs));
    *dwc_reg(s, GSNPSID) = GSNPSID_VALUE;
    *dwc_reg(s, GHWPARAMS(0)) = GHWPARAMS0_DUAL_ROLE;
    *dwc_reg(s, GHWPARAMS(1)) = GHWPARAMS1_ONE_EVENT_BUFFER;
    *dwc_reg(s, GHWPARAMS(3)) = GHWPARAMS3_VALUE;
    dwc_reset_device(s);
    qemu_set_irq(s->cable_out, s->cable);
}

static void dwc_realize(DeviceState *dev, Error **errp)
{
    QcomDwc3State *s = QCOM_DWC3_UDC(dev);

    if (!s->dma) {
        error_setg(errp, "%s: no memory", TYPE_QCOM_DWC3_UDC);
        return;
    }
    address_space_init(&s->dma_as, s->dma, "qcom-dwc3-dma");
    usbip_export_realize(&s->usb);
}

static void dwc_init(Object *obj)
{
    QcomDwc3State *s = QCOM_DWC3_UDC(obj);

    live_properties_init(obj, dwc_live, ARRAY_SIZE(dwc_live));
    memory_region_init_io(&s->iomem, obj, &dwc_ops, s, TYPE_QCOM_DWC3_UDC,
                          QCOM_DWC3_MMIO_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    qdev_init_gpio_out_named(DEVICE(obj), &s->cable_out, "cable", 1);
    s->bus_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, dwc_bus_timer, s);
    usbip_export_init(&s->usb, &dwc_export_ops, s);
}

static void dwc_finalize(Object *obj)
{
    QcomDwc3State *s = QCOM_DWC3_UDC(obj);

    usbip_export_finalize(&s->usb);
    timer_free(s->bus_timer);
}

static const Property dwc_properties[] = {
    DEFINE_PROP_CHR("chardev", QcomDwc3State, usb.chr),
    DEFINE_PROP_LINK("dma", QcomDwc3State, dma, TYPE_MEMORY_REGION,
                     MemoryRegion *),
};

static int dwc_pre_save(void *opaque)
{
    QcomDwc3State *s = opaque;

    s->saved_imported = s->usb.imported;
    return 0;
}

/* As with the Redmi 2, the guest finds the cable unplugged after loading */
static int dwc_post_load(void *opaque, int version_id)
{
    QcomDwc3State *s = opaque;

    usbip_export_loaded(&s->usb, s->saved_imported);
    return 0;
}

static const VMStateDescription vmstate_dwc_ep = {
    .name = TYPE_QCOM_DWC3_UDC "/endpoint",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(active, QcomDwc3Endpoint),
        VMSTATE_BOOL(stalled, QcomDwc3Endpoint),
        VMSTATE_BOOL(told_not_ready, QcomDwc3Endpoint),
        VMSTATE_UINT32(maxpkt, QcomDwc3Endpoint),
        VMSTATE_UINT32(events, QcomDwc3Endpoint),
        VMSTATE_UINT64(trb, QcomDwc3Endpoint),
        VMSTATE_UINT32(trb_done, QcomDwc3Endpoint),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_dwc = {
    .name = TYPE_QCOM_DWC3_UDC,
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_save = dwc_pre_save,
    .post_load = dwc_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, QcomDwc3State,
                             (QCOM_DWC3_MMIO_SIZE - QCOM_DWC3_GLOBALS) / 4),
        VMSTATE_STRUCT_ARRAY(ep, QcomDwc3State, USBIP_NUM_EPS * 2, 1,
                             vmstate_dwc_ep, QcomDwc3Endpoint),
        VMSTATE_UINT32(event_pos, QcomDwc3State),
        VMSTATE_INT32(cable, QcomDwc3State),
        VMSTATE_BOOL(saved_imported, QcomDwc3State),
        VMSTATE_END_OF_LIST()
    }
};

static void dwc_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "Synopsys DWC3 USB controller, device mode over USB/IP";
    dc->realize = dwc_realize;
    dc->vmsd = &vmstate_dwc;
    dc->user_creatable = false;
    device_class_set_props(dc, dwc_properties);
    live_properties_add(klass, dwc_live, ARRAY_SIZE(dwc_live),
                        dwc_cable_changed);
    RESETTABLE_CLASS(klass)->phases.hold = dwc_reset_hold;
}

static const TypeInfo dwc_types[] = {
    {
        .name = TYPE_QCOM_DWC3_UDC,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(QcomDwc3State),
        .instance_init = dwc_init,
        .instance_finalize = dwc_finalize,
        .class_init = dwc_class_init,
    },
};

DEFINE_TYPES(dwc_types)

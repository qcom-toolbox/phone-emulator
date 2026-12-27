/*
 * Qualcomm MSM USB controller (ChipIdea core), device mode, exported by USB/IP
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The guest is the USB device. Instead of a cable there is the USB/IP server of
 * usbip_export.c, so that a Linux host can plug the emulated phone in:
 *
 *   -chardev socket,id=usb,host=127.0.0.1,port=3240,server=on,wait=off
 *   -global msm-ci-udc.chardev=usb
 *
 * Bus resets, control stages, packets sizes and transfer descriptors follow
 * the hardware. Host mode, isochronous transfers and suspend are not modelled.
 *
 * Register layout from Little Kernel (platform/msm_shared/hsusb.h) and the
 * mainline Linux driver (drivers/usb/chipidea).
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

#define BUS_RESET_MS            10
#define BUS_RECOVERY_MS         10

enum {
    BUS_IDLE,
    BUS_RESETTING,
    BUS_RECOVERING,
    BUS_READY,
};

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

/* Returns true if anything happened */
static bool udc_pump_control(MsmCiUdcState *s)
{
    UsbipUrb *urb = QTAILQ_FIRST(&s->usb.urbs[0]);
    uint32_t size = 0;
    int error = 0;

    if (!urb) {
        return false;
    }
    if (s->usb.ctrl_stage == CTRL_IDLE) {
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
        s->usb.ctrl_stage = !urb->len ? CTRL_STATUS_IN :
                        urb->in ? CTRL_DATA_IN : CTRL_DATA_OUT;
        udc_raise(s, STS_UI);
        return true;
    }
    /* Nothing moves until the guest has taken the setup packet */
    if (*udc_reg(s, USB_ENDPTSETUPSTAT) & 1) {
        return false;
    }
    if (udc_stalled(s, 0) || udc_stalled(s, 1)) {
        s->usb.ctrl_stage = CTRL_IDLE;
        usbip_export_complete(&s->usb, urb, USBIP_EPIPE);
        return true;
    }

    switch (s->usb.ctrl_stage) {
    case CTRL_DATA_IN:
        if (!udc_packet(s, 1, urb, &size, &error)) {
            return false;
        }
        if (error) {
            break;
        }
        if (urb->done == urb->len ||
            size < QH_MAXPKT(udc_ldl(udc_qh(s, 1) + QH_CONFIG))) {
            s->usb.ctrl_stage = CTRL_STATUS_OUT;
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
            s->usb.ctrl_stage = CTRL_STATUS_IN;
        }
        return true;
    case CTRL_STATUS_IN:
    case CTRL_STATUS_OUT: {
        int p = s->usb.ctrl_stage == CTRL_STATUS_IN;

        if (!s->pipe[p].primed) {
            return false;
        }
        udc_td_retire(s, p);
        break;
    }
    }
    s->usb.ctrl_stage = CTRL_IDLE;
    usbip_export_complete(&s->usb, urb, error);
    return true;
}

static bool udc_pump_pipe(MsmCiUdcState *s, int p)
{
    UsbipUrb *urb = QTAILQ_FIRST(&s->usb.urbs[p]);
    uint32_t maxpkt, size = 0;
    int error = 0;

    if (!urb) {
        return false;
    }
    if (udc_stalled(s, p)) {
        usbip_export_complete(&s->usb, urb, USBIP_EPIPE);
        return true;
    }
    maxpkt = QH_MAXPKT(udc_ldl(udc_qh(s, p) + QH_CONFIG));
    if (!udc_packet(s, p, urb, &size, &error)) {
        return false;
    }
    if (error) {
        usbip_export_complete(&s->usb, urb, error);
    } else if (urb->done == urb->len) {
        if (urb->zero_packet && size == maxpkt) {
            urb->zero_packet = false;
        } else {
            usbip_export_complete(&s->usb, urb, 0);
        }
    } else if (urb->in && size < maxpkt) {
        usbip_export_complete(&s->usb, urb, 0);
    }
    return true;
}

static bool udc_step(void *opaque)
{
    MsmCiUdcState *s = opaque;
    bool progress = false;

    if (s->bus_state == BUS_READY && udc_running(s)) {
        progress = udc_pump_control(s);
        for (int p = 2; p < ARRAY_SIZE(s->pipe); p++) {
            progress |= udc_pump_pipe(s, p);
        }
    }
    return progress;
}

static void udc_bus_reset(void *opaque)
{
    MsmCiUdcState *s = opaque;

    usbip_export_drop_urbs(&s->usb);
    s->bus_state = BUS_RESETTING;
    *udc_reg(s, USB_DEVICEADDR) = 0;
    *udc_reg(s, USB_PORTSC) &= ~PORTSC_STATUS;
    udc_raise(s, STS_URI);
    timer_mod(s->bus_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) +
                            BUS_RESET_MS);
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
        usbip_export_enumerate(&s->usb);
    }
}

static bool udc_connected(void *opaque)
{
    MsmCiUdcState *s = opaque;

    return udc_running(s) && s->cable;
}

static void udc_host_gone(void *opaque, bool was_imported)
{
    MsmCiUdcState *s = opaque;

    timer_del(s->bus_timer);
    if (was_imported && udc_running(s)) {
        udc_raise(s, STS_SLI);
    }
    s->bus_state = BUS_IDLE;
}

static const UsbipExportOps udc_export_ops = {
    .name = TYPE_MSM_CI_UDC,
    .connected = udc_connected,
    .bus_reset = udc_bus_reset,
    .step = udc_step,
    .host_gone = udc_host_gone,
};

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
        usbip_export_detach(&MSM_CI_UDC(obj)->usb);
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
        usbip_export_detach(&s->usb);
    }
    usbip_export_pump(&s->usb);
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

    usbip_export_detach(&s->usb);
    udc_reset_regs(s);
    memset(s->ulpi, 0, sizeof(s->ulpi));
}

static void udc_realize(DeviceState *dev, Error **errp)
{
    MsmCiUdcState *s = MSM_CI_UDC(dev);

    usbip_export_realize(&s->usb);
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
    usbip_export_init(&s->usb, &udc_export_ops, s);
}

static void udc_finalize(Object *obj)
{
    MsmCiUdcState *s = MSM_CI_UDC(obj);

    usbip_export_finalize(&s->usb);
    timer_free(s->bus_timer);
}

static const Property udc_properties[] = {
    DEFINE_PROP_CHR("chardev", MsmCiUdcState, usb.chr),
};

/*
 * The connection to a USB/IP client cannot be moved: the guest finds the
 * cable unplugged.
 */
static int udc_post_load(void *opaque, int version_id)
{
    MsmCiUdcState *s = opaque;

    usbip_export_loaded(&s->usb, s->saved_imported);
    return 0;
}

static int udc_pre_save(void *opaque)
{
    MsmCiUdcState *s = opaque;

    s->saved_imported = s->usb.imported;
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

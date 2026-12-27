/*
 * Qualcomm SDCC4 SD/eMMC controller: vendor wrapper around SDHCI
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * QEMU's SDHCI model does the standard work. This adds the registers around
 * it: the core block with the power request handshake, the delay line (DLL),
 * and automatic CMD23, which the generic model lacks.
 *
 * The core block also has the older programming interface of the ARM PL180
 * family (MCI), on the same card bus. The Redmi 2's SBL1 uses it. It works
 * with polling only here: no interrupts and no DMA.
 *
 * Register layout from Little Kernel (platform/msm_shared/sdhci_msm.c) and
 * the mainline Linux drivers (drivers/mmc/host/sdhci-msm.c and mmci.h).
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/sd/msm_sdhci.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/module.h"

/*
 * 200 MHz base clock, 8-bit bus, ADMA2, SDMA, high speed, 3.0 V. Not
 * confirmed against hardware. SDMA is there because the generic model ignores
 * the DMA enable bit without it, even for ADMA2.
 */
#define SDHCI_CAPABILITIES      0x326dc8b2

/* Core registers */
#define CORE_POWER              0x00
#define CORE_POWER_SW_RST       BIT(7)
#define MCI_ARGUMENT            0x08
#define MCI_COMMAND             0x0c
#define MCI_RESPCMD             0x10
#define MCI_RESPONSE0           0x14
#define MCI_DATALENGTH          0x28
#define MCI_DATACTRL            0x2c
#define MCI_DATACNT             0x30
#define MCI_STATUS              0x34
#define MCI_CLEAR               0x38
#define CORE_MCI_VERSION        0x50
#define MCI_FIFO                0x80
#define MCI_FIFO_END            0xc0
#define CORE_PWRCTL_STATUS      0xdc
#define CORE_PWRCTL_MASK        0xe0
#define CORE_PWRCTL_CLEAR       0xe4
#define CORE_PWRCTL_CTL         0xe8

#define MCI_COMMAND_INDEX       0x3f
#define MCI_COMMAND_RESPONSE    BIT(6)
#define MCI_COMMAND_LONGRSP     BIT(7)
#define MCI_COMMAND_ENABLE      BIT(10)
#define MCI_COMMAND_PROGENA     BIT(11)

#define MCI_DATACTRL_ENABLE     BIT(0)
#define MCI_DATACTRL_READ       BIT(1)

#define MCI_CMDTIMEOUT          BIT(2)
#define MCI_CMDRESPEND          BIT(6)
#define MCI_CMDSENT             BIT(7)
#define MCI_DATAEND             BIT(8)
#define MCI_DATABLOCKEND        BIT(10)
#define MCI_TXACTIVE            BIT(12)
#define MCI_RXACTIVE            BIT(13)
#define MCI_TXFIFOHALFEMPTY     BIT(14)
#define MCI_RXFIFOHALFFULL      BIT(15)
#define MCI_TXFIFOEMPTY         BIT(18)
#define MCI_RXFIFOEMPTY         BIT(19)
#define MCI_RXDATAAVLBL         BIT(21)
#define MCI_PROGDONE            BIT(23)
#define MCI_FIFO_HALF_SIZE      32

/* The exact minor versions are not confirmed */
#define MCI_VERSION             0x10000034
#define MCI_VERSION_5           0x1000006b

/* Where version 5 has the registers; the others are at vendor registers */
#define V5_VENDOR               0x200
#define V5_PWRCTL_STATUS        0x240
#define V5_PWRCTL_CTL           0x24c
#define V5_DLL_CONFIG_2         0x254
#define V5_VERSION              0x318

#define PWR_BUS_OFF             BIT(0)
#define PWR_BUS_ON              BIT(1)
#define PWR_IO_LOW              BIT(2)
#define PWR_IO_HIGH             BIT(3)

/* Standard registers that need extra work */
#define STD_TRANSFER_MODE       0x0c
#define STD_COMMAND             0x0e
#define STD_POWER_CONTROL       0x29
#define STD_SOFTWARE_RESET      0x2f
#define STD_HOST_CONTROL2       0x3e

#define TRANSFER_AUTO_CMD23     BIT(3)
#define COMMAND_DATA            BIT(5)
#define POWER_CONTROL_ON        BIT(0)
#define SOFTWARE_RESET_ALL      BIT(0)
#define HOST_CONTROL2_1V8       BIT(3)

/* Vendor registers, relative to their block */
#define VENDOR_DLL_CONFIG       0x00
#define DLL_CONFIG_EN           BIT(16)
#define DLL_CONFIG_PDN          BIT(29)
#define DLL_CONFIG_RST          BIT(30)
#define VENDOR_DLL_STATUS       0x08
#define DLL_STATUS_LOCK         BIT(7)
#define DLL_STATUS_DDR_LOCK     BIT(11)
#define VENDOR_DLL_CONFIG_2     0xb4
#define DLL_CONFIG_2_DDR_CAL_EN BIT(0)

static void msm_sdhci_update_pwr_irq(MsmSdhciState *s)
{
    qemu_set_irq(s->pwr_irq, s->pwr_pending &&
                 (s->pwr_status & s->core[CORE_PWRCTL_MASK / 4]));
}

/* The controller asks software to switch the supply and waits for an answer */
static void msm_sdhci_power_request(MsmSdhciState *s, uint32_t request)
{
    s->pwr_status |= request;
    s->pwr_pending = true;
    msm_sdhci_update_pwr_irq(s);
}

static bool mci_reading(MsmSdhciState *s)
{
    uint32_t ctrl = s->core[MCI_DATACTRL / 4];

    return (ctrl & MCI_DATACTRL_ENABLE) && (ctrl & MCI_DATACTRL_READ) &&
           s->core[MCI_DATACNT / 4] && sdbus_data_ready(&s->sdhci.sdbus);
}

static bool mci_writing(MsmSdhciState *s)
{
    uint32_t ctrl = s->core[MCI_DATACTRL / 4];

    return (ctrl & MCI_DATACTRL_ENABLE) && !(ctrl & MCI_DATACTRL_READ) &&
           s->core[MCI_DATACNT / 4] && sdbus_receive_ready(&s->sdhci.sdbus);
}

/* The card's data goes straight through, so the FIFO never fills up */
static uint32_t mci_status(MsmSdhciState *s)
{
    uint32_t val = s->core[MCI_STATUS / 4];

    if (mci_reading(s)) {
        val |= MCI_RXACTIVE | MCI_RXDATAAVLBL;
        if (s->core[MCI_DATACNT / 4] >= MCI_FIFO_HALF_SIZE) {
            val |= MCI_RXFIFOHALFFULL;
        }
    } else {
        val |= MCI_RXFIFOEMPTY;
    }
    if (mci_writing(s)) {
        val |= MCI_TXACTIVE | MCI_TXFIFOHALFEMPTY;
    }
    return val | MCI_TXFIFOEMPTY;
}

static void mci_count(MsmSdhciState *s, uint32_t done)
{
    s->core[MCI_DATACNT / 4] -= done;
    if (!s->core[MCI_DATACNT / 4]) {
        s->core[MCI_STATUS / 4] |= MCI_DATAEND | MCI_DATABLOCKEND;
    }
}

static uint32_t mci_fifo_read(MsmSdhciState *s)
{
    uint8_t buf[4] = {};
    uint32_t len = MIN(4, s->core[MCI_DATACNT / 4]);

    if (mci_reading(s)) {
        sdbus_read_data(&s->sdhci.sdbus, buf, len);
        mci_count(s, len);
    }
    return ldl_le_p(buf);
}

static void mci_fifo_write(MsmSdhciState *s, uint32_t value)
{
    uint8_t buf[4];
    uint32_t len = MIN(4, s->core[MCI_DATACNT / 4]);

    if (mci_writing(s)) {
        stl_le_p(buf, value);
        sdbus_write_data(&s->sdhci.sdbus, buf, len);
        mci_count(s, len);
    }
}

static void mci_command(MsmSdhciState *s, uint32_t value)
{
    SDRequest req = {
        .cmd = value & MCI_COMMAND_INDEX,
        .arg = s->core[MCI_ARGUMENT / 4],
    };
    uint32_t *status = &s->core[MCI_STATUS / 4];
    uint8_t resp[16];
    size_t len;

    if (!(value & MCI_COMMAND_ENABLE)) {
        return;
    }
    len = sdbus_do_command(&s->sdhci.sdbus, &req, resp, sizeof(resp));
    if (!(value & MCI_COMMAND_RESPONSE)) {
        *status |= MCI_CMDSENT;
    } else if (len != (value & MCI_COMMAND_LONGRSP ? 16 : 4)) {
        *status |= MCI_CMDTIMEOUT;
        return;
    } else {
        s->core[MCI_RESPCMD / 4] = req.cmd;
        for (int i = 0; i < len / 4; i++) {
            s->core[MCI_RESPONSE0 / 4 + i] = ldl_be_p(resp + 4 * i);
        }
        *status |= MCI_CMDRESPEND;
    }
    if (value & MCI_COMMAND_PROGENA) {
        *status |= MCI_PROGDONE;
    }
}

static uint64_t msm_sdhci_core_read(MsmSdhciState *s, hwaddr addr)
{
    switch (addr) {
    case CORE_MCI_VERSION:
        return s->version5 ? MCI_VERSION_5 : MCI_VERSION;
    case CORE_PWRCTL_STATUS:
        return s->pwr_status;
    case CORE_PWRCTL_CLEAR:
    case MCI_CLEAR:
        return 0;
    case MCI_STATUS:
        return mci_status(s);
    case MCI_FIFO ... MCI_FIFO_END - 4:
        return mci_fifo_read(s);
    }
    return s->core[addr / 4];
}

static void msm_sdhci_core_write(MsmSdhciState *s, hwaddr addr, uint32_t value)
{
    switch (addr) {
    case CORE_POWER:
        value &= ~CORE_POWER_SW_RST;
        break;
    case MCI_COMMAND:
        mci_command(s, value);
        break;
    case MCI_DATACTRL:
        if (value & MCI_DATACTRL_ENABLE) {
            s->core[MCI_DATACNT / 4] = s->core[MCI_DATALENGTH / 4];
        }
        break;
    case MCI_CLEAR:
        s->core[MCI_STATUS / 4] &= ~value;
        return;
    case MCI_FIFO ... MCI_FIFO_END - 4:
        mci_fifo_write(s, value);
        return;
    case CORE_PWRCTL_CLEAR:
        s->pwr_status &= ~value;
        break;
    case CORE_PWRCTL_CTL:
        /*
         * LK only writes the answer here and never clears the status, so
         * the answer alone has to lower the interrupt.
         */
        s->pwr_pending = false;
        break;
    case MCI_RESPCMD ... MCI_RESPONSE0 + 12:
    case MCI_DATACNT:
    case MCI_STATUS:
    case CORE_MCI_VERSION:
    case CORE_PWRCTL_STATUS:
        return;
    }
    s->core[addr / 4] = value;
    msm_sdhci_update_pwr_irq(s);
}

static uint64_t msm_sdhci_vendor_read(MsmSdhciState *s, hwaddr addr)
{
    uint32_t dll = s->vendor[VENDOR_DLL_CONFIG / 4];
    uint32_t val = s->vendor[addr / 4];

    if (addr == VENDOR_DLL_STATUS) {
        val = 0;
        if ((dll & DLL_CONFIG_EN) &&
            !(dll & (DLL_CONFIG_PDN | DLL_CONFIG_RST))) {
            val |= DLL_STATUS_LOCK;
        }
        if (s->vendor[VENDOR_DLL_CONFIG_2 / 4] & DLL_CONFIG_2_DDR_CAL_EN) {
            val |= DLL_STATUS_DDR_LOCK;
        }
    }
    return val;
}

/* The generic model does not send CMD23 itself, so do it here */
static void msm_sdhci_auto_cmd23(MsmSdhciState *s, uint16_t cmd)
{
    SDRequest req = { .cmd = 23, .arg = s->sdhci.sdmasysad };
    uint8_t resp[16];

    if ((s->transfer_mode & TRANSFER_AUTO_CMD23) && (cmd & COMMAND_DATA) &&
        sdbus_do_command(&s->sdhci.sdbus, &req, resp, sizeof(resp)) != 4) {
        qemu_log_mask(LOG_GUEST_ERROR, "%s: card rejected automatic CMD23\n",
                      TYPE_MSM_SDHCI);
    }
}

static void msm_sdhci_std_write(MsmSdhciState *s, hwaddr addr, uint64_t value,
                                unsigned size, MemTxAttrs attrs)
{
    bool was_1v8 = s->sdhci.hostctl2 & HOST_CONTROL2_1V8;
    bool is_1v8;

    if (addr == STD_TRANSFER_MODE) {
        s->transfer_mode = value;
        if (size == 4) {
            msm_sdhci_auto_cmd23(s, value >> 16);
        }
    } else if (addr == STD_COMMAND) {
        msm_sdhci_auto_cmd23(s, value);
    }

    memory_region_dispatch_write(&s->sdhci.iomem, addr, value,
                                 size_memop(size) | MO_LE, attrs);

    is_1v8 = s->sdhci.hostctl2 & HOST_CONTROL2_1V8;
    if (addr <= STD_POWER_CONTROL && addr + size > STD_POWER_CONTROL) {
        /* The generic model refuses power without a card; hardware asks */
        bool on = (value >> (STD_POWER_CONTROL - addr) * 8) & POWER_CONTROL_ON;

        if (on != s->bus_on) {
            s->bus_on = on;
            msm_sdhci_power_request(s, on ? PWR_BUS_ON : PWR_BUS_OFF);
        }
    }
    if (addr <= STD_SOFTWARE_RESET && addr + size > STD_SOFTWARE_RESET &&
        ((value >> (STD_SOFTWARE_RESET - addr) * 8) & SOFTWARE_RESET_ALL) &&
        s->bus_on) {
        s->bus_on = false;
        msm_sdhci_power_request(s, PWR_BUS_OFF);
    }
    if (addr <= STD_HOST_CONTROL2 && addr + size > STD_HOST_CONTROL2 &&
        is_1v8 != was_1v8) {
        msm_sdhci_power_request(s, is_1v8 ? PWR_IO_LOW : PWR_IO_HIGH);
    }
}

/* Where a register of version 5 is in the older layout, or false */
static bool msm_sdhci_v5_address(hwaddr *addr)
{
    hwaddr rest = *addr & 3, reg = *addr & ~3;

    if (reg < MSM_SDHCI_STD_SIZE) {
        reg += MSM_SDHCI_CORE_SIZE;
    } else if (reg >= V5_PWRCTL_STATUS && reg <= V5_PWRCTL_CTL) {
        reg += CORE_PWRCTL_STATUS - V5_PWRCTL_STATUS;
    } else if (reg == V5_VERSION) {
        reg = CORE_MCI_VERSION;
    } else if (reg >= V5_VENDOR && reg < V5_VENDOR + MSM_SDHCI_VENDOR_SIZE) {
        if (reg == V5_DLL_CONFIG_2) {
            reg = V5_VENDOR + VENDOR_DLL_CONFIG_2;
        }
        reg += MSM_SDHCI_CORE_SIZE + MSM_SDHCI_STD_SIZE - V5_VENDOR;
    } else {
        return false;
    }
    *addr = reg + rest;
    return true;
}

static MemTxResult msm_sdhci_read(void *opaque, hwaddr addr, uint64_t *data,
                                  unsigned size, MemTxAttrs attrs)
{
    MsmSdhciState *s = opaque;
    uint64_t val;

    if (s->version5 && !msm_sdhci_v5_address(&addr)) {
        *data = 0;
        return MEMTX_OK;
    }
    if (addr >= MSM_SDHCI_CORE_SIZE &&
        addr < MSM_SDHCI_CORE_SIZE + MSM_SDHCI_STD_SIZE) {
        return memory_region_dispatch_read(&s->sdhci.iomem,
                                           addr - MSM_SDHCI_CORE_SIZE, data,
                                           size_memop(size) | MO_LE, attrs);
    }
    if (addr < MSM_SDHCI_CORE_SIZE) {
        val = msm_sdhci_core_read(s, addr & ~3);
    } else {
        val = msm_sdhci_vendor_read(s, (addr & ~3) - MSM_SDHCI_CORE_SIZE -
                                       MSM_SDHCI_STD_SIZE);
    }
    *data = extract64(val, (addr & 3) * 8, size * 8);
    return MEMTX_OK;
}

static MemTxResult msm_sdhci_write(void *opaque, hwaddr addr, uint64_t value,
                                   unsigned size, MemTxAttrs attrs)
{
    MsmSdhciState *s = opaque;

    if (s->version5 && !msm_sdhci_v5_address(&addr)) {
        return MEMTX_OK;
    }
    if (addr >= MSM_SDHCI_CORE_SIZE &&
        addr < MSM_SDHCI_CORE_SIZE + MSM_SDHCI_STD_SIZE) {
        msm_sdhci_std_write(s, addr - MSM_SDHCI_CORE_SIZE, value, size, attrs);
    } else if (addr < MSM_SDHCI_CORE_SIZE) {
        if (size != 4) {
            /* Linux acknowledges power requests with single byte writes */
            uint32_t old = (addr & ~3) == CORE_PWRCTL_CLEAR ||
                           (addr & ~3) == MCI_CLEAR ? 0 : s->core[addr / 4];

            value = deposit32(old, (addr & 3) * 8, size * 8, value);
            addr &= ~3;
        }
        msm_sdhci_core_write(s, addr, value);
    } else if (size != 4) {
        return MEMTX_ERROR;
    } else {
        s->vendor[(addr - MSM_SDHCI_CORE_SIZE - MSM_SDHCI_STD_SIZE) / 4] =
            value;
    }
    return MEMTX_OK;
}

static const MemoryRegionOps msm_sdhci_ops = {
    .read_with_attrs = msm_sdhci_read,
    .write_with_attrs = msm_sdhci_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
};

static void msm_sdhci_reset_hold(Object *obj, ResetType type)
{
    MsmSdhciState *s = MSM_SDHCI(obj);

    memset(s->core, 0, sizeof(s->core));
    memset(s->vendor, 0, sizeof(s->vendor));
    s->pwr_status = 0;
    s->transfer_mode = 0;
    s->pwr_pending = false;
    s->bus_on = false;
    msm_sdhci_update_pwr_irq(s);
}

static void msm_sdhci_init(Object *obj)
{
    MsmSdhciState *s = MSM_SDHCI(obj);

    object_initialize_child(obj, "sdhci", &s->sdhci, TYPE_SYSBUS_SDHCI);
    memory_region_init_io(&s->iomem, obj, &msm_sdhci_ops, s, TYPE_MSM_SDHCI,
                          MSM_SDHCI_MMIO_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
}

static void msm_sdhci_realize(DeviceState *dev, Error **errp)
{
    MsmSdhciState *s = MSM_SDHCI(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    qdev_prop_set_uint8(DEVICE(&s->sdhci), "sd-spec-version", 3);
    qdev_prop_set_uint64(DEVICE(&s->sdhci), "capareg", s->capabilities);
    if (!sysbus_realize(SYS_BUS_DEVICE(&s->sdhci), errp)) {
        return;
    }
    sysbus_pass_irq(sbd, SYS_BUS_DEVICE(&s->sdhci));
    sysbus_init_irq(sbd, &s->pwr_irq);
}

static const Property msm_sdhci_properties[] = {
    DEFINE_PROP_BOOL("version5", MsmSdhciState, version5, false),
    DEFINE_PROP_UINT64("capabilities", MsmSdhciState, capabilities,
                       SDHCI_CAPABILITIES),
};

static const VMStateDescription vmstate_msm_sdhci = {
    .name = TYPE_MSM_SDHCI,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(core, MsmSdhciState, MSM_SDHCI_CORE_SIZE / 4),
        VMSTATE_UINT32_ARRAY(vendor, MsmSdhciState, MSM_SDHCI_VENDOR_SIZE / 4),
        VMSTATE_UINT32(pwr_status, MsmSdhciState),
        VMSTATE_UINT16(transfer_mode, MsmSdhciState),
        VMSTATE_BOOL(pwr_pending, MsmSdhciState),
        VMSTATE_BOOL(bus_on, MsmSdhciState),
        VMSTATE_END_OF_LIST()
    }
};

static void msm_sdhci_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->desc = "Qualcomm SDCC4 SD/eMMC controller";
    dc->realize = msm_sdhci_realize;
    dc->vmsd = &vmstate_msm_sdhci;
    device_class_set_props(dc, msm_sdhci_properties);
    rc->phases.hold = msm_sdhci_reset_hold;
}

static const TypeInfo msm_sdhci_types[] = {
    {
        .name = TYPE_MSM_SDHCI,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(MsmSdhciState),
        .instance_init = msm_sdhci_init,
        .class_init = msm_sdhci_class_init,
    },
};

DEFINE_TYPES(msm_sdhci_types)

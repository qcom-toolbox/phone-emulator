/*
 * Qualcomm Bus Access Manager (BAM) v1.7
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Descriptor-based DMA between memory and the peripheral it is built into,
 * in "system" mode. Command descriptors, which program the peripheral's
 * registers, are supported. BAM-to-BAM pipes and pipe locking are not.
 *
 * Registers from Little Kernel (platform/msm_shared/bam.c) and the Linux
 * driver (drivers/dma/qcom/bam_dma.c).
 */

#include "qemu/osdep.h"
#include "hw/dma/qcom_bam.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "qemu/bitops.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "system/address-spaces.h"
#include "system/dma.h"

#define BAM_MMIO_SIZE           0x33000

#define BAM_CTRL                0x0000
#define CTRL_SW_RST             BIT(0)
#define CTRL_EN                 BIT(1)
#define BAM_DESC_CNT_TRSHLD     0x0008
#define BAM_IRQ_STTS            0x0014
#define BAM_IRQ_CLR             0x0018
#define BAM_IRQ_EN              0x001c
#define BAM_CNFG_BITS           0x007c
#define BAM_REVISION            0x1000
#define BAM_NUM_PIPES           0x1008
/* Where TrustZone looks whether buffers can be above 4 GiB */
#define NUM_PIPES_WIDE          BIT(14)
/* One page per execution environment */
#define BAM_IRQ_SRCS_EE         0x3000
#define BAM_IRQ_SRCS_MSK_EE     0x3004
#define BAM_IRQ_SRCS_UNMASKED   0x3008
/* TrustZone looks here, not in BAM_CTRL, to see whether the BAM is on */
#define BAM_EE_STATE            0x300c
#define EE_STATE_ENABLED        BIT(31)
#define BAM_NUM_EES             8

#define BAM_PIPES               0x13000
#define P_CTRL                  0x000
#define P_RST                   0x004
#define P_HALT                  0x008
#define P_IRQ_STTS              0x010
#define P_IRQ_CLR               0x014
#define P_IRQ_EN                0x018
#define P_SW_OFSTS              0x800
#define P_EVNT_REG              0x818
#define P_DESC_FIFO_ADDR        0x81c
#define P_FIFO_SIZES            0x820
#define P_DATA_FIFO_ADDR        0x824
#define P_EVNT_GEN_TRSHLD       0x828
#define P_EVNT_DEST_ADDR        0x82c

#define P_CTRL_EN               BIT(1)
#define P_CTRL_TO_MEMORY        BIT(3)

#define P_IRQ_PRCSD_DESC        BIT(0)
#define P_IRQ_TRNSFR_END        BIT(5)

#define DESC_SIZE               8
#define DESC_ADDR_HIGH          0xf     /* Bits 32 to 35, in byte 6 */
#define DESC_CMD                BIT(3)
#define CMD_ELEMENT_SIZE        16
#define CMD_READ                BIT(0)

static void bam_update_irq(QcomBamState *s)
{
    uint32_t srcs = 0, mask = 0;

    for (unsigned i = 0; i < s->num_pipes; i++) {
        srcs |= s->pipe[i].irq_stts & s->pipe[i].irq_en ? BIT(i) : 0;
    }
    for (unsigned i = 0; i < BAM_NUM_EES; i++) {
        mask |= s->srcs_msk[i];
    }
    qemu_set_irq(s->irq, !!(srcs & mask));
}

static uint32_t bam_srcs(QcomBamState *s)
{
    uint32_t srcs = 0;

    for (unsigned i = 0; i < s->num_pipes; i++) {
        srcs |= s->pipe[i].irq_stts & s->pipe[i].irq_en ? BIT(i) : 0;
    }
    return srcs;
}

/*
 * Register accesses of the peripheral, carried out from a list in memory. A
 * command has 24 bits of an address; the rest is that of the peripheral.
 */
static void bam_run_commands(QcomBamState *s, hwaddr addr, uint32_t len)
{
    AddressSpace *as = &address_space_memory;

    for (; len >= CMD_ELEMENT_SIZE; len -= CMD_ELEMENT_SIZE,
                                    addr += CMD_ELEMENT_SIZE) {
        uint32_t ce[4];
        hwaddr reg;

        dma_memory_read(as, addr, ce, sizeof(ce), MEMTXATTRS_UNSPECIFIED);
        reg = s->command_base | (le32_to_cpu(ce[0]) & 0xffffff);
        if (le32_to_cpu(ce[0]) >> 24 & CMD_READ) {
            uint32_t val = address_space_ldl_le(as, reg,
                                                MEMTXATTRS_UNSPECIFIED, NULL);

            stl_le_dma(as, le32_to_cpu(ce[1]), val, MEMTXATTRS_UNSPECIFIED);
        } else {
            uint32_t mask = le32_to_cpu(ce[2]);
            uint32_t val = le32_to_cpu(ce[1]) & mask;

            if (mask != UINT32_MAX) {
                val |= address_space_ldl_le(as, reg, MEMTXATTRS_UNSPECIFIED,
                                            NULL) & ~mask;
            }
            address_space_stl_le(as, reg, val, MEMTXATTRS_UNSPECIFIED, NULL);
        }
    }
}

/* Process one descriptor; false if the pipe has to wait */
static bool bam_step(QcomBamState *s, unsigned n)
{
    AddressSpace *as = &address_space_memory;
    QcomBamPipe *p = &s->pipe[n];
    uint8_t desc[DESC_SIZE];
    hwaddr addr;
    uint32_t len;
    uint8_t flags;
    g_autofree uint8_t *buf = NULL;

    if (!(p->ctrl & P_CTRL_EN) || p->head == p->tail || !p->fifo_size) {
        return false;
    }
    dma_memory_read(as, p->fifo_addr + p->head, desc, sizeof(desc),
                    MEMTXATTRS_UNSPECIFIED);
    addr = (uint32_t)ldl_le_p(desc);
    if (s->wide_addresses) {
        addr |= (hwaddr)(desc[6] & DESC_ADDR_HIGH) << 32;
    }
    len = lduw_le_p(desc + 4);
    flags = desc[7];

    if (flags & DESC_CMD) {
        bam_run_commands(s, addr, len);
    } else if (!s->client[n]) {
        return false;
    } else if (p->ctrl & P_CTRL_TO_MEMORY) {
        bool eot = false;
        int got;

        buf = g_malloc0(len);
        got = s->client[n]->read(s->opaque[n], n, buf, len, &eot);
        if (got < 0) {
            return false;
        }
        dma_memory_write(as, addr, buf, got, MEMTXATTRS_UNSPECIFIED);
        stw_le_p(desc + 4, got);
        if (eot) {
            desc[7] |= QCOM_BAM_DESC_EOT;
            flags |= QCOM_BAM_DESC_EOT;
        }
        dma_memory_write(as, p->fifo_addr + p->head, desc, sizeof(desc),
                         MEMTXATTRS_UNSPECIFIED);
    } else {
        buf = g_malloc(len);
        dma_memory_read(as, addr, buf, len, MEMTXATTRS_UNSPECIFIED);
        if (!s->client[n]->write(s->opaque[n], n, buf, len, flags)) {
            return false;
        }
    }
    p->head = (p->head + DESC_SIZE) % p->fifo_size;
    if (flags & QCOM_BAM_DESC_INT) {
        p->irq_stts |= P_IRQ_PRCSD_DESC;
    }
    if (flags & QCOM_BAM_DESC_EOT) {
        p->irq_stts |= P_IRQ_TRNSFR_END;
    }
    return true;
}

void qcom_bam_kick(QcomBamState *s)
{
    bool progress;

    if (s->busy) {
        return;
    }
    s->busy = true;
    do {
        progress = false;
        for (unsigned i = 0; i < s->num_pipes; i++) {
            progress |= bam_step(s, i);
        }
    } while (progress);
    s->busy = false;
    bam_update_irq(s);
}

void qcom_bam_set_pipe_client(QcomBamState *s, unsigned first, unsigned count,
                              const QcomBamClient *client, void *opaque)
{
    assert(first + count <= QCOM_BAM_MAX_PIPES);
    for (unsigned i = first; i < first + count; i++) {
        s->client[i] = client;
        s->opaque[i] = opaque;
    }
}

void qcom_bam_set_client(QcomBamState *s, const QcomBamClient *client,
                         void *opaque)
{
    qcom_bam_set_pipe_client(s, 0, QCOM_BAM_MAX_PIPES, client, opaque);
}

static uint64_t bam_read(void *opaque, hwaddr addr, unsigned size)
{
    QcomBamState *s = opaque;

    if (addr >= BAM_PIPES) {
        unsigned n = (addr - BAM_PIPES) >> 12;
        QcomBamPipe *p = &s->pipe[n % QCOM_BAM_MAX_PIPES];

        if (n >= s->num_pipes) {
            return 0;
        }
        switch (addr & 0xfff) {
        case P_CTRL:
            return p->ctrl;
        case P_IRQ_STTS:
            return p->irq_stts;
        case P_IRQ_EN:
            return p->irq_en;
        case P_SW_OFSTS:
            return p->head;
        case P_EVNT_REG:
            return p->tail;
        case P_DESC_FIFO_ADDR:
            return p->fifo_addr;
        case P_FIFO_SIZES:
            return p->fifo_size;
        case P_DATA_FIFO_ADDR ... P_EVNT_DEST_ADDR:
            return p->misc[((addr & 0xfff) - P_DATA_FIFO_ADDR) / 4];
        }
        return 0;
    }
    if (addr >= BAM_IRQ_SRCS_EE &&
        addr < BAM_IRQ_SRCS_EE + BAM_NUM_EES * 0x1000) {
        unsigned ee = (addr - BAM_IRQ_SRCS_EE) >> 12;

        switch (addr & 0xfff) {
        case 0:
            return bam_srcs(s) & s->srcs_msk[ee];
        case 4:
            return s->srcs_msk[ee];
        case BAM_IRQ_SRCS_UNMASKED & 0xfff:
            return bam_srcs(s);
        case BAM_EE_STATE & 0xfff:
            return s->ctrl & CTRL_EN ? EE_STATE_ENABLED : 0;
        }
        return 0;
    }
    switch (addr) {
    case BAM_CTRL:
        return s->ctrl;
    case BAM_DESC_CNT_TRSHLD:
        return s->threshold;
    case BAM_IRQ_EN:
        return s->irq_en;
    case BAM_CNFG_BITS:
        return s->cnfg_bits;
    case BAM_REVISION:
        return BAM_NUM_EES / 2 << 8 | 0x17;
    case BAM_NUM_PIPES:
        return s->num_pipes | (s->wide_addresses ? NUM_PIPES_WIDE : 0);
    }
    return 0;
}

static void bam_pipe_reset(QcomBamPipe *p)
{
    memset(p, 0, sizeof(*p));
}

static void bam_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    QcomBamState *s = opaque;

    if (addr >= BAM_PIPES) {
        unsigned n = (addr - BAM_PIPES) >> 12;
        QcomBamPipe *p = &s->pipe[n % QCOM_BAM_MAX_PIPES];

        if (n >= s->num_pipes) {
            return;
        }
        switch (addr & 0xfff) {
        case P_CTRL:
            p->ctrl = value;
            break;
        case P_RST:
            if (value & 1) {
                bam_pipe_reset(p);
            }
            break;
        case P_IRQ_CLR:
            p->irq_stts &= ~value;
            break;
        case P_IRQ_EN:
            p->irq_en = value;
            break;
        case P_EVNT_REG:
            p->tail = value & 0xffff;
            break;
        case P_DESC_FIFO_ADDR:
            p->fifo_addr = value;
            break;
        case P_FIFO_SIZES:
            p->fifo_size = value & 0xffff;
            break;
        case P_DATA_FIFO_ADDR ... P_EVNT_DEST_ADDR:
            p->misc[((addr & 0xfff) - P_DATA_FIFO_ADDR) / 4] = value;
            break;
        }
        qcom_bam_kick(s);
        return;
    }
    if (addr >= BAM_IRQ_SRCS_EE &&
        addr < BAM_IRQ_SRCS_EE + BAM_NUM_EES * 0x1000) {
        if ((addr & 0xfff) == 4) {
            s->srcs_msk[(addr - BAM_IRQ_SRCS_EE) >> 12] = value;
            bam_update_irq(s);
        }
        return;
    }
    switch (addr) {
    case BAM_CTRL:
        if (value & CTRL_SW_RST) {
            for (unsigned i = 0; i < s->num_pipes; i++) {
                bam_pipe_reset(&s->pipe[i]);
            }
        }
        s->ctrl = value;
        break;
    case BAM_DESC_CNT_TRSHLD:
        s->threshold = value;
        break;
    case BAM_IRQ_EN:
        s->irq_en = value;
        break;
    case BAM_CNFG_BITS:
        s->cnfg_bits = value;
        break;
    }
    bam_update_irq(s);
}

static const MemoryRegionOps bam_ops = {
    .read = bam_read,
    .write = bam_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static void bam_reset_hold(Object *obj, ResetType type)
{
    QcomBamState *s = QCOM_BAM(obj);

    s->ctrl = 0;
    s->threshold = 0;
    s->cnfg_bits = 0;
    s->irq_en = 0;
    memset(s->srcs_msk, 0, sizeof(s->srcs_msk));
    for (unsigned i = 0; i < ARRAY_SIZE(s->pipe); i++) {
        bam_pipe_reset(&s->pipe[i]);
    }
}

static void bam_init(Object *obj)
{
    QcomBamState *s = QCOM_BAM(obj);

    memory_region_init_io(&s->iomem, obj, &bam_ops, s, TYPE_QCOM_BAM,
                          BAM_MMIO_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

static void bam_realize(DeviceState *dev, Error **errp)
{
    QcomBamState *s = QCOM_BAM(dev);

    s->num_pipes = MIN(s->num_pipes, QCOM_BAM_MAX_PIPES);
    memory_region_set_size(&s->iomem, BAM_PIPES + s->num_pipes * 0x1000);
}

static const Property bam_properties[] = {
    DEFINE_PROP_UINT32("num-pipes", QcomBamState, num_pipes, 8),
    DEFINE_PROP_UINT32("command-base", QcomBamState, command_base, 0),
    DEFINE_PROP_BOOL("wide-addresses", QcomBamState, wide_addresses, false),
};

static const VMStateDescription vmstate_bam_pipe = {
    .name = "qcom-bam/pipe",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(ctrl, QcomBamPipe),
        VMSTATE_UINT32(irq_stts, QcomBamPipe),
        VMSTATE_UINT32(irq_en, QcomBamPipe),
        VMSTATE_UINT32(head, QcomBamPipe),
        VMSTATE_UINT32(tail, QcomBamPipe),
        VMSTATE_UINT32(fifo_addr, QcomBamPipe),
        VMSTATE_UINT32(fifo_size, QcomBamPipe),
        VMSTATE_UINT32_ARRAY(misc, QcomBamPipe, 4),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_bam = {
    .name = TYPE_QCOM_BAM,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(ctrl, QcomBamState),
        VMSTATE_UINT32(threshold, QcomBamState),
        VMSTATE_UINT32(cnfg_bits, QcomBamState),
        VMSTATE_UINT32(irq_en, QcomBamState),
        VMSTATE_UINT32_ARRAY(srcs_msk, QcomBamState, 8),
        VMSTATE_STRUCT_ARRAY(pipe, QcomBamState, QCOM_BAM_MAX_PIPES, 1,
                             vmstate_bam_pipe, QcomBamPipe),
        VMSTATE_END_OF_LIST()
    }
};

static void bam_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->desc = "Qualcomm Bus Access Manager";
    dc->realize = bam_realize;
    dc->vmsd = &vmstate_bam;
    device_class_set_props(dc, bam_properties);
    rc->phases.hold = bam_reset_hold;
}

static const TypeInfo bam_types[] = {
    {
        .name = TYPE_QCOM_BAM,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(QcomBamState),
        .instance_init = bam_init,
        .class_init = bam_class_init,
    },
};

DEFINE_TYPES(bam_types)

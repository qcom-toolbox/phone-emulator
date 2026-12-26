/*
 * Qualcomm Adreno 306 graphics processor: command processor
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Takes commands from the ring and from indirect buffers, writes registers
 * and memory, waits, and raises interrupts, so that drivers see their work
 * complete in order. Drawing itself is in msm_a3xx_draw.c. All of this happens
 * in a thread of its own, so that the rest of the machine continues meanwhile.
 *
 * Compute shaders are ignored: only the start-up code of the Linux driver, for
 * its own use, has been seen to run them.
 *
 * The microcode is accepted but not run. Its command set, "PM4", and the
 * registers are from the Freedreno project's documentation (a3xx.xml and
 * adreno_pm4.xml in Mesa) and from Qualcomm's Linux driver.
 */

#include "qemu/osdep.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/display/msm_a3xx.h"
#include "migration/vmstate.h"
#include "msm_a3xx_internal.h"
#include "qapi/error.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qemu/memalign.h"
#include "qemu/module.h"
#include "qemu/rcu.h"
#include "qemu/timer.h"
#include "system/address-spaces.h"
#include "system/dma.h"
#include "system/runstate.h"

/* Registers, as numbers of 32-bit words like in the commands */
#define RBBM_SW_RESET_CMD       0x018
#define RBBM_STATUS             0x030
#define   RBBM_STATUS_BUSY          BIT(31)
#define RBBM_INT_SET_CMD        0x060
#define RBBM_INT_CLEAR_CMD      0x061
#define RBBM_INT_0_MASK         0x063
#define RBBM_INT_0_STATUS       0x064
#define CP_RB_BASE              0x1c0
#define CP_RB_CNTL              0x1c1
#define   RB_CNTL_SIZE(v)           (2u << extract32(v, 0, 6))
#define   RB_CNTL_NO_UPDATE         BIT(27)
#define CP_RB_RPTR_ADDR         0x1c3
#define CP_RB_RPTR              0x1c4
#define CP_RB_WPTR              0x1c5
#define CP_ME_CNTL              0x1f6
#define   ME_CNTL_HALT              BIT(28)

/* CP_INTERRUPT has its three sources in the top bits */
#define INT_CP_IB2_SHIFT        13
#define CP_INTERRUPT_SHIFT      29
#define INT_CACHE_FLUSH_TS      BIT(20)

/*
 * Undocumented. Linux waits for 1 after it let everything before finish, and
 * never writes it; here everything before has always finished.
 */
#define CP_WFI_PEND_CTR         0x1f5

/* Requests to stop memory accesses, and which of them are fulfilled */
#define VBIF_HALT_CTRL0         0x3800
#define VBIF_HALT_CTRL1         0x3801

/*
 * The SMMU's context bank for user memory can also be reached here. Linux
 * changes page tables this way, from the command stream. Inferred from the
 * registers it uses: TTBR0, TLBIALL, TLBSYNC and TLBSTATUS.
 */
#define SMMU_WINDOW             0x2800
#define SMMU_WINDOW_SIZE        0x400
#define SMMU_USER_BANK          0x309000

/* Where indirect buffers are and how many words they still have */
#define CP_IB1_BASE             0x458
#define CP_IB1_BUFSZ            0x459
#define CP_IB2_BASE             0x45a
#define CP_IB2_BUFSZ            0x45b

#define PKT_TYPE(h)             extract32(h, 30, 2)
#define PKT_COUNT(h)            (extract32(h, 16, 14) + 1)
#define PKT0_REG(h)             extract32(h, 0, 15)
#define PKT0_ONE_REG            BIT(15)
#define PKT3_OPCODE(h)          extract32(h, 8, 8)

#define CP_REG_RMW              0x21
#define CP_DRAW_INDX            0x22
#define CP_SET_CONSTANT         0x2d
#define   SET_CONSTANT_REGS         4
#define   SET_CONSTANT_BASE         0x2000
#define CP_LOAD_STATE           0x30
#define CP_DRAW_INDX_2          0x36
#define CP_INDIRECT_BUFFER_PFD  0x37
#define CP_WAIT_REG_MEM         0x3c
#define CP_MEM_WRITE            0x3d
#define CP_REG_TO_MEM           0x3e
#define CP_INDIRECT_BUFFER      0x3f
#define CP_INTERRUPT            0x40
#define CP_MEM_TO_REG           0x42
#define CP_COND_WRITE           0x45
#define CP_EVENT_WRITE          0x46
#define   EVENT_WRITE_INTERRUPT     BIT(31)
#define CP_WAIT_REG_EQ          0x52
#define CP_WAIT_REG_GTE         0x53
#define CP_REG_WR_NO_CTXT       0x78

#define COND_FUNCTION(v)        extract32(v, 0, 3)
#define COND_POLL_MEMORY        BIT(4)
#define COND_WRITE_MEMORY       BIT(8)

/* Do not keep the rest of the machine waiting for a long command stream */
#define WORDS_PER_RUN           0x8000
#define RETRY_NS                (50 * SCALE_US)

static void a3xx_update_irq(MsmA3xxState *s)
{
    qemu_set_irq(s->irq,
                 s->regs[RBBM_INT_0_STATUS] & s->regs[RBBM_INT_0_MASK]);
}

static uint32_t a3xx_mem_read(MsmA3xxState *s, uint32_t addr)
{
    uint32_t val = 0;

    ldl_le_dma(&s->dma_as, addr & ~3, &val, MEMTXATTRS_UNSPECIFIED);
    return val;
}

static void a3xx_mem_write(MsmA3xxState *s, uint32_t addr, uint32_t val)
{
    stl_le_dma(&s->dma_as, addr & ~3, val, MEMTXATTRS_UNSPECIFIED);
}

static void a3xx_reset_regs(MsmA3xxState *s)
{
    memset(s->regs, 0, MSM_A3XX_MMIO_SIZE);
    s->regs[CP_ME_CNTL] = ME_CNTL_HALT;
    s->level = 0;
    memset(s->ib, 0, sizeof(s->ib));
    s->resets++;
    s->kicked = false;
    timer_del(s->timer);
    a3xx_update_irq(s);
}

static void a3xx_kick(MsmA3xxState *s, int64_t delay)
{
    if (!timer_pending(s->timer)) {
        timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + delay);
    }
}

/* Where a register of the SMMU is on the bus; 0 for the processor's own */
static hwaddr a3xx_smmu_addr(MsmA3xxState *s, uint32_t reg)
{
    if (reg - SMMU_WINDOW < SMMU_WINDOW_SIZE) {
        return s->base + SMMU_USER_BANK + (reg - SMMU_WINDOW) * 4;
    }
    return reg >= MSM_A3XX_MMIO_SIZE / 4 ? s->base + reg * 4 : 0;
}

static uint32_t a3xx_reg_read(MsmA3xxState *s, uint32_t reg)
{
    hwaddr smmu = a3xx_smmu_addr(s, reg);
    uint32_t val = 0, level;

    if (smmu) {
        ldl_le_dma(&address_space_memory, smmu, &val, MEMTXATTRS_UNSPECIFIED);
        return val;
    }
    switch (reg) {
    case RBBM_STATUS:
        return s->level || s->regs[CP_RB_RPTR] != s->regs[CP_RB_WPTR]
               ? RBBM_STATUS_BUSY : 0;
    case CP_WFI_PEND_CTR:
        return 1;
    case VBIF_HALT_CTRL1:
        return s->regs[VBIF_HALT_CTRL0];
    /* Drivers take a processor whose position does not change for hung */
    case CP_IB1_BASE:
    case CP_IB2_BASE:
        return s->ib[1 + (reg - CP_IB1_BASE) / 2].addr;
    case CP_IB1_BUFSZ:
    case CP_IB2_BUFSZ:
        level = 1 + (reg - CP_IB1_BUFSZ) / 2;
        return level <= s->level ? s->ib[level].size - s->ib[level].pos : 0;
    default:
        return s->regs[reg];
    }
}

static void a3xx_reg_write(MsmA3xxState *s, uint32_t reg, uint32_t val)
{
    hwaddr smmu = a3xx_smmu_addr(s, reg);

    if (smmu) {
        /* Probably another page table */
        a3xx_unmap_all(s->gfx);
        stl_le_dma(&address_space_memory, smmu, val, MEMTXATTRS_UNSPECIFIED);
        return;
    }
    switch (reg) {
    case RBBM_SW_RESET_CMD:
        if (val & 1) {
            a3xx_reset_regs(s);
        }
        break;
    case RBBM_INT_SET_CMD:
        s->regs[RBBM_INT_0_STATUS] |= val;
        break;
    case RBBM_INT_CLEAR_CMD:
        s->regs[RBBM_INT_0_STATUS] &= ~val;
        break;
    case RBBM_STATUS:
    case RBBM_INT_0_STATUS:
        return;
    case CP_RB_WPTR:
    case CP_ME_CNTL:
        s->regs[reg] = val;
        a3xx_kick(s, 0);
        break;
    default:
        s->regs[reg] = val;
        break;
    }
    a3xx_update_irq(s);
}

static bool a3xx_compare(unsigned function, uint32_t val, uint32_t ref)
{
    switch (function) {
    case 1:
        return val < ref;
    case 2:
        return val <= ref;
    case 3:
        return val == ref;
    case 4:
        return val != ref;
    case 5:
        return val >= ref;
    case 6:
        return val > ref;
    default:
        return true;
    }
}

static uint32_t a3xx_poll(MsmA3xxState *s, uint32_t flags, uint32_t addr)
{
    return flags & COND_POLL_MEMORY ? a3xx_mem_read(s, addr)
                                    : a3xx_reg_read(s, addr);
}

/* The big lock is free meanwhile, so the registers can change */
static void a3xx_run_draw(MsmA3xxState *s, const uint32_t *p, uint32_t n,
                          bool inline_idx)
{
    memcpy(s->gfx->regs, s->regs + A3XX_CTX_BASE, sizeof(s->gfx->regs));
    bql_unlock();
    a3xx_draw(s->gfx, p, n, inline_idx);
    bql_lock();
}

/* Returns false if the command has to wait */
static bool a3xx_command(MsmA3xxState *s, uint8_t opcode, const uint32_t *p,
                         uint32_t n)
{
    static const uint8_t min_words[256] = {
        [CP_REG_RMW] = 3, [CP_SET_CONSTANT] = 1, [CP_LOAD_STATE] = 2,
        [CP_DRAW_INDX] = 3, [CP_DRAW_INDX_2] = 3,
        [CP_INDIRECT_BUFFER_PFD] = 2, [CP_INDIRECT_BUFFER] = 2,
        [CP_WAIT_REG_MEM] = 4, [CP_MEM_WRITE] = 1, [CP_REG_TO_MEM] = 2,
        [CP_INTERRUPT] = 1, [CP_MEM_TO_REG] = 2, [CP_COND_WRITE] = 5,
        [CP_WAIT_REG_EQ] = 3, [CP_WAIT_REG_GTE] = 3, [CP_REG_WR_NO_CTXT] = 1,
    };

    if (n < min_words[opcode]) {
        qemu_log_mask(LOG_GUEST_ERROR, "%s: short command 0x%02x\n",
                      TYPE_MSM_A3XX, opcode);
        return true;
    }
    switch (opcode) {
    case CP_INDIRECT_BUFFER:
    case CP_INDIRECT_BUFFER_PFD:
        if (s->level + 1 == MSM_A3XX_IB_LEVELS) {
            qemu_log_mask(LOG_GUEST_ERROR, "%s: buffers nested too deeply\n",
                          TYPE_MSM_A3XX);
        } else if (p[1] & 0xfffff) {
            s->level++;
            s->ib[s->level] = (MsmA3xxStream) { p[0], 0, p[1] & 0xfffff };
        }
        break;
    case CP_WAIT_REG_MEM:
        return a3xx_compare(COND_FUNCTION(p[0]),
                            a3xx_poll(s, p[0], p[1]) & p[3], p[2]);
    case CP_WAIT_REG_EQ:
        return (a3xx_reg_read(s, p[0]) & p[2]) == p[1];
    case CP_WAIT_REG_GTE:
        return (a3xx_reg_read(s, p[0]) & p[2]) >= p[1];
    case CP_COND_WRITE:
        if (a3xx_compare(COND_FUNCTION(p[0]),
                         a3xx_poll(s, p[0], p[1]) & p[3], p[2])) {
            for (uint32_t i = 5; i < n; i++) {
                if (p[0] & COND_WRITE_MEMORY) {
                    a3xx_mem_write(s, p[4] + (i - 5) * 4, p[i]);
                } else {
                    a3xx_reg_write(s, p[4] + i - 5, p[i]);
                }
            }
        }
        break;
    case CP_MEM_WRITE:
        for (uint32_t i = 1; i < n; i++) {
            a3xx_mem_write(s, p[0] + (i - 1) * 4, p[i]);
        }
        break;
    case CP_LOAD_STATE:
        a3xx_load_state(s->gfx, p, n);
        break;
    case CP_DRAW_INDX:
    case CP_DRAW_INDX_2:
        a3xx_run_draw(s, p, n, opcode == CP_DRAW_INDX_2);
        break;
    case CP_EVENT_WRITE:
        /* With an address the event reports that all work before is done */
        if (n >= 3) {
            a3xx_unmap_all(s->gfx);
            a3xx_mem_write(s, p[1], p[2]);
            if (p[0] & EVENT_WRITE_INTERRUPT) {
                s->regs[RBBM_INT_0_STATUS] |= INT_CACHE_FLUSH_TS;
                a3xx_update_irq(s);
            }
        }
        break;
    case CP_REG_TO_MEM:
    case CP_MEM_TO_REG:
        for (uint32_t i = 0; i < MAX(extract32(p[0], 19, 11), 1); i++) {
            uint32_t reg = extract32(p[0], 0, 16) + i;

            if (opcode == CP_REG_TO_MEM) {
                a3xx_mem_write(s, p[1] + i * 4, a3xx_reg_read(s, reg));
            } else {
                a3xx_reg_write(s, reg, a3xx_mem_read(s, p[1] + i * 4));
            }
        }
        break;
    case CP_REG_RMW:
        a3xx_reg_write(s, p[0] & 0xffff,
                       (a3xx_reg_read(s, p[0] & 0xffff) & p[1]) | p[2]);
        break;
    case CP_REG_WR_NO_CTXT:
        for (uint32_t i = 1; i < n; i++) {
            a3xx_reg_write(s, p[0] + i - 1, p[i]);
        }
        break;
    case CP_SET_CONSTANT:
        if (extract32(p[0], 16, 8) == SET_CONSTANT_REGS) {
            for (uint32_t i = 1; i < n; i++) {
                a3xx_reg_write(s, SET_CONSTANT_BASE + extract32(p[0], 0, 16) +
                                  i - 1, p[i]);
            }
        }
        break;
    case CP_INTERRUPT:
        s->regs[RBBM_INT_0_STATUS] |=
            extract32(p[0], CP_INTERRUPT_SHIFT, 3) << INT_CP_IB2_SHIFT;
        a3xx_update_irq(s);
        break;
    default:
        /* Synchronization that always holds here, or compute shaders */
        break;
    }
    return true;
}

static uint32_t a3xx_fetch(MsmA3xxState *s, uint32_t offset)
{
    if (s->level) {
        MsmA3xxStream *ib = &s->ib[s->level];

        return a3xx_mem_read(s, ib->addr + (ib->pos + offset) * 4);
    }
    return a3xx_mem_read(s, s->regs[CP_RB_BASE] +
                            (s->regs[CP_RB_RPTR] + offset) %
                            RB_CNTL_SIZE(s->regs[CP_RB_CNTL]) * 4);
}

static uint32_t a3xx_available(MsmA3xxState *s)
{
    uint32_t size = RB_CNTL_SIZE(s->regs[CP_RB_CNTL]);

    if (s->level) {
        return s->ib[s->level].size - s->ib[s->level].pos;
    }
    return (s->regs[CP_RB_WPTR] - s->regs[CP_RB_RPTR]) & (size - 1);
}

static void a3xx_run(MsmA3xxState *s)
{
    g_autofree uint32_t *body = g_new(uint32_t, 0x4000);
    uint32_t budget = WORDS_PER_RUN;

    while (!(s->regs[CP_ME_CNTL] & ME_CNTL_HALT)) {
        uint32_t level = s->level;
        uint32_t avail = a3xx_available(s);
        uint32_t resets = s->resets;
        uint32_t header, count = 0;

        if (!avail) {
            if (!level) {
                break;
            }
            s->level--;
            continue;
        }
        if (!runstate_is_running()) {
            s->kicked = true;       /* Go on when the machine does */
            break;
        }
        if (!budget) {
            a3xx_kick(s, SCALE_US);
            break;
        }
        header = a3xx_fetch(s, 0);
        if (PKT_TYPE(header) != 2) {
            count = PKT_COUNT(header);
        }
        if (count >= avail) {
            if (!level) {
                break;              /* The rest is not written yet */
            }
            qemu_log_mask(LOG_GUEST_ERROR, "%s: command 0x%08x at 0x%08x + "
                          "%d crosses the end of its buffer, %d words\n",
                          TYPE_MSM_A3XX, header, s->ib[level].addr,
                          s->ib[level].pos, s->ib[level].size);
            s->level--;
            continue;
        }
        for (uint32_t i = 0; i < count; i++) {
            body[i] = a3xx_fetch(s, i + 1);
        }

        switch (PKT_TYPE(header)) {
        case 0:
            for (uint32_t i = 0; i < count; i++) {
                a3xx_reg_write(s, PKT0_REG(header) +
                                  (header & PKT0_ONE_REG ? 0 : i), body[i]);
            }
            break;
        case 3:
            if (!a3xx_command(s, PKT3_OPCODE(header), body, count)) {
                a3xx_kick(s, RETRY_NS);
                a3xx_unmap_all(s->gfx);
                return;
            }
            break;
        }

        if (s->resets != resets) {
            break;
        }
        budget -= MIN(budget, count + 1);
        if (level) {
            s->ib[level].pos += count + 1;
        } else {
            s->regs[CP_RB_RPTR] = (s->regs[CP_RB_RPTR] + count + 1) %
                                  RB_CNTL_SIZE(s->regs[CP_RB_CNTL]);
            if (!(s->regs[CP_RB_CNTL] & RB_CNTL_NO_UPDATE) &&
                s->regs[CP_RB_RPTR_ADDR]) {
                a3xx_mem_write(s, s->regs[CP_RB_RPTR_ADDR],
                               s->regs[CP_RB_RPTR]);
            }
        }
    }
    a3xx_unmap_all(s->gfx);
}

static void *a3xx_thread(void *opaque)
{
    MsmA3xxState *s = opaque;

    rcu_register_thread();
    bql_lock();
    while (!s->stopping) {
        if (s->kicked && runstate_is_running()) {
            s->kicked = false;
            s->busy = true;
            a3xx_run(s);
            s->busy = false;
            qemu_cond_broadcast(&s->idle);
        } else {
            qemu_cond_wait_bql(&s->cond);
        }
    }
    bql_unlock();
    rcu_unregister_thread();
    return NULL;
}

/* Memory must not change any more once the machine has stopped */
static void a3xx_vm_state_change(void *opaque, bool running, RunState state)
{
    MsmA3xxState *s = opaque;

    if (running) {
        qemu_cond_signal(&s->cond);
    }
    while (!running && s->busy) {
        qemu_cond_wait_bql(&s->idle);
    }
}

static void a3xx_wake(void *opaque)
{
    MsmA3xxState *s = opaque;

    s->kicked = true;
    qemu_cond_signal(&s->cond);
}

static uint64_t a3xx_read(void *opaque, hwaddr addr, unsigned size)
{
    return a3xx_reg_read(opaque, addr / 4);
}

static void a3xx_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    a3xx_reg_write(opaque, addr / 4, val);
}

static const MemoryRegionOps a3xx_ops = {
    .read = a3xx_read,
    .write = a3xx_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static void a3xx_reset_hold(Object *obj, ResetType type)
{
    a3xx_reset_regs(MSM_A3XX(obj));
}

/* The registers do not survive without power */
static void a3xx_power_off(void *opaque, int n, int level)
{
    if (level) {
        a3xx_reset_regs(opaque);
    }
}

static void a3xx_realize(DeviceState *dev, Error **errp)
{
    MsmA3xxState *s = MSM_A3XX(dev);

    if (!s->dma_mr) {
        error_setg(errp, "%s: 'dma-mr' not set", TYPE_MSM_A3XX);
        return;
    }
    address_space_init(&s->dma_as, s->dma_mr, TYPE_MSM_A3XX);
    s->gfx->as = &s->dma_as;
    s->stopping = false;
    s->vmstate_change =
        qemu_add_vm_change_state_handler(a3xx_vm_state_change, s);
    qemu_thread_create(&s->thread, "adreno", a3xx_thread, s,
                       QEMU_THREAD_JOINABLE);
}

static void a3xx_unrealize(DeviceState *dev)
{
    MsmA3xxState *s = MSM_A3XX(dev);

    qemu_del_vm_change_state_handler(s->vmstate_change);
    s->stopping = true;
    qemu_cond_signal(&s->cond);
    bql_unlock();
    qemu_thread_join(&s->thread);
    bql_lock();
    address_space_destroy(&s->dma_as);
}

static void a3xx_init(Object *obj)
{
    MsmA3xxState *s = MSM_A3XX(obj);

    memory_region_init_io(&s->iomem, obj, &a3xx_ops, s, TYPE_MSM_A3XX,
                          MSM_A3XX_MMIO_SIZE);
    /* Its commands can write registers of its SMMU, never its own this way */
    s->iomem.disable_reentrancy_guard = true;
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    qdev_init_gpio_in_named(DEVICE(obj), a3xx_power_off, MSM_A3XX_POWER_OFF, 1);
    s->regs = g_malloc0(MSM_A3XX_MMIO_SIZE);
    s->num_regs = MSM_A3XX_MMIO_SIZE / 4;
    s->gfx = qemu_memalign(sizeof(A3xxVec), sizeof(*s->gfx));
    memset(s->gfx, 0, sizeof(*s->gfx));
    qemu_cond_init(&s->cond);
    qemu_cond_init(&s->idle);
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, a3xx_wake, s);
}

static void a3xx_finalize(Object *obj)
{
    MsmA3xxState *s = MSM_A3XX(obj);

    timer_free(s->timer);
    qemu_cond_destroy(&s->cond);
    qemu_cond_destroy(&s->idle);
    a3xx_shader_cleanup(s->gfx);
    qemu_vfree(s->gfx);
    g_free(s->regs);
}

static const Property a3xx_properties[] = {
    DEFINE_PROP_LINK("dma-mr", MsmA3xxState, dma_mr, TYPE_MEMORY_REGION,
                     MemoryRegion *),
    DEFINE_PROP_UINT32("base", MsmA3xxState, base, 0),
};

static const VMStateDescription vmstate_a3xx_stream = {
    .name = TYPE_MSM_A3XX "/stream",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(addr, MsmA3xxStream),
        VMSTATE_UINT32(pos, MsmA3xxStream),
        VMSTATE_UINT32(size, MsmA3xxStream),
        VMSTATE_END_OF_LIST()
    }
};

/* The rest is made again for each draw or checked against memory */
static const VMStateDescription vmstate_a3xx_gfx = {
    .name = TYPE_MSM_A3XX "/gfx",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_2DARRAY(consts, MsmA3xxGfx, 2, A3XX_NUM_CONSTS),
        VMSTATE_UINT32_2DARRAY(samp, MsmA3xxGfx, A3XX_NUM_TEXTURES, 2),
        VMSTATE_UINT32_2DARRAY(tex, MsmA3xxGfx, A3XX_NUM_TEXTURES, 4),
        VMSTATE_UINT32_ARRAY(mipaddr, MsmA3xxGfx, A3XX_NUM_MIPADDRS),
        VMSTATE_UINT8_ARRAY(gmem, MsmA3xxGfx, A3XX_GMEM_SIZE),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_a3xx = {
    .name = TYPE_MSM_A3XX,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_VARRAY_UINT32(regs, MsmA3xxState, num_regs, 1,
                              vmstate_info_uint32, uint32_t),
        VMSTATE_STRUCT_ARRAY(ib, MsmA3xxState, MSM_A3XX_IB_LEVELS, 1,
                             vmstate_a3xx_stream, MsmA3xxStream),
        VMSTATE_UINT32(level, MsmA3xxState),
        VMSTATE_BOOL(kicked, MsmA3xxState),
        VMSTATE_TIMER_PTR(timer, MsmA3xxState),
        VMSTATE_STRUCT_POINTER(gfx, MsmA3xxState, vmstate_a3xx_gfx,
                               MsmA3xxGfx),
        VMSTATE_END_OF_LIST()
    }
};

static void a3xx_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->desc = "Qualcomm Adreno 306 graphics processor";
    dc->realize = a3xx_realize;
    dc->unrealize = a3xx_unrealize;
    dc->vmsd = &vmstate_a3xx;
    device_class_set_props(dc, a3xx_properties);
    rc->phases.hold = a3xx_reset_hold;
}

static const TypeInfo a3xx_types[] = {
    {
        .name = TYPE_MSM_A3XX,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(MsmA3xxState),
        .instance_init = a3xx_init,
        .instance_finalize = a3xx_finalize,
        .class_init = a3xx_class_init,
    },
};

DEFINE_TYPES(a3xx_types)

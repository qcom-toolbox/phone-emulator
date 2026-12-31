/*
 * Qualcomm Adreno 619 graphics processor: command processor
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Takes commands from the ring and from indirect buffers, writes registers
 * and memory, waits, and raises interrupts, so that drivers see their work
 * complete in order. All of this happens in a thread of its own, so that the
 * rest of the machine continues meanwhile.
 *
 * The microcode is accepted but not run. Its command set, "PM4", and the
 * registers are from the Freedreno project's documentation (a6xx.xml and
 * adreno_pm4.xml in Mesa).
 *
 * The state cannot be saved: a command can be in the middle of nested buffers.
 */

#include "qemu/osdep.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "msm_a6xx_internal.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "qemu/bswap.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qemu/memalign.h"
#include "qemu/module.h"
#include "qemu/rcu.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "system/address-spaces.h"
#include "system/dma.h"
#include "system/runstate.h"

/* Registers, as numbers of 32-bit words like in the commands */
#define RBBM_GBIF_HALT          0x016
#define RBBM_GBIF_HALT_ACK      0x017
#define RBBM_INT_CLEAR_CMD      0x037
#define RBBM_INT_0_MASK         0x038
#define RBBM_SW_RESET_CMD       0x043
#define RBBM_INT_0_STATUS       0x201
#define   INT_CP_SW                 BIT(8)
#define   INT_CP_IB2_SHIFT          13
#define   INT_CP_CACHE_FLUSH_TS     BIT(20)
#define RBBM_STATUS             0x210
#define   STATUS_BUSY               BIT(23)
#define RBBM_PERFCTR_SRAM_INIT_STATUS 0x50f
#define CP_RB_BASE              0x800
#define CP_RB_CNTL              0x802
#define   RB_CNTL_SIZE(v)           (2u << extract32(v, 0, 6))
#define   RB_CNTL_NO_UPDATE         BIT(27)
#define CP_RB_RPTR_ADDR         0x804
#define CP_RB_RPTR              0x806
#define CP_RB_WPTR              0x807
#define CP_SQE_CNTL             0x808
#define   SQE_CNTL_RUN              BIT(0)
#define CP_SCRATCH(n)           (0x883 + (n))
#define CP_CONTEXT_SWITCH_CNTL  0x8a0
#define   SWITCH_REQUEST            BIT(0)
#define CP_CONTEXT_SWITCH_SMMU_INFO 0x8a1
#define CP_CONTEXT_SWITCH_RESTORE_ADDR 0x8a3
#define CP_IB1_BASE             0x928
#define CP_IB1_REM_SIZE         0x92a
#define CP_IB2_BASE             0x92b
#define CP_ALWAYS_ON_COUNTER    0x980
#define VSC_CHANNEL_VISIBILITY  0xc38
#define GBIF_HALT               0x3c45
#define GBIF_HALT_ACK           0x3c46

/* Of a context bank of the SMMU */
#define SMMU_MATCH(n)           (0x800 + (n) * 4)
#define   MATCH_VALID               BIT(31)
#define SMMU_STREAM(n)          (0xc00 + (n) * 4)
#define SMMU_NUM_STREAMS        16
#define SMMU_BANK(n)            (0x8000 + (n) * 0x1000)
#define SMMU_TTBR0              0x20
#define SMMU_CONTEXTIDR         0x34
#define SMMU_TLBIALL            0x618

#define PKT_TYPE(h)             extract32(h, 28, 4)
#define PKT4_COUNT(h)           extract32(h, 0, 7)
#define PKT4_REG(h)             extract32(h, 8, 18)
#define PKT7_COUNT(h)           extract32(h, 0, 14)
#define PKT7_OPCODE(h)          extract32(h, 16, 7)

#define CP_WAIT_REG_MEM         0x3c
#define CP_WAIT_MEM_GTE         0x14
#define CP_WAIT_TWO_REGS        0x70
#define CP_REG_RMW              0x21
#define   RMW_SRC1_ADD              BIT(29)
#define   RMW_SRC1_IS_REG           BIT(30)
#define   RMW_SRC0_IS_REG           BIT(31)
#define CP_REG_TO_MEM           0x3e
#define   REG_TO_MEM_64B            BIT(30)
#define   REG_TO_MEM_ACCUMULATE     BIT(31)
#define CP_MEM_TO_REG           0x42
#define   MEM_TO_REG_ONE            BIT(18)
#define   MEM_TO_REG_SHIFT          BIT(30)
#define CP_MEM_TO_MEM           0x73
#define   MEM_TO_MEM_DOUBLE         BIT(29)
#define CP_MEMCPY               0x75
#define CP_MEM_WRITE            0x3d
#define CP_COND_WRITE5          0x45
#define   COND_WRITE_MEMORY         BIT(8)
#define CP_COND_EXEC            0x44
#define CP_COND_REG_EXEC        0x47
#define   COND_REG_BINNING          BIT(25)
#define   COND_REG_GMEM             BIT(26)
#define   COND_REG_SYSMEM           BIT(27)
#define CP_REG_TEST             0x39
#define CP_REG_TO_SCRATCH       0x4a
#define CP_SCRATCH_TO_REG       0x4d
#define CP_SCRATCH_WRITE        0x4c
#define CP_EVENT_WRITE          0x46
#define   EVENT_NUMBER(v)           extract32(v, 0, 8)
#define     EVENT_BLIT                  30
#define   EVENT_WRITE_INTERRUPT     BIT(31)
#define CP_INTERRUPT            0x40
#define   CP_INTERRUPT_SHIFT        29
#define CP_INDIRECT_BUFFER      0x3f
#define CP_INDIRECT_BUFFER_PFD  0x37
#define CP_INDIRECT_BUFFER_CHAIN 0x57
#define   IB_SIZE(v)                extract32(v, 0, 20)
#define CP_SET_DRAW_STATE       0x43
#define   DRAW_STATE_COUNT(v)       extract32(v, 0, 16)
#define   DRAW_STATE_DISABLE        BIT(17)
#define   DRAW_STATE_DISABLE_ALL    BIT(18)
#define   DRAW_STATE_IMMEDIATE      BIT(19)
#define   DRAW_STATE_BINNING        BIT(20)
#define   DRAW_STATE_GMEM           BIT(21)
#define   DRAW_STATE_SYSMEM         BIT(22)
#define   DRAW_STATE_GROUP(v)       extract32(v, 24, 5)
#define CP_SET_MARKER           0x65
#define   MARKER_IFPC               BIT(8)
#define   MARKER_MODE(v)            extract32(v, 0, 4)
#define CP_SMMU_TABLE_UPDATE    0x53
#define CP_SET_PSEUDO_REG       0x56
#define CP_WHERE_AM_I           0x62
#define CP_CONTEXT_SWITCH_YIELD 0x6b
#define CP_REG_WRITE            0x6d
#define CP_DRAW_INDX_OFFSET     0x38
#define CP_DRAW_AUTO            0x24
#define CP_DRAW_INDIRECT        0x28
#define CP_DRAW_INDX_INDIRECT   0x29
#define CP_DRAW_INDIRECT_MULTI  0x2a
#define CP_BLIT                 0x2c
#define CP_EXEC_CS              0x33
#define CP_EXEC_CS_INDIRECT     0x41
#define CP_LOAD_STATE6_GEOM     0x32
#define CP_LOAD_STATE6_FRAG     0x34
#define CP_LOAD_STATE6          0x36

#define COND_FUNCTION(v)        extract32(v, 0, 3)
#define COND_POLL(v)            extract32(v, 4, 2)
#define POLL_REGISTER           0
#define POLL_MEMORY             1
#define POLL_SCRATCH            2
#define REG_TEST_UPDATE         BIT(31)
#define COND_REG_MODE(v)        extract32(v, 28, 4)
#define COND_PREDICATE          1
#define COND_REG_COMPARE        2
#define COND_RENDER_MODE        3

/* What the driver keeps in memory of each ring, and of its page table */
#define RING_CNTL               0x10
#define RING_RPTR               0x14
#define RING_WPTR               0x18
#define RING_RPTR_ADDR          0x20
#define RING_BASE               0x28
#define TABLE_TTBR0             0x08
#define TABLE_CONTEXTIDR        0x14

/* Registers of CP_SET_PSEUDO_REG */
#define PSEUDO_SAVE_ADDR        1
#define NUM_PSEUDO_REGS         8

/* What the drawing is for, as in CP_SET_MARKER */
#define MODE_DIRECT             1
#define MODE_BINNING            2

/* Buffers in buffers; state that is drawn with counts, too */
#define MAX_DEPTH               8
#define RETRY_US                50

typedef struct A6xxGroup {
    uint32_t flags;
    uint64_t addr;
    bool pending;
} A6xxGroup;

/* What the microcode keeps for itself */
typedef struct A6xxCp {
    A6xxGroup group[A6XX_NUM_GROUPS];
    uint32_t mode;
    uint32_t predicate;
    uint32_t resets;
    uint32_t depth;
    bool yields;                /* Another ring may take over now */
    uint64_t pseudo[NUM_PSEUDO_REGS];
} A6xxCp;

/* Tells how to go on after a command */
typedef enum A6xxNext {
    NEXT_CONTINUE,
    NEXT_STOP,                  /* A reset came, or the emulator exits */
} A6xxNext;

static A6xxNext a6xx_run_buffer(MsmA6xxState *s, A6xxCp *cp, uint64_t addr,
                                uint32_t words);

static void a6xx_update_irq(MsmA6xxState *s)
{
    qemu_set_irq(s->irq, (s->regs[RBBM_INT_0_STATUS] &
                          s->regs[RBBM_INT_0_MASK]) != 0);
}

static void a6xx_raise(MsmA6xxState *s, uint32_t bits)
{
    s->regs[RBBM_INT_0_STATUS] |= bits;
    a6xx_update_irq(s);
}

void a6xx_reset_regs(MsmA6xxState *s)
{
    memset(s->regs, 0, sizeof(s->regs));
    s->resets++;
    qemu_cond_signal(&s->cond);
    a6xx_update_irq(s);
}

bool a6xx_is_busy(MsmA6xxState *s)
{
    return (s->regs[CP_SQE_CNTL] & SQE_CNTL_RUN) &&
           (s->busy || s->regs[CP_RB_RPTR] != s->regs[CP_RB_WPTR] ||
            s->regs[CP_CONTEXT_SWITCH_CNTL] & SWITCH_REQUEST);
}

uint8_t *a6xx_map(MsmA6xxGfx *g, uint64_t addr, bool write)
{
    A6xxPage *page = &g->page[addr / A6XX_PAGE_SIZE % A6XX_NUM_PAGES];
    dma_addr_t len = A6XX_PAGE_SIZE;

    /* A page without translation raises an interrupt */
    BQL_LOCK_GUARD();
    if (a6xx_page_is_mapped(g, page)) {
        dma_memory_unmap(g->as, page->host, A6XX_PAGE_SIZE,
                         page->writable ? DMA_DIRECTION_FROM_DEVICE
                                        : DMA_DIRECTION_TO_DEVICE,
                         page->writable ? A6XX_PAGE_SIZE : 0);
    }
    page->tag = (addr & -(uint64_t)A6XX_PAGE_SIZE) | 1;
    page->writable = write;
    page->host = a6xx_gmem_page(g, addr);
    if (page->host) {
        return page->host + addr % A6XX_PAGE_SIZE;
    }
    page->host = dma_memory_map(g->as, addr & -(uint64_t)A6XX_PAGE_SIZE, &len,
                                write ? DMA_DIRECTION_FROM_DEVICE
                                      : DMA_DIRECTION_TO_DEVICE,
                                MEMTXATTRS_UNSPECIFIED);
    if (page->host && len < A6XX_PAGE_SIZE) {
        dma_memory_unmap(g->as, page->host, len, DMA_DIRECTION_TO_DEVICE, 0);
        page->host = NULL;
    }
    if (!page->host) {
        page->host = write ? g->scratch : g->zero;
    }
    return page->host + addr % A6XX_PAGE_SIZE;
}

void a6xx_unmap_all(MsmA6xxGfx *g)
{
    bool had_bql = bql_locked();
    if (had_bql) {
        bql_unlock();
    }
    a6xx_metal_invalidate_textures(g);
    if (had_bql) {
        bql_lock();
    }
    for (unsigned i = 0; i < A6XX_NUM_PAGES; i++) {
        A6xxPage *page = &g->page[i];

        if (a6xx_page_is_mapped(g, page)) {
            dma_memory_unmap(g->as, page->host, A6XX_PAGE_SIZE,
                             page->writable ? DMA_DIRECTION_FROM_DEVICE
                                            : DMA_DIRECTION_TO_DEVICE,
                             page->writable ? A6XX_PAGE_SIZE : 0);
        }
        page->tag = 0;
    }
}

static uint32_t a6xx_reg_read(MsmA6xxState *s, uint32_t reg)
{
    uint64_t count;

    if (reg >= MSM_A6XX_NUM_REGS) {
        qemu_log_mask(LOG_UNIMP, "%s: command reads register 0x%x\n",
                      TYPE_MSM_A6XX, reg);
        return 0;
    }
    switch (reg) {
    case RBBM_STATUS:
        return a6xx_is_busy(s) ? STATUS_BUSY : 0;
    case RBBM_PERFCTR_SRAM_INIT_STATUS:
        return 1;                       /* The counters are clear */
    case RBBM_GBIF_HALT_ACK:
        return s->regs[RBBM_GBIF_HALT];
    case GBIF_HALT_ACK:
        return s->regs[GBIF_HALT];
    case VSC_CHANNEL_VISIBILITY ... VSC_CHANNEL_VISIBILITY + 31:
        return UINT32_MAX;              /* All tiles may have something */
    case CP_ALWAYS_ON_COUNTER:
    case CP_ALWAYS_ON_COUNTER + 1:
        count = muldiv64(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), 19200000,
                         NANOSECONDS_PER_SECOND);
        return reg == CP_ALWAYS_ON_COUNTER ? count : count >> 32;
    default:
        return s->regs[reg];
    }
}

static void a6xx_reg_write(MsmA6xxState *s, uint32_t reg, uint32_t val)
{
    if (reg >= MSM_A6XX_NUM_REGS) {
        qemu_log_mask(LOG_UNIMP, "%s: command writes register 0x%x\n",
                      TYPE_MSM_A6XX, reg);
        return;
    }
    switch (reg) {
    case RBBM_SW_RESET_CMD:
        if (val & 1) {
            a6xx_reset_regs(s);
        }
        break;
    case RBBM_INT_CLEAR_CMD:
        s->regs[RBBM_INT_0_STATUS] &= ~val;
        a6xx_update_irq(s);
        break;
    case RBBM_INT_0_MASK:
        s->regs[reg] = val;
        a6xx_update_irq(s);
        break;
    case RBBM_STATUS:
    case RBBM_INT_0_STATUS:
        break;
    case CP_RB_WPTR:
    case CP_SQE_CNTL:
    case CP_CONTEXT_SWITCH_CNTL:
        s->regs[reg] = val;
        qemu_cond_signal(&s->cond);
        break;
    default:
        s->regs[reg] = val;
        break;
    }
}

static bool a6xx_compare(unsigned function, uint32_t val, uint32_t ref)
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

static uint32_t a6xx_poll(MsmA6xxState *s, uint32_t flags, const uint32_t *p)
{
    switch (COND_POLL(flags)) {
    case POLL_REGISTER:
        return a6xx_reg_read(s, p[0] & 0x3ffff);
    case POLL_MEMORY:
        return a6xx_read32(s->gfx, a6xx_addr(p[0], p[1]));
    case POLL_SCRATCH:
        return s->regs[CP_SCRATCH(p[0] & 7)];
    default:
        return 0;
    }
}

/*
 * Lets the rest of the machine go on, also while it is stopped: memory must
 * not change then. Returns false if there is nothing to go on with.
 */
static bool a6xx_pause(MsmA6xxState *s, A6xxCp *cp, bool wait)
{
    if (wait) {
        /* Someone else is to write what this waits for */
        a6xx_unmap_all(s->gfx);
        bql_unlock();
        g_usleep(RETRY_US);
        bql_lock();
    }
    while (!runstate_is_running() && !s->stopping) {
        a6xx_unmap_all(s->gfx);
        s->busy = false;
        qemu_cond_broadcast(&s->idle);
        qemu_cond_wait_bql(&s->cond);
        s->busy = true;
    }
    return !s->stopping && s->resets == cp->resets &&
           (s->regs[CP_SQE_CNTL] & SQE_CNTL_RUN);
}

/* Other page tables, for the bank that the first stream has */
static void a6xx_table_update(MsmA6xxState *s, const uint32_t *p)
{
    hwaddr smmu = s->smmu_base;
    uint32_t val = 0;

    a6xx_unmap_all(s->gfx);
    /* The driver chooses which entry has the processor's own stream, 0 */
    for (int i = 0; i < SMMU_NUM_STREAMS; i++) {
        ldl_le_dma(&address_space_memory, smmu + SMMU_MATCH(i), &val,
                   MEMTXATTRS_UNSPECIFIED);
        if ((val & (MATCH_VALID | 0x7fff)) == MATCH_VALID) {
            ldl_le_dma(&address_space_memory, smmu + SMMU_STREAM(i), &val,
                       MEMTXATTRS_UNSPECIFIED);
            break;
        }
    }
    smmu += SMMU_BANK(extract32(val, 0, 8));
    stl_le_dma(&address_space_memory, smmu + SMMU_TTBR0, p[0],
               MEMTXATTRS_UNSPECIFIED);
    stl_le_dma(&address_space_memory, smmu + SMMU_TTBR0 + 4, p[1],
               MEMTXATTRS_UNSPECIFIED);
    stl_le_dma(&address_space_memory, smmu + SMMU_CONTEXTIDR, p[2],
               MEMTXATTRS_UNSPECIFIED);
    stl_le_dma(&address_space_memory, smmu + SMMU_TLBIALL, 1,
               MEMTXATTRS_UNSPECIFIED);
}

static bool a6xx_mode_matches(A6xxCp *cp, bool binning, bool gmem, bool sysmem)
{
    return cp->mode == MODE_BINNING ? binning :
           cp->mode == MODE_DIRECT ? sysmem : gmem;
}

/* Groups of state take effect when something is drawn with them */
static A6xxNext a6xx_apply_groups(MsmA6xxState *s, A6xxCp *cp)
{
    for (int i = 0; i < A6XX_NUM_GROUPS; i++) {
        A6xxGroup *group = &cp->group[i];

        if (!group->pending) {
            continue;
        }
        group->pending = false;
        if (a6xx_mode_matches(cp, group->flags & DRAW_STATE_BINNING,
                              group->flags & DRAW_STATE_GMEM,
                              group->flags & DRAW_STATE_SYSMEM) &&
            a6xx_run_buffer(s, cp, group->addr,
                            DRAW_STATE_COUNT(group->flags)) == NEXT_STOP) {
            return NEXT_STOP;
        }
    }
    return NEXT_CONTINUE;
}

static A6xxNext a6xx_set_draw_state(MsmA6xxState *s, A6xxCp *cp,
                                    const uint32_t *p, uint32_t n)
{
    for (uint32_t i = 0; i + 3 <= n; i += 3) {
        A6xxGroup *group = &cp->group[DRAW_STATE_GROUP(p[i])];
        uint64_t addr = a6xx_addr(p[i + 1], p[i + 2]);

        if (p[i] & DRAW_STATE_DISABLE_ALL) {
            memset(cp->group, 0, sizeof(cp->group));
        } else if ((p[i] & DRAW_STATE_DISABLE) || !DRAW_STATE_COUNT(p[i])) {
            group->pending = false;
        } else if (p[i] & DRAW_STATE_IMMEDIATE) {
            if (a6xx_run_buffer(s, cp, addr,
                                DRAW_STATE_COUNT(p[i])) == NEXT_STOP) {
                return NEXT_STOP;
            }
        } else {
            *group = (A6xxGroup) { p[i], addr, true };
        }
    }
    return NEXT_CONTINUE;
}

static void a6xx_mem_to_mem(MsmA6xxGfx *g, const uint32_t *p, uint32_t n)
{
    bool wide = p[0] & MEM_TO_MEM_DOUBLE;
    uint64_t dst = a6xx_addr(p[1], p[2]);
    uint64_t sum = 0;

    for (uint32_t i = 0; i < 3 && 3 + i * 2 + 1 < n; i++) {
        uint64_t src = a6xx_addr(p[3 + i * 2], p[4 + i * 2]);
        uint64_t val = a6xx_read32(g, src);

        if (wide) {
            val |= (uint64_t)a6xx_read32(g, src + 4) << 32;
        }
        sum += p[0] & BIT(i) ? -val : val;
    }
    a6xx_write32(g, dst, sum);
    if (wide) {
        a6xx_write32(g, dst + 4, sum >> 32);
    }
}

static void a6xx_reg_to_mem(MsmA6xxState *s, const uint32_t *p)
{
    uint64_t addr = a6xx_addr(p[1], p[2]);
    uint32_t reg = extract32(p[0], 0, 18);
    uint32_t count = MAX(extract32(p[0], 18, 12), 1);

    if (p[0] & REG_TO_MEM_ACCUMULATE) {
        uint64_t val = a6xx_reg_read(s, reg);

        if (p[0] & REG_TO_MEM_64B) {
            val |= (uint64_t)a6xx_reg_read(s, reg + 1) << 32;
        }
        val += a6xx_read32(s->gfx, addr) |
               (uint64_t)a6xx_read32(s->gfx, addr + 4) << 32;
        a6xx_write32(s->gfx, addr, val);
        a6xx_write32(s->gfx, addr + 4, val >> 32);
        return;
    }
    if (p[0] & REG_TO_MEM_64B) {
        count = MAX(count, 2);
    }
    for (uint32_t i = 0; i < count; i++) {
        a6xx_write32(s->gfx, addr + i * 4, a6xx_reg_read(s, reg + i));
    }
}

static void a6xx_mem_to_reg(MsmA6xxState *s, const uint32_t *p)
{
    uint32_t reg = extract32(p[0], 0, 18);

    for (uint32_t i = 0; i < MAX(extract32(p[0], 19, 11), 1); i++) {
        uint32_t val = a6xx_read32(s->gfx, a6xx_addr(p[1], p[2]) + i * 4);

        a6xx_reg_write(s, reg + (p[0] & MEM_TO_REG_ONE ? 0 : i),
                       p[0] & MEM_TO_REG_SHIFT ? val << 2 : val);
    }
}

/* Returns true if the next words are to be run */
static bool a6xx_condition(MsmA6xxState *s, A6xxCp *cp, const uint32_t *p)
{
    switch (COND_REG_MODE(p[0])) {
    case COND_PREDICATE:
        return cp->predicate & BIT(extract32(p[0], 18, 5));
    case COND_REG_COMPARE:
        return a6xx_reg_read(s, extract32(p[0], 0, 18)) ==
               a6xx_reg_read(s, extract32(p[1], 0, 18));
    case COND_RENDER_MODE:
        return a6xx_mode_matches(cp, p[0] & COND_REG_BINNING,
                                 p[0] & COND_REG_GMEM,
                                 p[0] & COND_REG_SYSMEM);
    default:
        qemu_log_mask(LOG_UNIMP, "%s: condition 0x%08x\n", TYPE_MSM_A6XX, p[0]);
        return true;
    }
}

/*
 * Runs one command. "skip" is how many of the words after it to leave out.
 */
static A6xxNext a6xx_command(MsmA6xxState *s, A6xxCp *cp, uint8_t opcode,
                             const uint32_t *p, uint32_t n, uint32_t *skip)
{
    static const uint8_t min_words[128] = {
        [CP_WAIT_REG_MEM] = 5, [CP_WAIT_MEM_GTE] = 4, [CP_WAIT_TWO_REGS] = 3,
        [CP_REG_RMW] = 3, [CP_REG_TO_MEM] = 3, [CP_MEM_TO_REG] = 3,
        [CP_MEM_TO_MEM] = 5, [CP_MEMCPY] = 5, [CP_MEM_WRITE] = 2,
        [CP_COND_WRITE5] = 7, [CP_COND_EXEC] = 6, [CP_COND_REG_EXEC] = 2,
        [CP_REG_TEST] = 1, [CP_REG_TO_SCRATCH] = 1, [CP_SCRATCH_TO_REG] = 1,
        [CP_SCRATCH_WRITE] = 1, [CP_EVENT_WRITE] = 1, [CP_INTERRUPT] = 1,
        [CP_INDIRECT_BUFFER] = 3, [CP_INDIRECT_BUFFER_PFD] = 3,
        [CP_INDIRECT_BUFFER_CHAIN] = 3, [CP_SET_MARKER] = 1,
        [CP_SMMU_TABLE_UPDATE] = 3, [CP_WHERE_AM_I] = 2, [CP_REG_WRITE] = 3,
        [CP_DRAW_INDX_OFFSET] = 3, [CP_DRAW_AUTO] = 6, [CP_BLIT] = 1,
        [CP_LOAD_STATE6] = 3, [CP_LOAD_STATE6_GEOM] = 3,
        [CP_LOAD_STATE6_FRAG] = 3, [CP_CONTEXT_SWITCH_YIELD] = 4,
    };
    MsmA6xxGfx *g = s->gfx;
    uint32_t val, reg;

    if (n < min_words[opcode]) {
        qemu_log_mask(LOG_GUEST_ERROR, "%s: short command 0x%02x\n",
                      TYPE_MSM_A6XX, opcode);
        return NEXT_CONTINUE;
    }
    switch (opcode) {
    case CP_INDIRECT_BUFFER:
    case CP_INDIRECT_BUFFER_PFD:
    case CP_INDIRECT_BUFFER_CHAIN:
        return a6xx_run_buffer(s, cp, a6xx_addr(p[0], p[1]), IB_SIZE(p[2]));
    case CP_SET_DRAW_STATE:
        return a6xx_set_draw_state(s, cp, p, n);
    case CP_SET_MARKER:
        if (!(p[0] & MARKER_IFPC)) {
            cp->mode = MARKER_MODE(p[0]);
        }
        break;
    case CP_WAIT_REG_MEM:
        if (COND_POLL(p[0]) == POLL_MEMORY &&
            a6xx_metal_needs_flush_for_addr(g, a6xx_addr(p[1], p[2]))) {
            bql_unlock();
            a6xx_metal_flush(g);
            bql_lock();
        }
        while (!a6xx_compare(COND_FUNCTION(p[0]),
                             a6xx_poll(s, p[0], p + 1) & p[4], p[3])) {
            if (!a6xx_pause(s, cp, true)) {
                return NEXT_STOP;
            }
        }
        break;
    case CP_WAIT_MEM_GTE:
        if (a6xx_metal_needs_flush_for_addr(g, a6xx_addr(p[1], p[2]))) {
            bql_unlock();
            a6xx_metal_flush(g);
            bql_lock();
        }
        while (a6xx_read32(g, a6xx_addr(p[1], p[2])) < p[3]) {
            if (!a6xx_pause(s, cp, true)) {
                return NEXT_STOP;
            }
        }
        break;
    case CP_COND_WRITE5:
        if (COND_POLL(p[0]) == POLL_MEMORY &&
            a6xx_metal_needs_flush_for_addr(g, a6xx_addr(p[1], p[2]))) {
            bql_unlock();
            a6xx_metal_flush(g);
            bql_lock();
        }
        if (a6xx_compare(COND_FUNCTION(p[0]),
                         a6xx_poll(s, p[0], p + 1) & p[4], p[3])) {
            for (uint32_t i = 7; i < n; i++) {
                if (p[0] & COND_WRITE_MEMORY) {
                    a6xx_write32(g, a6xx_addr(p[5], p[6]) + (i - 7) * 4, p[i]);
                } else {
                    a6xx_reg_write(s, p[5] + i - 7, p[i]);
                }
            }
        }
        break;
    case CP_COND_EXEC:
        if (a6xx_metal_needs_flush_for_addr(g, a6xx_addr(p[0], p[1])) ||
            a6xx_metal_needs_flush_for_addr(g, a6xx_addr(p[2], p[3]))) {
            bql_unlock();
            a6xx_metal_flush(g);
            bql_lock();
        }
        if (!a6xx_read32(g, a6xx_addr(p[0], p[1])) ||
            a6xx_read32(g, a6xx_addr(p[2], p[3])) >= p[4]) {
            *skip = p[5];
        }
        break;
    case CP_COND_REG_EXEC:
        if (!a6xx_condition(s, cp, p)) {
            *skip = extract32(p[n - 1], 0, 24);
        }
        break;
    case CP_REG_TEST:
        if (p[0] & REG_TEST_UPDATE) {
            /* No test: the command itself has the new predicate bits */
            if (n >= 3) {
                cp->predicate = (cp->predicate & ~p[1]) | (p[2] & p[1]);
            }
            break;
        }
        val = a6xx_reg_read(s, extract32(p[0], 0, 18));
        cp->predicate = deposit32(cp->predicate, extract32(p[0], 26, 5), 1,
                                  val >> extract32(p[0], 20, 5));
        break;
    case CP_MEM_WRITE:
        for (uint32_t i = 2; i < n; i++) {
            a6xx_write32(g, a6xx_addr(p[0], p[1]) + (i - 2) * 4, p[i]);
        }
        break;
    case CP_MEM_TO_MEM:
        a6xx_mem_to_mem(g, p, n);
        break;
    case CP_MEMCPY:
        for (uint32_t i = 0; i < p[0]; i++) {
            a6xx_write32(g, a6xx_addr(p[3], p[4]) + i * 4ULL,
                         a6xx_read32(g, a6xx_addr(p[1], p[2]) + i * 4ULL));
        }
        break;
    case CP_REG_TO_MEM:
        a6xx_reg_to_mem(s, p);
        break;
    case CP_MEM_TO_REG:
        a6xx_mem_to_reg(s, p);
        break;
    case CP_REG_RMW:
        reg = extract32(p[0], 0, 18);
        val = a6xx_reg_read(s, reg) &
              (p[0] & RMW_SRC0_IS_REG ? a6xx_reg_read(s, p[1]) : p[1]);
        val = rol32(val, extract32(p[0], 24, 5));
        if (p[0] & RMW_SRC1_ADD) {
            val += p[0] & RMW_SRC1_IS_REG ? a6xx_reg_read(s, p[2]) : p[2];
        } else {
            val |= p[0] & RMW_SRC1_IS_REG ? a6xx_reg_read(s, p[2]) : p[2];
        }
        a6xx_reg_write(s, reg, val);
        break;
    case CP_REG_WRITE:
        for (uint32_t i = 1; i + 1 < n; i += 2) {
            a6xx_reg_write(s, p[i] & 0x3ffff, p[i + 1]);
        }
        break;
    case CP_REG_TO_SCRATCH:
    case CP_SCRATCH_TO_REG:
        for (uint32_t i = 0; i < MAX(extract32(p[0], 24, 3), 1); i++) {
            uint32_t scratch = CP_SCRATCH((extract32(p[0], 20, 3) + i) & 7);

            reg = extract32(p[0], 0, 18) + i;
            if (opcode == CP_REG_TO_SCRATCH) {
                s->regs[scratch] = a6xx_reg_read(s, reg);
            } else {
                a6xx_reg_write(s, reg, s->regs[scratch]);
            }
        }
        break;
    case CP_SCRATCH_WRITE:
        for (uint32_t i = 1; i < n; i++) {
            s->regs[CP_SCRATCH((extract32(p[0], 20, 3) + i - 1) & 7)] = p[i];
        }
        break;
    case CP_EVENT_WRITE:
        if (EVENT_NUMBER(p[0]) == EVENT_BLIT) {
            bql_unlock();
            a6xx_resolve(g);
            bql_lock();
        }
        /* With an address the event reports that all work before is done */
        if (n >= 4) {
            uint64_t ev_addr = a6xx_addr(p[1], p[2]);
            if (cp->depth == 0 || (p[0] & EVENT_WRITE_INTERRUPT) ||
                !a6xx_metal_defer_write32(g, ev_addr, p[3])) {
                bql_unlock();
                a6xx_metal_flush(g);
                bql_lock();
                a6xx_write32(g, ev_addr, p[3]);
            }
        }
        if (p[0] & EVENT_WRITE_INTERRUPT) {
            a6xx_unmap_all(g);
            a6xx_raise(s, INT_CP_CACHE_FLUSH_TS);
        }
        break;
    case CP_INTERRUPT:
        a6xx_unmap_all(g);
        a6xx_raise(s, extract32(p[0], CP_INTERRUPT_SHIFT, 3) <<
                      INT_CP_IB2_SHIFT);
        break;
    case CP_SMMU_TABLE_UPDATE:
        a6xx_table_update(s, p);
        break;
    case CP_WHERE_AM_I:
        /* The place after this command: the driver takes its end for idle */
        a6xx_write32(g, a6xx_addr(p[0], p[1]),
                     cp->depth ? s->regs[CP_RB_RPTR] :
                     (s->regs[CP_RB_RPTR] + 1 + n) &
                     (RB_CNTL_SIZE(s->regs[CP_RB_CNTL]) - 1));
        break;
    case CP_SET_PSEUDO_REG:
        for (uint32_t i = 0; i + 3 <= n; i += 3) {
            cp->pseudo[p[i] % NUM_PSEUDO_REGS] = a6xx_addr(p[i + 1], p[i + 2]);
        }
        break;
    case CP_CONTEXT_SWITCH_YIELD:
        if (a6xx_addr(p[0], p[1])) {
            a6xx_write32(g, a6xx_addr(p[0], p[1]), p[2]);
        }
        /* Within buffers this waits for their end instead */
        if (!cp->depth) {
            cp->yields = true;
            a6xx_write32(g, a6xx_reg64(s->regs, CP_RB_RPTR_ADDR),
                         (s->regs[CP_RB_RPTR] + 1 + n) &
                         (RB_CNTL_SIZE(s->regs[CP_RB_CNTL]) - 1));
        }
        break;
    case CP_DRAW_INDX_OFFSET:
    case CP_DRAW_AUTO:
    case CP_DRAW_INDIRECT:
    case CP_DRAW_INDX_INDIRECT:
    case CP_DRAW_INDIRECT_MULTI:
        if (a6xx_apply_groups(s, cp) == NEXT_STOP) {
            return NEXT_STOP;
        }
        /* Drawing takes long; the rest of the machine goes on meanwhile */
        bql_unlock();
        a6xx_draw(g, opcode, p, n);
        bql_lock();
        break;
    case CP_BLIT:
        bql_unlock();
        a6xx_blit(g);
        bql_lock();
        break;
    case CP_LOAD_STATE6:
    case CP_LOAD_STATE6_GEOM:
    case CP_LOAD_STATE6_FRAG:
        a6xx_load_state(g, p, n);
        break;
    case CP_EXEC_CS:
    case CP_EXEC_CS_INDIRECT:
        qemu_log_mask(LOG_UNIMP, "%s: work 0x%02x\n", TYPE_MSM_A6XX, opcode);
        break;
    default:
        /* Synchronization that always holds here, or hints */
        break;
    }
    return NEXT_CONTINUE;
}

/*
 * Goes on with another ring, as the driver asks for when something urgent
 * comes. Rings only change between the driver's submissions, which set all
 * registers that they need, so none are saved.
 */
static void a6xx_switch_rings(MsmA6xxState *s, A6xxCp *cp)
{
    static const uint8_t saved[][2] = {
        { CP_RB_CNTL - CP_RB_BASE, RING_CNTL },
        { CP_RB_RPTR - CP_RB_BASE, RING_RPTR },
        { CP_RB_WPTR - CP_RB_BASE, RING_WPTR },
        { CP_RB_RPTR_ADDR - CP_RB_BASE, RING_RPTR_ADDR },
        { CP_RB_RPTR_ADDR + 1 - CP_RB_BASE, RING_RPTR_ADDR + 4 },
        { 0, RING_BASE },
        { 1, RING_BASE + 4 },
    };
    MsmA6xxGfx *g = s->gfx;
    uint64_t from = cp->pseudo[PSEUDO_SAVE_ADDR];
    uint64_t to = a6xx_reg64(s->regs, CP_CONTEXT_SWITCH_RESTORE_ADDR);
    uint64_t table = a6xx_reg64(s->regs, CP_CONTEXT_SWITCH_SMMU_INFO);

    for (int i = 0; i < ARRAY_SIZE(saved); i++) {
        uint32_t *reg = &s->regs[CP_RB_BASE + saved[i][0]];

        if (from) {
            a6xx_write32(g, from + saved[i][1], *reg);
        }
        *reg = a6xx_read32(g, to + saved[i][1]);
    }
    if (table) {
        const uint32_t entry[] = {
            a6xx_read32(g, table + TABLE_TTBR0),
            a6xx_read32(g, table + TABLE_TTBR0 + 4),
            a6xx_read32(g, table + TABLE_CONTEXTIDR),
        };

        a6xx_table_update(s, entry);
    }
    a6xx_unmap_all(g);
    memset(cp->group, 0, sizeof(cp->group));
    cp->mode = 0;
    cp->pseudo[PSEUDO_SAVE_ADDR] = to;
    s->regs[CP_CONTEXT_SWITCH_CNTL] &= ~SWITCH_REQUEST;
    a6xx_raise(s, INT_CP_SW);
}

/* Words come from a buffer, or from the ring where "words" is its size */
static uint32_t a6xx_fetch(MsmA6xxState *s, uint64_t addr, uint32_t pos,
                           uint32_t ring_size)
{
    if (ring_size) {
        pos &= ring_size - 1;
    }
    return a6xx_read32(s->gfx, addr + pos * 4ULL);
}

static A6xxNext a6xx_packet(MsmA6xxState *s, A6xxCp *cp, uint64_t addr,
                            uint32_t pos, uint32_t avail, uint32_t ring_size,
                            uint32_t *used)
{
    uint32_t header = a6xx_fetch(s, addr, pos, ring_size);
    uint32_t type = PKT_TYPE(header);
    uint32_t count = type == 4 ? PKT4_COUNT(header) :
                     type == 7 ? PKT7_COUNT(header) : 0;
    A6xxNext next = NEXT_CONTINUE;
    uint32_t skip = 0;

    *used = 0;
    if (count >= avail) {
        if (!ring_size) {
            qemu_log_mask(LOG_GUEST_ERROR, "%s: command 0x%08x at 0x%" PRIx64
                          " crosses the end of its buffer\n", TYPE_MSM_A6XX,
                          header, addr + pos * 4ULL);
            *used = avail;
        }
        return NEXT_CONTINUE;           /* The rest is not written yet */
    }
    if (type == 4) {
        for (uint32_t i = 0; i < count; i++) {
            a6xx_reg_write(s, PKT4_REG(header) + i,
                           a6xx_fetch(s, addr, pos + 1 + i, ring_size));
        }
    } else if (type == 7) {
        g_autofree uint32_t *body = g_new(uint32_t, count + 1);

        for (uint32_t i = 0; i < count; i++) {
            body[i] = a6xx_fetch(s, addr, pos + 1 + i, ring_size);
        }
        next = a6xx_command(s, cp, PKT7_OPCODE(header), body, count, &skip);
    } else if (header) {
        qemu_log_mask(LOG_GUEST_ERROR, "%s: no command: 0x%08x at 0x%" PRIx64
                      "\n", TYPE_MSM_A6XX, header, addr + pos * 4ULL);
    }
    *used = MIN(1 + count + skip, avail);
    return next;
}

static A6xxNext a6xx_run_buffer(MsmA6xxState *s, A6xxCp *cp, uint64_t addr,
                                uint32_t words)
{
    A6xxNext next = NEXT_CONTINUE;

    if (cp->depth == MAX_DEPTH) {
        qemu_log_mask(LOG_GUEST_ERROR, "%s: buffers nested too deeply\n",
                      TYPE_MSM_A6XX);
        return NEXT_CONTINUE;
    }
    cp->depth++;
    for (uint32_t pos = 0, used; pos < words && next == NEXT_CONTINUE;
         pos += used) {
        /* Drivers take a processor whose position does not change for hung */
        if (cp->depth <= 2) {
            uint32_t reg = cp->depth == 1 ? CP_IB1_BASE : CP_IB2_BASE;

            s->regs[reg] = addr;
            s->regs[reg + 1] = addr >> 32;
            s->regs[reg + 2] = words - pos;
        }
        next = a6xx_packet(s, cp, addr, pos, words - pos, 0, &used);
        if (!a6xx_pause(s, cp, false)) {
            next = NEXT_STOP;
        }
    }
    cp->depth--;
    if (cp->depth < 2 && next == NEXT_CONTINUE) {
        s->regs[cp->depth ? CP_IB2_BASE + 2 : CP_IB1_REM_SIZE] = 0;
    }
    return next;
}

/*
 * Linux takes a job for hung after two seconds, "adreno_drawobj_timeout". It
 * then ends the context of the program, and Android's central process is one
 * that crashes from that: the display goes off, and everything starts again.
 * This model can need longer, so it raises the limit in the memory of Linux.
 * The number is found by what is around it, which is there only once.
 */
#define LINUX_FIRST             0x80080000
#define LINUX_LAST              0xbfe80000
#define LINUX_STEP              0x200000
#define LINUX_MAGIC_OFFSET      0x38
#define LINUX_MAGIC             0x644d5241
#define LINUX_SIZE_OFFSET       0x10
#define JOB_LIMIT_WORD          2
#define JOB_LIMIT_MS            30000

static void a6xx_raise_job_limit(void)
{
    static const uint32_t around[] = {
        0, 0, const_le32(2000), const_le32(5), 0, 0
    };

    for (hwaddr base = LINUX_FIRST; base <= LINUX_LAST; base += LINUX_STEP) {
        uint32_t magic = 0, limit = cpu_to_le32(JOB_LIMIT_MS);
        uint64_t size = 0;
        g_autofree uint8_t *image = NULL;
        uint8_t *found;

        address_space_read(&address_space_memory, base + LINUX_MAGIC_OFFSET,
                           MEMTXATTRS_UNSPECIFIED, &magic, sizeof(magic));
        address_space_read(&address_space_memory, base + LINUX_SIZE_OFFSET,
                           MEMTXATTRS_UNSPECIFIED, &size, sizeof(size));
        size = le64_to_cpu(size);
        if (le32_to_cpu(magic) != LINUX_MAGIC || size > 128 * MiB) {
            continue;
        }
        image = g_malloc(size);
        if (address_space_read(&address_space_memory, base,
                               MEMTXATTRS_UNSPECIFIED, image, size)) {
            continue;
        }
        found = memmem(image, size, around, sizeof(around));
        if (found && !memmem(found + 4, image + size - found - 4, around,
                             sizeof(around))) {
            address_space_write(&address_space_memory,
                                base + (found - image) + JOB_LIMIT_WORD * 4,
                                MEMTXATTRS_UNSPECIFIED, &limit, sizeof(limit));
            info_report("%s: jobs may take %d s", TYPE_MSM_A6XX,
                        JOB_LIMIT_MS / 1000);
            return;
        }
    }
    warn_report("%s: Linux may end programs whose pictures take 2 s",
                TYPE_MSM_A6XX);
}

static void a6xx_run_ring(MsmA6xxState *s, A6xxCp *cp)
{
    while (a6xx_pause(s, cp, false)) {
        uint32_t size = RB_CNTL_SIZE(s->regs[CP_RB_CNTL]);
        uint32_t pos = s->regs[CP_RB_RPTR];
        uint32_t avail = (s->regs[CP_RB_WPTR] - pos) & (size - 1);
        uint64_t rptr_addr = a6xx_reg64(s->regs, CP_RB_RPTR_ADDR);
        uint32_t used;

        if (s->regs[CP_CONTEXT_SWITCH_CNTL] & SWITCH_REQUEST &&
            (!avail || cp->yields)) {
            a6xx_switch_rings(s, cp);
            continue;
        }
        cp->yields = false;
        if (!avail ||
            a6xx_packet(s, cp, a6xx_reg64(s->regs, CP_RB_BASE), pos, avail,
                        size, &used) == NEXT_STOP || !used) {
            break;
        }
        s->regs[CP_RB_RPTR] = (pos + used) & (size - 1);
        if (!(s->regs[CP_RB_CNTL] & RB_CNTL_NO_UPDATE) && rptr_addr) {
            a6xx_write32(s->gfx, rptr_addr, s->regs[CP_RB_RPTR]);
        }
    }
    a6xx_unmap_all(s->gfx);
}

static void *a6xx_thread(void *opaque)
{
    MsmA6xxState *s = opaque;
    A6xxCp cp = { 0 };

    rcu_register_thread();
    bql_lock();
    while (!s->stopping) {
        if (s->resets != cp.resets) {
            memset(&cp, 0, sizeof(cp));
            cp.resets = s->resets;
        }
        if (runstate_is_running() && a6xx_is_busy(s)) {
            uint32_t before = s->regs[CP_RB_RPTR];

            if (!s->patient) {
                s->patient = true;
                a6xx_raise_job_limit();
            }
            s->busy = true;
            a6xx_run_ring(s, &cp);
            s->busy = false;
            qemu_cond_broadcast(&s->idle);
            if (s->regs[CP_RB_RPTR] != before) {
                continue;
            }
        }
        if (s->resets == cp.resets && !s->stopping) {
            qemu_cond_wait_bql(&s->cond);
        }
    }
    bql_unlock();
    rcu_unregister_thread();
    return NULL;
}

/* Memory must not change any more once the machine has stopped */
static void a6xx_vm_state_change(void *opaque, bool running, RunState state)
{
    MsmA6xxState *s = opaque;

    if (running) {
        qemu_cond_signal(&s->cond);
    }
    while (!running && s->busy) {
        qemu_cond_wait_bql(&s->idle);
    }
}

static uint64_t a6xx_read(void *opaque, hwaddr addr, unsigned size)
{
    return a6xx_reg_read(opaque, addr / 4);
}

static void a6xx_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    a6xx_reg_write(opaque, addr / 4, val);
}

static const MemoryRegionOps a6xx_ops = {
    .read = a6xx_read,
    .write = a6xx_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static const MemoryRegionOps a6xx_gmu_ops = {
    .read = a6xx_gmu_read,
    .write = a6xx_gmu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static void a6xx_reset_hold(Object *obj, ResetType type)
{
    MSM_A6XX(obj)->patient = false;
    a6xx_reset_regs(MSM_A6XX(obj));
    a6xx_gmu_reset(MSM_A6XX(obj));
}

static void a6xx_realize(DeviceState *dev, Error **errp)
{
    MsmA6xxState *s = MSM_A6XX(dev);

    if (!s->dma_mr || !s->gmu_dma_mr) {
        error_setg(errp, "%s: 'dma-mr' or 'gmu-dma-mr' not set", TYPE_MSM_A6XX);
        return;
    }
    address_space_init(&s->dma_as, s->dma_mr, TYPE_MSM_A6XX);
    address_space_init(&s->gmu_as, s->gmu_dma_mr, TYPE_MSM_A6XX "-gmu");
    s->gfx->as = &s->dma_as;
    s->gfx->regs = s->regs;
    a6xx_metal_init(s->gfx);
    s->stopping = false;
    s->vmstate_change =
        qemu_add_vm_change_state_handler(a6xx_vm_state_change, s);
    qemu_thread_create(&s->thread, "adreno", a6xx_thread, s,
                       QEMU_THREAD_JOINABLE);
}

static void a6xx_unrealize(DeviceState *dev)
{
    MsmA6xxState *s = MSM_A6XX(dev);

    qemu_del_vm_change_state_handler(s->vmstate_change);
    s->stopping = true;
    qemu_cond_signal(&s->cond);
    bql_unlock();
    qemu_thread_join(&s->thread);
    a6xx_metal_destroy(s->gfx);
    bql_lock();
    address_space_destroy(&s->dma_as);
    address_space_destroy(&s->gmu_as);
}

static void a6xx_init(Object *obj)
{
    MsmA6xxState *s = MSM_A6XX(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &a6xx_ops, s, TYPE_MSM_A6XX,
                          MSM_A6XX_MMIO_SIZE);
    memory_region_init_io(&s->gmu_iomem, obj, &a6xx_gmu_ops, s,
                          TYPE_MSM_A6XX "-gmu", MSM_A6XX_GMU_MMIO_SIZE);
    /* The messages are in memory, never in its own registers */
    s->iomem.disable_reentrancy_guard = true;
    s->gmu_iomem.disable_reentrancy_guard = true;
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_init_mmio(sbd, &s->gmu_iomem);
    sysbus_init_irq(sbd, &s->irq);
    sysbus_init_irq(sbd, &s->hfi_irq);
    sysbus_init_irq(sbd, &s->gmu_irq);
    s->gfx = qemu_memalign(64, sizeof(*s->gfx));
    memset(s->gfx, 0, sizeof(*s->gfx));
    qemu_cond_init(&s->cond);
    qemu_cond_init(&s->idle);
}

static void a6xx_finalize(Object *obj)
{
    MsmA6xxState *s = MSM_A6XX(obj);

    qemu_cond_destroy(&s->cond);
    qemu_cond_destroy(&s->idle);
    a6xx_shader_cleanup(s->gfx);
    qemu_vfree(s->gfx);
}

static const Property a6xx_properties[] = {
    DEFINE_PROP_LINK("dma-mr", MsmA6xxState, dma_mr, TYPE_MEMORY_REGION,
                     MemoryRegion *),
    DEFINE_PROP_LINK("gmu-dma-mr", MsmA6xxState, gmu_dma_mr,
                     TYPE_MEMORY_REGION, MemoryRegion *),
    DEFINE_PROP_UINT32("smmu-base", MsmA6xxState, smmu_base, 0),
};

static const VMStateDescription vmstate_a6xx = {
    .name = TYPE_MSM_A6XX,
    .unmigratable = 1,
};

static void a6xx_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->desc = "Qualcomm Adreno 619 graphics processor";
    dc->realize = a6xx_realize;
    dc->unrealize = a6xx_unrealize;
    dc->vmsd = &vmstate_a6xx;
    device_class_set_props(dc, a6xx_properties);
    rc->phases.hold = a6xx_reset_hold;
}

static const TypeInfo a6xx_types[] = {
    {
        .name = TYPE_MSM_A6XX,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(MsmA6xxState),
        .instance_init = a6xx_init,
        .instance_finalize = a6xx_finalize,
        .class_init = a6xx_class_init,
    },
};

DEFINE_TYPES(a6xx_types)

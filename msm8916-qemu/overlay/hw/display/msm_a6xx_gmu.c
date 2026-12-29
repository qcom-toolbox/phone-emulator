/*
 * Qualcomm Adreno 619 graphics processor: power controller (GMU)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A small processor that turns the graphics processor on and off. Its firmware
 * is accepted but not run: this does what the driver expects of it. They talk
 * through queues in memory ("HFI") and through requests that keep the graphics
 * processor awake ("OOB"). All power states are reached at once.
 *
 * Registers are from Mesa's a6xx_gmu.xml, and what the driver waits for is from
 * the KGSL driver in the kernel of the Fairphone 4.
 */

#include "qemu/osdep.h"
#include "hw/core/irq.h"
#include "msm_a6xx_internal.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "system/dma.h"

/* Registers have the numbers that they have for the graphics processor */
#define GMU_FIRST_REG               0x1a800

#define GMU_GX_SPTPRAC_POWER_CONTROL 0x1a881
#define   SPTPRAC_POWER_OFF             BIT(0)
#define GMU_BOOT_SLUMBER_OPTION     0x1cbf8
#define   OPTION_SLUMBER                1
#define GMU_DCVS_RETURN             0x1cbff
#define GMU_CM3_SYSRESET            0x1f800
#define GMU_CM3_FW_INIT_RESULT      0x1f81c
#define   FW_INIT_DONE                  0xbabeface
#define GMU_ALWAYS_ON_COUNTER_L     0x1f888
#define GMU_ALWAYS_ON_COUNTER_H     0x1f889
#define GMU_PWR_COL_INTER_FRAME_CTRL 0x1f8c0
#define   INTER_FRAME_SPTPRAC           BIT(1)
#define   INTER_FRAME_IFPC              BIT(2)
#define GMU_SPTPRAC_PWR_CLK_STATUS  0x1f8d0
#define   STATUS_SPTPRAC_OFF            BIT(2)
#define   STATUS_SPTPRAC_ON             BIT(3)
#define   STATUS_GX_OFF                 (BIT(6) | BIT(7))
#define GMU_RPMH_POWER_STATE        0x1f8ec
#define   POWER_SPTPRAC_COLLAPSE        2
#define   POWER_IFPC                    3
#define   POWER_SLUMBER                 15
#define GMU_HFI_CTRL_STATUS         0x1f980
#define GMU_HFI_QTBL_ADDR           0x1f985
#define GMU_HFI_CTRL_INIT           0x1f986
#define GMU_GMU2HOST_INTR_SET       0x1f990
#define GMU_GMU2HOST_INTR_CLR       0x1f991
#define GMU_GMU2HOST_INTR_INFO      0x1f992
#define GMU_GMU2HOST_INTR_MASK      0x1f993
#define GMU_HOST2GMU_INTR_SET       0x1f994
#define   INTR_MESSAGE                  BIT(0)
#define   INTR_OOB_REQUESTS             0x00ff0000
#define   INTR_OOB_ACKS                 0xff000000
#define   INTR_OOB_BOOT_SLUMBER         BIT(22)
#define   INTR_OOB_DCVS                 BIT(23)
#define GMU_RSCC_CONTROL_REQ        0x23b07
#define   RSCC_SLEEP                    BIT(0)
#define   RSCC_WAKE                     BIT(1)
#define GMU_RSCC_CONTROL_ACK        0x23b08
#define GPU_CX_BUSY_STATUS          0x23b0c
#define   CX_BUSY                       BIT(23)
#define GMU_AO_SPARE_CNTL           0x23b16
#define   SPARE_KEEP_ALIVE              BIT(1)
#define RSCC_SEQ_BUSY_DRV0          0x23404
#define RSCC_TCS_STATUS(n)          (0x23746 + (n) * 0xa8)
#define RSCC_NUM_TCS                4

/* Queues in memory, all in words but the addresses */
#define HFI_NUM_QUEUES_AT           4
#define HFI_HEADER(q)               (0x18 + (q) * 0x30)
#define HFI_ENABLED                 0x00
#define HFI_ADDRESS                 0x04
#define HFI_SIZE                    0x0c
#define HFI_READ_INDEX              0x28
#define HFI_WRITE_INDEX             0x2c
#define HFI_COMMANDS                0
#define HFI_MESSAGES                1

#define MSG_ID(h)                   extract32(h, 0, 8)
#define MSG_SIZE(h)                 extract32(h, 8, 8)
#define MSG_MAX_SIZE                256
#define MSG_FW_VERSION              1
#define MSG_ACK                     126
#define MSG_ACK_TYPE                (2u << 16)
/*
 * Versions from 2 on use another protocol. That the version is not in the
 * firmware's own header makes the driver ask for it.
 */
#define FIRMWARE_VERSION            0x10000000

static uint32_t *gmu_reg(MsmA6xxState *s, uint32_t reg)
{
    return &s->gmu[reg - GMU_FIRST_REG];
}

static void gmu_update_irq(MsmA6xxState *s)
{
    qemu_set_irq(s->hfi_irq, (*gmu_reg(s, GMU_GMU2HOST_INTR_INFO) &
                              ~*gmu_reg(s, GMU_GMU2HOST_INTR_MASK)) != 0);
}

static uint32_t gmu_mem_read(MsmA6xxState *s, uint32_t addr)
{
    uint32_t val = 0;

    ldl_le_dma(&s->gmu_as, addr, &val, MEMTXATTRS_UNSPECIFIED);
    return val;
}

static void gmu_mem_write(MsmA6xxState *s, uint32_t addr, uint32_t val)
{
    stl_le_dma(&s->gmu_as, addr, val, MEMTXATTRS_UNSPECIFIED);
}

static void gmu_send(MsmA6xxState *s, const uint32_t *msg, uint32_t n)
{
    uint32_t header = *gmu_reg(s, GMU_HFI_QTBL_ADDR) + HFI_HEADER(HFI_MESSAGES);
    uint32_t addr = gmu_mem_read(s, header + HFI_ADDRESS);
    uint32_t size = gmu_mem_read(s, header + HFI_SIZE);
    uint32_t index = gmu_mem_read(s, header + HFI_WRITE_INDEX);

    if (!size) {
        return;
    }
    for (uint32_t i = 0; i < n; i++) {
        gmu_mem_write(s, addr + index % size * 4, msg[i]);
        index = (index + 1) % size;
    }
    gmu_mem_write(s, header + HFI_WRITE_INDEX, index);
    *gmu_reg(s, GMU_GMU2HOST_INTR_INFO) |= INTR_MESSAGE;
}

/* Agrees to everything. What to do it learns from registers and requests. */
static void gmu_receive(MsmA6xxState *s)
{
    uint32_t header = *gmu_reg(s, GMU_HFI_QTBL_ADDR) + HFI_HEADER(HFI_COMMANDS);
    uint32_t addr = gmu_mem_read(s, header + HFI_ADDRESS);
    uint32_t size = gmu_mem_read(s, header + HFI_SIZE);
    uint32_t read = gmu_mem_read(s, header + HFI_READ_INDEX);
    uint32_t write = gmu_mem_read(s, header + HFI_WRITE_INDEX);

    if (!size || read >= size || write >= size) {
        qemu_log_mask(LOG_GUEST_ERROR, "%s: message queue of %d words, %d, "
                      "%d\n", TYPE_MSM_A6XX, size, read, write);
        return;
    }
    while (read != write) {
        uint32_t msg = gmu_mem_read(s, addr + read * 4);
        uint32_t left = (write + size - read) % size;
        uint32_t ack[4] = { 0, msg, 0, FIRMWARE_VERSION };
        uint32_t n = MSG_ID(msg) == MSG_FW_VERSION ? 4 : 3;

        if (!MSG_SIZE(msg)) {
            read = write;
            break;
        }
        ack[0] = MSG_ACK | n << 8 | MSG_ACK_TYPE | (msg & 0xfff00000);
        gmu_send(s, ack, n);
        read = (read + MIN(MSG_SIZE(msg), left)) % size;
    }
    gmu_mem_write(s, header + HFI_READ_INDEX, read);
}

/* It falls asleep as soon as nothing keeps it awake */
static uint32_t gmu_power_state(MsmA6xxState *s)
{
    uint32_t ctrl = *gmu_reg(s, GMU_PWR_COL_INTER_FRAME_CTRL);

    if (*gmu_reg(s, GMU_RPMH_POWER_STATE) == POWER_SLUMBER) {
        return POWER_SLUMBER;
    }
    if (s->gmu_oob || a6xx_is_busy(s) ||
        *gmu_reg(s, GMU_AO_SPARE_CNTL) & SPARE_KEEP_ALIVE) {
        return 0;
    }
    return ctrl & INTER_FRAME_IFPC ? POWER_IFPC :
           ctrl & INTER_FRAME_SPTPRAC ? POWER_SPTPRAC_COLLAPSE : 0;
}

static void gmu_request(MsmA6xxState *s, uint32_t val)
{
    uint32_t *status = gmu_reg(s, GMU_SPTPRAC_PWR_CLK_STATUS);

    if (val & INTR_OOB_BOOT_SLUMBER) {
        if (*gmu_reg(s, GMU_BOOT_SLUMBER_OPTION) == OPTION_SLUMBER) {
            *gmu_reg(s, GMU_RPMH_POWER_STATE) = POWER_SLUMBER;
            *status = STATUS_GX_OFF | STATUS_SPTPRAC_OFF;
            a6xx_reset_regs(s);
        } else {
            *gmu_reg(s, GMU_RPMH_POWER_STATE) = 0;
            *status = STATUS_SPTPRAC_ON;
        }
    }
    if (val & INTR_OOB_DCVS) {
        *gmu_reg(s, GMU_DCVS_RETURN) = 0;
    }
    s->gmu_oob |= val & INTR_OOB_REQUESTS;
    s->gmu_oob &= ~((val & INTR_OOB_ACKS) >> 8);
    /* The bits of the acknowledgements clear them */
    *gmu_reg(s, GMU_GMU2HOST_INTR_INFO) &= ~(val & INTR_OOB_ACKS);
    *gmu_reg(s, GMU_GMU2HOST_INTR_INFO) |= (val & INTR_OOB_REQUESTS) << 8;
    if (val & INTR_MESSAGE) {
        gmu_receive(s);
    }
}

uint64_t a6xx_gmu_read(void *opaque, hwaddr addr, unsigned size)
{
    MsmA6xxState *s = opaque;
    uint32_t reg = GMU_FIRST_REG + addr / 4;
    uint64_t count = muldiv64(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), 19200000,
                              NANOSECONDS_PER_SECOND);

    for (int i = 0; i < RSCC_NUM_TCS; i++) {
        if (reg == RSCC_TCS_STATUS(i)) {
            return 1;                   /* Idle */
        }
    }
    switch (reg) {
    case GMU_ALWAYS_ON_COUNTER_L:
        return (uint32_t)count;
    case GMU_ALWAYS_ON_COUNTER_H:
        return count >> 32;
    case GMU_RPMH_POWER_STATE:
        return gmu_power_state(s);
    case GMU_SPTPRAC_PWR_CLK_STATUS:
        switch (gmu_power_state(s)) {
        case POWER_IFPC:
            return STATUS_GX_OFF | STATUS_SPTPRAC_OFF;
        case POWER_SPTPRAC_COLLAPSE:
            return STATUS_SPTPRAC_OFF;
        }
        return *gmu_reg(s, reg);
    case GPU_CX_BUSY_STATUS:
        return a6xx_is_busy(s) ? CX_BUSY : 0;
    case GMU_RSCC_CONTROL_ACK:
        return *gmu_reg(s, GMU_RSCC_CONTROL_REQ);
    case RSCC_SEQ_BUSY_DRV0:
        return !!(*gmu_reg(s, GMU_RSCC_CONTROL_REQ) & RSCC_SLEEP);
    default:
        return *gmu_reg(s, reg);
    }
}

void a6xx_gmu_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    MsmA6xxState *s = opaque;
    uint32_t reg = GMU_FIRST_REG + addr / 4;
    uint32_t *status = gmu_reg(s, GMU_SPTPRAC_PWR_CLK_STATUS);

    switch (reg) {
    case GMU_CM3_SYSRESET:
        /* It is held in reset at first, without anyone having asked for it */
        if (!val) {
            /* The graphics processor had no power before */
            a6xx_reset_regs(s);
            s->gmu_oob = 0;
            *gmu_reg(s, GMU_CM3_FW_INIT_RESULT) = FW_INIT_DONE;
            *gmu_reg(s, GMU_RPMH_POWER_STATE) = 0;
        }
        *gmu_reg(s, reg) = val;
        break;
    case GMU_HFI_CTRL_INIT:
        *gmu_reg(s, GMU_HFI_CTRL_STATUS) = val & 1;
        break;
    case GMU_GX_SPTPRAC_POWER_CONTROL:
        *gmu_reg(s, reg) = val;
        *status &= ~(STATUS_SPTPRAC_ON | STATUS_SPTPRAC_OFF);
        *status |= val & SPTPRAC_POWER_OFF ? STATUS_SPTPRAC_OFF
                                           : STATUS_SPTPRAC_ON;
        break;
    case GMU_GMU2HOST_INTR_SET:
        *gmu_reg(s, GMU_GMU2HOST_INTR_INFO) |= val;
        break;
    case GMU_GMU2HOST_INTR_CLR:
        *gmu_reg(s, GMU_GMU2HOST_INTR_INFO) &= ~val;
        break;
    case GMU_HOST2GMU_INTR_SET:
        gmu_request(s, val);
        break;
    case GMU_GMU2HOST_INTR_INFO:
    case GMU_SPTPRAC_PWR_CLK_STATUS:
        return;
    default:
        *gmu_reg(s, reg) = val;
        break;
    }
    gmu_update_irq(s);
}

void a6xx_gmu_reset(MsmA6xxState *s)
{
    memset(s->gmu, 0, sizeof(s->gmu));
    s->gmu_oob = 0;
    *gmu_reg(s, GMU_GMU2HOST_INTR_MASK) = UINT32_MAX;
    *gmu_reg(s, GMU_SPTPRAC_PWR_CLK_STATUS) = STATUS_GX_OFF |
                                              STATUS_SPTPRAC_OFF;
    gmu_update_irq(s);
}

/*
 * Boot stub: stands in for SBL1 and TrustZone on the DragonBoard 410c.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The original SBL1 and TZ are closed and cannot run yet. This stub does the
 * part of their job that aboot (Little Kernel) depends on:
 *  - describe the board and its RAM in shared memory (SMEM);
 *  - hand interrupts and timers to the non-secure world;
 *  - enter aboot in AArch32 non-secure supervisor mode;
 *  - answer a few secure monitor calls.
 * It is guest code, not part of the hardware model.
 *
 * SMEM layout and call numbers from Little Kernel (platform/msm_shared).
 */
#include <stdint.h>

#define REG(a) (*(volatile uint32_t *)(uintptr_t)(a))

#define SMEM_BASE               0x86300000u
#define SMEM_SIZE               0x100000u
#define SMEM_TOC                0xd0u
#define SMEM_NUM_ITEMS          512u
#define SMEM_BOARD_INFO         137
#define SMEM_RAM_PARTITIONS     402
#define SMEM_SBL_VERSION_INDEX  7

#define GICD                    0x0b000000u
#define GICC                    0x0b002000u
#define QTIMER_AC               0x0b020000u

/* Board identity, which the original SBL1 reads from the CDT */
#ifdef BOARD_WT88047
#define BOARD_MSM_ID            206             /* MSM8916 */
#define BOARD_MSM_VERSION       0x10000
#define BOARD_HW_PLATFORM       11              /* QRD */
#define BOARD_PLATFORM_VERSION  0x10001
#define BOARD_SUBTYPE           7               /* SKUM */
#else
#define BOARD_MSM_ID            247             /* APQ8016 */
#define BOARD_MSM_VERSION       0x10000
#define BOARD_HW_PLATFORM       24              /* SBC: single board computer */
#define BOARD_PLATFORM_VERSION  0x10000
#define BOARD_SUBTYPE           0
#endif

struct board_info {
    uint32_t format, msm_id, msm_version;
    char build_id[32];
    uint32_t raw_msm_id, raw_msm_version, hw_platform;
    uint32_t platform_version, fused_chip, platform_subtype;
    struct { uint32_t type, version; } pmic[3];
    uint32_t foundry_id;
};

struct ram_partition {
    char name[16];
    uint64_t start, size;
    uint32_t attr, category, domain, type, num_partitions, reserved[3];
};

struct ram_table {
    uint32_t magic[2], version, reserved1, len, reserved2;
    struct ram_partition parts[32];
};

/* The compiler may call these */
void *memset(void *d, int c, unsigned long n)
{
    volatile uint8_t *p = d;
    while (n--) {
        *p++ = c;
    }
    return d;
}

void *memcpy(void *d, const void *s, unsigned long n)
{
    volatile uint8_t *p = d;
    const uint8_t *q = s;
    while (n--) {
        *p++ = *q++;
    }
    return d;
}

static uint32_t smem_free;

static void *smem_alloc(unsigned item, uint32_t size)
{
    uint32_t toc = SMEM_BASE + SMEM_TOC + item * 16;
    uint32_t offset = smem_free;

    size = (size + 7) & ~7u;
    smem_free += size;
    REG(toc + 4) = offset;
    REG(toc + 8) = size;
    REG(toc + 12) = 0;
    REG(toc) = 1;
    return (void *)(uintptr_t)(SMEM_BASE + offset);
}

static void setup_smem(void)
{
    struct board_info *board;
    struct ram_table *ram;

    memset((void *)(uintptr_t)SMEM_BASE, 0, SMEM_SIZE);
    smem_free = SMEM_TOC + SMEM_NUM_ITEMS * 16;

    board = smem_alloc(SMEM_BOARD_INFO, sizeof(*board));
    board->format = 8;                  /* 0.8 */
    board->msm_id = BOARD_MSM_ID;
    board->msm_version = BOARD_MSM_VERSION;
    board->hw_platform = BOARD_HW_PLATFORM;
    board->platform_version = BOARD_PLATFORM_VERSION;
    board->platform_subtype = BOARD_SUBTYPE;
    board->pmic[0].type = 11;           /* PM8916 */
    board->pmic[0].version = 0x20000;

    ram = smem_alloc(SMEM_RAM_PARTITIONS, sizeof(*ram));
    ram->magic[0] = 0x9da5e0a8;
    ram->magic[1] = 0xaf9ec4e2;
    ram->version = 1;
    ram->len = 1;
    ram->parts[0].start = 0x80000000;
    ram->parts[0].size = RAM_SIZE;
    ram->parts[0].attr = 1;             /* Read/write */
    ram->parts[0].category = 14;        /* SDRAM */
    ram->parts[0].domain = 1;           /* Applications processor */
    ram->parts[0].type = 1;             /* System memory */
    ram->parts[0].num_partitions = 1;

    /* Header: version of the SBL allocator, then the heap state */
    REG(SMEM_BASE + 64 + SMEM_SBL_VERSION_INDEX * 4) = 11 << 16;
    REG(SMEM_BASE + 196) = smem_free;
    REG(SMEM_BASE + 200) = SMEM_SIZE - smem_free;
    REG(SMEM_BASE + 192) = 1;
}

void stub_setup(void)
{
    setup_smem();

    /* All interrupts belong to the non-secure world */
    for (int i = 0; i < 9; i++) {
        REG(GICD + 0x80 + 4 * i) = 0xffffffff;
    }
    REG(GICC + 4) = 0xff;
    /* Every timer frame can be used from the non-secure world */
    REG(QTIMER_AC + 4) = 0x7f;
    for (int i = 0; i < 7; i++) {
        REG(QTIMER_AC + 0x40 + 4 * i) = 0x3f;
    }
}

/* Function numbers without the "atomic" bit 31 */
#define SIP_IO_READ             0x02000501
#define SIP_IO_WRITE            0x02000502
#define SIP_IS_CALL_AVAILABLE   0x02000601
#define SIP_FEATURE_VERSION     0x02000603
#define SIP_SECURE_BOOT_STATE   0x02000604
#define SIP_RANDOM              0x02000a01
#define SIP_XPU_ERROR_FATAL     0x02000c0e

static int smc_known(uint32_t fn)
{
    return fn == SIP_IO_READ || fn == SIP_IO_WRITE ||
           fn == SIP_IS_CALL_AVAILABLE || fn == SIP_FEATURE_VERSION ||
           fn == SIP_SECURE_BOOT_STATE ||
           fn == SIP_RANDOM || fn == SIP_XPU_ERROR_FATAL;
}

/* Not secure: the hardware generator is not modelled yet */
static void fill_random(uint8_t *buf, uint32_t len)
{
    uint64_t v;

    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(v));
    while (len--) {
        v = v * 6364136223846793005u + 1442695040888963407u;
        *buf++ = v >> 56;
    }
}

/*
 * Older callers, like the Redmi 2's aboot, put arguments and results in
 * memory instead of registers.
 */
struct legacy_cmd {
    uint32_t len, buf_offset, resp_offset, id;
};

struct legacy_resp {
    uint32_t len, buf_offset, is_complete;
};

#define LEGACY_ID(service, command)     ((service) << 10 | (command))

static uint32_t legacy_call(uint32_t addr)
{
    struct legacy_cmd *cmd = (void *)(uintptr_t)addr;
    uint32_t *arg = (void *)(uintptr_t)(addr + cmd->buf_offset);
    struct legacy_resp *resp = (void *)(uintptr_t)(addr + cmd->resp_offset);
    uint32_t *ret = (void *)(resp + 1);

    resp->buf_offset = sizeof(*resp);
    switch (cmd->id) {
    case LEGACY_ID(0xc, 0x2):           /* Restore secure configuration */
    case LEGACY_ID(0xc, 0xe):           /* XPU violations are fatal */
        ret[0] = 0;
        break;
    case LEGACY_ID(0x6, 0x3):           /* Feature version */
        ret[0] = 1 << 22;
        break;
    case LEGACY_ID(0x6, 0x1):           /* Is this call available? */
        ret[0] = arg[0] == LEGACY_ID(0xc, 0x2);
        break;
    default:
        return 0xffffffff;
    }
    resp->len = sizeof(*resp) + 4;
    resp->is_complete = 1;
    return 0;
}

void stub_smc(uint64_t *x)
{
    uint32_t fn = (uint32_t)x[0] & 0x7fffffff;

    if ((uint32_t)x[0] == 1) {
        x[0] = legacy_call((uint32_t)x[2]);
        return;
    }

    x[0] = 0;
    switch (fn) {
    case SIP_IS_CALL_AVAILABLE:
        x[1] = smc_known((uint32_t)x[2]);
        break;
    case SIP_FEATURE_VERSION:
        /* 1.0: with 2.0, aboot has TZ decrypt every image it flashes */
        x[1] = 1 << 22;
        break;
    case SIP_SECURE_BOOT_STATE:
        /* The check bits are set when secure boot is off */
        x[1] = 5;
        break;
    case SIP_RANDOM:
        fill_random((uint8_t *)(uintptr_t)(uint32_t)x[2], (uint32_t)x[3]);
        break;
    case SIP_XPU_ERROR_FATAL:
        /* No memory protection units to configure */
        x[1] = 0;
        break;
    case SIP_IO_READ:
        x[1] = REG((uint32_t)x[2]);
        break;
    case SIP_IO_WRITE:
        REG((uint32_t)x[2]) = (uint32_t)x[3];
        break;
    default:
        x[0] = 0xffffffff;
        break;
    }
}

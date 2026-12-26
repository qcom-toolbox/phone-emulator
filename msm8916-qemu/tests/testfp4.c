/* Bare-metal checks for the Fairphone 4 machine. Prints PASS/FAIL per block. */
#include <stdint.h>

#define R(a) (*(volatile uint32_t *)(uintptr_t)(a))
#define UART  0x0098c000
#define GICD  0x17a00000
#define GICR  0x17a60000
#define UFS   0x01d84000
#define UART_IRQ    (32 + 356)
#define UFS_IRQ     (32 + 265)
#define QTIMER_IRQ  (32 + 9)            /* Frame 1 */
#define QTIMER      0x17c23000
#define TIMER_IRQ   (16 + 2)
#define NUM_CPUS    8
#define BLOCK       4096
#define mrs(r) ({ uint64_t v; asm volatile("mrs %0, " #r : "=r"(v)); v; })
#define msr(r, v) asm volatile("msr " #r ", %0; isb" :: "r"((uint64_t)(v)))

extern char _start[];
static volatile uint32_t irq_seen[1020], cores_up;
static volatile uint64_t core_mpidr[NUM_CPUS], core_midr[NUM_CPUS];
static volatile char rx[64];
static volatile uint32_t rx_len;
static int failures;

/* The compiler calls this to clear arrays */
void *memset(void *p, int c, unsigned long n)
{
    volatile uint8_t *b = p;

    while (n--) {
        *b++ = c;
    }
    return p;
}

/* Same sequence as Linux's early console */
static void puts_(const char *s)
{
    uint32_t n = 0;

    while (s[n]) {
        n++;
    }
    R(UART + 0x270) = n;
    R(UART + 0x600) = 1 << 27;
    for (uint32_t i = 0; i < n; i += 4) {
        uint32_t w = 0;

        for (uint32_t j = 0; j < 4 && i + j < n; j++) {
            w |= (uint32_t)(uint8_t)s[i + j] << (8 * j);
        }
        R(UART + 0x700) = w;
    }
    while (!(R(UART + 0x610) & 1)) { }
    R(UART + 0x618) = 1;
}

static void hex(uint64_t v)
{
    char b[17];

    for (int i = 15; i >= 0; i--, v >>= 4) {
        b[i] = "0123456789abcdef"[v & 15];
    }
    b[16] = 0;
    puts_(b);
}

static void check(const char *name, int ok)
{
    puts_(ok ? "PASS " : "FAIL ");
    puts_(name);
    puts_("\r\n");
    failures += !ok;
}

static uint64_t now(void)
{
    asm volatile("isb");
    return mrs(cntpct_el0);
}

static int wait_irq(int id, uint32_t before)
{
    uint64_t end = now() + 19200000 * 2;

    while (irq_seen[id] == before && now() < end) { }
    return irq_seen[id] != before;
}

void irq_handler(void)
{
    uint32_t id = mrs(S3_0_C12_C12_0);      /* ICC_IAR1_EL1 */

    if (id >= 1020) {
        return;
    }
    if (id == TIMER_IRQ) {
        msr(cntp_ctl_el0, 0);
    } else if (id == QTIMER_IRQ) {
        R(QTIMER + 0x2c) = 0;
    } else if (id == UFS_IRQ) {
        R(UFS + 0x20) = R(UFS + 0x20);
    } else if (id == UART_IRQ) {
        uint32_t st = R(UART + 0x640), fifo = R(UART + 0x804);
        uint32_t words = fifo & 0x1ffffff, last = (fifo >> 28) & 7;

        R(UART + 0x648) = st;
        for (uint32_t i = 0; i < words; i++) {
            uint32_t w = R(UART + 0x780);
            uint32_t n = i == words - 1 && last ? last : 4;

            for (uint32_t j = 0; j < n && rx_len < sizeof(rx); j++) {
                rx[rx_len++] = w >> (8 * j);
            }
        }
    }
    irq_seen[id]++;
    msr(S3_0_C12_C12_1, id);                /* ICC_EOIR1_EL1 */
}

void sync_handler(void)
{
    puts_("FAIL exception, ESR ");
    hex(mrs(esr_el2));
    puts_(" ELR ");
    hex(mrs(elr_el2));
    puts_("\r\nRESULT: FAIL\r\n");
}

void secondary_main(uint64_t core)
{
    core_mpidr[core] = mrs(mpidr_el1);
    core_midr[core] = mrs(midr_el1);
    asm volatile("dmb sy");
    __atomic_fetch_add(&cores_up, 1, __ATOMIC_SEQ_CST);
}

static uint64_t smc(uint64_t fn, uint64_t a, uint64_t b, uint64_t c)
{
    register uint64_t x0 asm("x0") = fn;
    register uint64_t x1 asm("x1") = a;
    register uint64_t x2 asm("x2") = b;
    register uint64_t x3 asm("x3") = c;

    asm volatile("smc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3) : "memory");
    return x0;
}

static void enable_spi(int id)
{
    R(GICD + 0x80 + id / 32 * 4) |= 1u << (id % 32);        /* group 1 */
    ((volatile uint8_t *)(uintptr_t)(GICD + 0x400))[id] = 0x80;
    *(volatile uint64_t *)(uintptr_t)(GICD + 0x6000 + 8 * id) = 0;
    R(GICD + 0x100 + id / 32 * 4) = 1u << (id % 32);
}

static void gic_init(void)
{
    msr(S3_4_C12_C9_5, 0xf);                /* ICC_SRE_EL2 */
    R(GICD) = 0x12;                         /* Group 1, affinity routing */
    R(GICR + 0x14) &= ~2u;                  /* Wake up */
    while (R(GICR + 0x14) & 4) { }
    R(GICR + 0x10080) = ~0u;
    R(GICR + 0x10100) = 1 << TIMER_IRQ;
    ((volatile uint8_t *)(uintptr_t)(GICR + 0x10400))[TIMER_IRQ] = 0x80;
    msr(S3_0_C4_C6_0, 0xff);                /* ICC_PMR_EL1 */
    msr(S3_0_C12_C12_7, 1);                 /* ICC_IGRPEN1_EL1 */
    enable_spi(UART_IRQ);
    enable_spi(UFS_IRQ);
    enable_spi(QTIMER_IRQ);
    asm volatile("msr daifclr, #3");
}

/* UFS host controller interface, as in the JEDEC standard */
static uint32_t utrd[32 * 8] __attribute__((aligned(1024)));
static uint8_t ucd[1024] __attribute__((aligned(128)));
static uint8_t buf[BLOCK] __attribute__((aligned(BLOCK)));

static uint32_t be32(uint32_t v)
{
    return __builtin_bswap32(v);
}

/* dir: 0 none, 1 to the device, 2 from it. Returns the SCSI status or -1 */
static int ufs_send(uint8_t type, uint8_t lun, const uint8_t *cdb, int dir,
                    uint32_t len)
{
    uint32_t *prdt = (uint32_t *)(ucd + 512), before = irq_seen[UFS_IRQ];

    for (unsigned i = 0; i < sizeof(ucd); i++) {
        ucd[i] = 0;
    }
    ucd[0] = type;
    ucd[1] = dir == 1 ? 0x20 : dir == 2 ? 0x40 : 0;
    ucd[2] = lun;
    if (cdb) {
        *(uint32_t *)(ucd + 12) = be32(len);
        for (int i = 0; i < 16; i++) {
            ucd[16 + i] = cdb[i];
        }
    }
    prdt[0] = (uintptr_t)buf;
    prdt[1] = (uint64_t)(uintptr_t)buf >> 32;
    prdt[3] = len - 1;
    utrd[0] = 1u << 28 | (uint32_t)dir << 25 | 1 << 24;
    utrd[1] = utrd[3] = 0;
    utrd[2] = 0xf;
    utrd[4] = (uintptr_t)ucd;
    utrd[5] = (uint64_t)(uintptr_t)ucd >> 32;
    utrd[6] = (256 / 4) << 16 | 256 / 4;    /* Response: offset, length */
    utrd[7] = len ? (512 / 4) << 16 | 1 : 0;
    asm volatile("dsb sy");
    R(UFS + 0x58) = 1;
    if (!wait_irq(UFS_IRQ, before) || R(UFS + 0x58) & 1 || utrd[2] & 0xff) {
        return -1;
    }
    return ucd[256 + 6] ? -1 : ucd[256 + 7];
}

static int ufs_rw(int lun, uint32_t block, int write)
{
    uint8_t cdb[16] = { write ? 0x2a : 0x28, 0, block >> 24, block >> 16,
                        block >> 8, block, 0, 0, 1 };

    return ufs_send(1, lun, cdb, write ? 1 : 2, BLOCK);
}

static void test_ufs(void)
{
    uint8_t ready[16] = { 0 }, inquiry[16] = { 0x12, 0, 0, 0, 36 };
    uint32_t bad = 0;

    R(UFS + 0x34) = 1;
    while (!(R(UFS + 0x34) & 1)) { }
    R(UFS + 0x90) = 0x16;                   /* DME_LINK_STARTUP */
    while (!(R(UFS + 0x20) & (1 << 10))) { }
    R(UFS + 0x20) = 1 << 10;
    check("ufs: link starts and finds the device",
          (R(UFS + 0x30) & 0xf) == 0xf);
    R(UFS + 0x50) = (uintptr_t)utrd;
    R(UFS + 0x54) = (uint64_t)(uintptr_t)utrd >> 32;
    R(UFS + 0x60) = 1;
    R(UFS + 0x24) = 1;

    check("ufs: device answers NOP", ufs_send(0, 0, 0, 0, 0) == 0 &&
          ucd[256] == 0x20);
    /* The first command after a reset gets "unit attention" */
    ufs_send(1, 0, ready, 0, 0);
    ufs_send(1, 1, ready, 0, 0);
    check("ufs: unit 0 has the image's data", ufs_rw(0, 3, 0) == 0 &&
          *(uint32_t *)buf == 3 && *(uint32_t *)(buf + BLOCK - 4) == 3);
    check("ufs: unit 1 has other data", ufs_rw(1, 5, 0) == 0 &&
          *(uint32_t *)buf == 0x10005);
    for (int i = 0; i < BLOCK; i++) {
        buf[i] = i * 7;
    }
    check("ufs: write", ufs_rw(1, 6, 1) == 0);
    for (int i = 0; i < BLOCK; i++) {
        buf[i] = 0;
    }
    ufs_rw(1, 6, 0);
    for (int i = 0; i < BLOCK; i++) {
        bad += buf[i] != (uint8_t)(i * 7);
    }
    check("ufs: read back", !bad);
    check("ufs: replay-protected unit exists",
          ufs_send(1, 0xc4, inquiry, 2, 36) == 0);
}

void main(void)
{
    uint64_t start, end;
    uint32_t before;
    int ok = 1;

    check("uart: UART program loaded", R(UART + 0x68) >> 8 == 2);
    puts_("Fairphone 4 test, EL");
    puts_((char[]){ '0' + (mrs(CurrentEL) >> 2), '\r', '\n', 0 });
    check("counter: 19.2 MHz", mrs(cntfrq_el0) == 19200000);
    gic_init();

    before = irq_seen[TIMER_IRQ];
    msr(cntp_tval_el0, 19200);
    msr(cntp_ctl_el0, 1);
    check("timer: PPI 2", wait_irq(TIMER_IRQ, before));

    before = irq_seen[QTIMER_IRQ];
    R(0x17c20000 + 0x44) = 0x3f;            /* Access to frame 1 */
    R(0x17c20000 + 4) = 0;
    R(QTIMER + 0x28) = 19200;
    R(QTIMER + 0x2c) = 1;
    check("qtimer: frame 1 on SPI 9", wait_irq(QTIMER_IRQ, before));

    for (uint64_t i = 1; i < NUM_CPUS; i++) {
        ok &= smc(0xc4000003, i << 8, (uintptr_t)_start, 0) == 0;
    }
    start = now();
    while (cores_up != NUM_CPUS - 1 && now() < start + 19200000 * 2) { }
    check("smp: PSCI starts 7 more cores", ok && cores_up == NUM_CPUS - 1);
    core_midr[0] = mrs(midr_el1);
    core_mpidr[0] = mrs(mpidr_el1);
    ok = 1;
    for (int i = 0; i < NUM_CPUS; i++) {
        ok &= (core_mpidr[i] & 0xffffff) == (uint64_t)i << 8;
        ok &= core_midr[i] == core_midr[i < 6 ? 0 : 7];
    }
    check("smp: 6 small and 2 big cores", ok && core_midr[0] != core_midr[7]);

    R(0x14680000) = 0x12345678;
    check("imem: is memory", R(0x14680000) == 0x12345678);
    test_ufs();

    R(UART + 0x644) = 1 << 27;
    R(UART + 0x630) = 1 << 27;
    puts_("READY\r\n");
    end = now() + 19200000 * 5;
    while (rx_len < 7 && now() < end) { }
    ok = rx_len == 7;
    for (int i = 0; i < 7; i++) {
        ok &= rx[i] == "abcdefg"[i];
    }
    check("uart: receives with SPI 356", ok);
    puts_(failures ? "RESULT: FAIL\r\n" : "RESULT: PASS\r\n");
}

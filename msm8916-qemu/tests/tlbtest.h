/*
 * Shared by the tests of both phones, which define TP_READERS: how many cores
 * there are besides core 0. They have mrs(), puts_(), hex() and check().
 */

/*
 * TLB invalidation across cores. Core 0 moves pages from one physical page to
 * another while the others read and execute them. Once it has invalidated a
 * page and executed DSB, no core may still reach the old physical page.
 */
#define TP_NUM  8
#define TP_VA   0xc0000000ull
#define TP_SIZE 4096
#define TP_WORD(p) (*(volatile uint32_t *)(uintptr_t)(p))
static uint64_t tp_l1[512] __attribute__((aligned(4096)));
static uint64_t tp_l2[512] __attribute__((aligned(4096)));
static volatile uint64_t tp_l3[512] __attribute__((aligned(4096)));
static uint8_t tp_ram[2 * TP_NUM][TP_SIZE] __attribute__((aligned(4096)));
static uint32_t tp_done[TP_NUM], tp_go, tp_stop, tp_left, tp_stale, tp_moved;
static uint32_t tp_reads[TP_READERS + 1];

static void tp_mmu(int on)
{
    if (on) {
        asm volatile("msr mair_el2, %0; msr tcr_el2, %1; msr ttbr0_el2, %2;"
                     "dsb sy; isb; tlbi alle2; dsb sy; isb" ::
                     "r"(0xff00ull), "r"(0x80803520ull),
                     "r"((uint64_t)(uintptr_t)tp_l1));
    }
    asm volatile("msr sctlr_el2, %0; isb" :: "r"(0x30c50830ull | !!on));
}

static uint64_t tp_va(uint32_t i)
{
    return TP_VA + i * TP_SIZE;
}

/* The page holds a number and a function which returns it */
static void tp_fill(uint8_t *page, uint32_t n)
{
    TP_WORD(page) = n;
    TP_WORD(page + 8) = 0x52800000 | n << 5;    /* mov w0, #n */
    TP_WORD(page + 12) = 0xd65f03c0;            /* ret */
    asm volatile("dsb ish; ic ialluis; dsb ish; isb");
}

static void tp_reader(int core)
{
    uint32_t rnd = core * 7919 + 1;

    while (!__atomic_load_n(&tp_go, __ATOMIC_ACQUIRE)) { }
    tp_mmu(1);
    while (!__atomic_load_n(&tp_stop, __ATOMIC_ACQUIRE)) {
        uint32_t i, least, got;

        rnd = rnd * 1664525 + 1013904223;
        i = (rnd >> 16) % TP_NUM;
        if ((rnd >> 24) % 4 == 0) {
            asm volatile("tlbi vae2, %0; dsb nsh; isb" :: "r"(tp_va(i) >> 12));
        } else if ((rnd >> 24) % 4 == 1) {
            /*
             * QEMU then forgets everything, also where the tables are, so that
             * it looks that up while it looks up the page
             */
            asm volatile("msr tcr_el1, %0; isb" :: "r"((uint64_t)rnd % 2 << 22));
        }
        least = __atomic_load_n(&tp_done[i], __ATOMIC_ACQUIRE);
        asm volatile("isb");
        got = (rnd >> 28) % 2 ? TP_WORD(tp_va(i)) :
              ((uint32_t (*)(void))(uintptr_t)(tp_va(i) + 8))();
        if (got < least) {
            __atomic_add_fetch(&tp_stale, 1, __ATOMIC_SEQ_CST);
        }
        tp_reads[core]++;
    }
    tp_mmu(0);
    __atomic_add_fetch(&tp_left, 1, __ATOMIC_SEQ_CST);
}

static void tlb_test(void)
{
    const uint64_t normal = 3 << 8 | 1 << 10 | 1 << 6 | 1 << 2;
    uint32_t reads = 0;
    uint64_t end;
    int all = 1;

    tp_l1[0] = 1ull << 54 | 1 << 10 | 1 << 6 | 1;       /* devices */
    tp_l1[1] = 0x40000000 | tp_l1[0];
    tp_l1[2] = 0x80000000 | normal | 1;
    tp_l1[3] = (uintptr_t)tp_l2 | 3;
    tp_l2[0] = (uintptr_t)tp_l3 | 3;
    for (int i = 0; i < TP_NUM; i++) {
        tp_fill(tp_ram[2 * i], 1);
        tp_done[i] = 1;
        tp_l3[i] = (uintptr_t)tp_ram[2 * i] | normal | 3;
    }
    tp_mmu(1);
    __atomic_store_n(&tp_go, 1, __ATOMIC_RELEASE);

    end = mrs(cntpct_el0) + 1000 * 19200;
    for (uint32_t n = 2; n < 0x10000 && mrs(cntpct_el0) < end; n++) {
        for (int i = 0; i < TP_NUM; i++) {
            tp_fill(tp_ram[2 * i + !(n & 1)], n);
            tp_l3[i] = (uintptr_t)tp_ram[2 * i + !(n & 1)] | normal | 3;
            asm volatile("dsb ish; tlbi vae2is, %0; dsb ish; isb" ::
                         "r"(tp_va(i) >> 12));
            __atomic_store_n(&tp_done[i], n, __ATOMIC_RELEASE);
            tp_fill(tp_ram[2 * i + (n & 1)], 0);
            tp_moved++;
        }
    }
    __atomic_store_n(&tp_stop, 1, __ATOMIC_RELEASE);
    while (__atomic_load_n(&tp_left, __ATOMIC_ACQUIRE) !=
           TP_READERS) { }
    tp_mmu(0);
    for (int i = 1; i <= TP_READERS; i++) {
        reads += tp_reads[i];
        all &= tp_reads[i] > 1000;
    }
    puts_("tlb: moved, stale, reads ");
    hex(tp_moved);
    puts_(" ");
    hex(tp_stale);
    puts_(" ");
    hex(reads);
    puts_("\r\n");
    check("smp: no core uses a page after its invalidation",
          !tp_stale && tp_moved > 100 && all);
}

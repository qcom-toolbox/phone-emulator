/* Bare-metal checks for the MSM8916 machine. Prints PASS/FAIL per block. */
#include <stdint.h>

#define R(a) (*(volatile uint32_t *)(uintptr_t)(a))
#define UART2 0x078b0000
#define UART1 0x078af000
#define GICD  0x0b000000
#define GICC  0x0b002000
#define QT_AC 0x0b020000
#define mrs(r) ({ uint64_t v; asm volatile("mrs %0, " #r : "=r"(v)); v; })

extern char secondary_entry[];
static volatile uint32_t irq_seen[1020], cores_up, uart_rx, uart_rx_len;
static volatile uint32_t sec_mpidr[4];
static int failures;

static void uart_init(uintptr_t b)
{
    R(b + 0x04) = 0x34;                 /* 8n1 */
    R(b + 0x3c) = 0;                    /* packed mode, as LK uses */
    R(b + 0xa8) = 1 << 4;
    R(b + 0xa8) = 2 << 4;
    R(b + 0xa8) = 1;
    R(b + 0xa8) = 4;
}

/* Same sequence as LK: character count first, then packed words */
static void puts_(const char *s)
{
    uint32_t n = 0;

    while (s[n]) {
        n++;
    }
    while (!(R(UART2 + 0xa4) & 8)) { }
    R(UART2 + 0x40) = n;
    R(UART2 + 0xa8) = 3 << 8;
    for (uint32_t i = 0; i < n; i += 4) {
        uint32_t w = 0;

        for (uint32_t j = 0; j < 4 && i + j < n; j++) {
            w |= (uint32_t)(uint8_t)s[i + j] << (8 * j);
        }
        while (!(R(UART2 + 0xa4) & 4)) { }
        R(UART2 + 0x100) = w;
    }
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

void irq_handler(void)
{
    uint32_t iar = R(GICC + 0xc), id = iar & 0x3ff;

    if (id >= 1020) {
        return;
    }
    irq_seen[id]++;
    if (id >= 40 && id <= 46) {         /* QTimer frames, SPI 8-14 */
        uint32_t f = id - 40;

        R((f ? 0x0b022000 + f * 0x1000 : 0x0b021000) + 0x2c) = 0;
    } else if (id == 32 + 107) {        /* UART1 RX stale */
        uart_rx_len = R(UART1 + 0xbc);
        while (R(UART1 + 0xa4) & 1) {
            uart_rx = R(UART1 + 0x140);
        }
        R(UART1 + 0xa8) = 8 << 4;
    } else if (id == 32 + 208) {        /* GPIO 20 */
        R(0x01014008) = 0;
        R(0x0101400c) = 0;
    } else if (id == 32 + 138) {        /* SDC1 power request */
        R(0x078240e4) = R(0x078240dc);
        R(0x078240e8) = 1;
    } else if (id == 19) {
        asm volatile("msr cntp_ctl_el0, %0" :: "r"(0UL));
    } else if (id == 20) {
        asm volatile("msr cntv_ctl_el0, %0" :: "r"(0UL));
    }
    R(GICC + 0x10) = iar;
}

void sync_handler(void)
{
    puts_("FAIL unexpected exception, ESR=");
    hex(((mrs(CurrentEL) >> 2) == 3) ? mrs(esr_el3) : mrs(esr_el2));
    puts_("\r\n");
    for (;;) { }
}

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
static uint32_t tp_reads[4];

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

void secondary_main(int core)
{
    sec_mpidr[core & 3] = 0x80000000u | (uint32_t)mrs(mpidr_el1);
    __atomic_add_fetch(&cores_up, 1, __ATOMIC_SEQ_CST);
    tp_reader(core & 3);
}

static long smc(long fn, long a, long b, long c)
{
    register long x0 asm("x0") = fn, x1 asm("x1") = a;
    register long x2 asm("x2") = b, x3 asm("x3") = c;

    asm volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) ::
                 "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12",
                 "x13", "x14", "x15", "x16", "x17", "memory");
    return x0;
}

/* PMIC access through the arbiter, as LK does it */
static uint32_t spmi_channel(uint32_t ppid)
{
    for (uint32_t i = 0; i < 128; i++) {
        if (((R(0x0200f800 + 4 * i) >> 8) & 0xfff) == ppid) {
            return i * 0x8000;
        }
    }
    return 127 * 0x8000;
}

static uint8_t pmic_read(uint32_t addr)
{
    uint32_t ch = 0x02c00000 + spmi_channel(addr >> 8);

    R(ch) = 1u << 27 | (addr & 0xff) << 4;
    while (!R(ch + 8)) { }
    return R(ch + 8) == 1 ? R(ch + 0x18) : 0xee;
}

static int pmic_write(uint32_t addr, uint8_t val, uint32_t view)
{
    uint32_t ch = view + spmi_channel(addr >> 8);

    R(ch + 0x10) = val;
    R(ch) = (addr & 0xff) << 4;
    while (!R(ch + 8)) { }
    return R(ch + 8) == 1;
}

static void delay_ms(uint64_t ms)
{
    uint64_t end = mrs(cntpct_el0) + ms * 19200;

    while (mrs(cntpct_el0) < end) { }
}

static void tlb_test(void)
{
    const uint64_t normal = 3 << 8 | 1 << 10 | 1 << 6 | 1 << 2;
    uint64_t end;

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
    while (__atomic_load_n(&tp_left, __ATOMIC_ACQUIRE) != 3) { }
    tp_mmu(0);
    puts_("tlb: moved, stale, reads ");
    hex(tp_moved);
    puts_(" ");
    hex(tp_stale);
    puts_(" ");
    hex(tp_reads[1] + tp_reads[2] + tp_reads[3]);
    puts_("\r\n");
    check("smp: no core uses a page after its invalidation",
          !tp_stale && tp_moved > 100 && tp_reads[1] > 1000 &&
          tp_reads[2] > 1000 && tp_reads[3] > 1000);
}

static void enable_irq(uint32_t id)
{
    ((volatile uint8_t *)(uintptr_t)(GICD + 0x400))[id] = 0x80;
    if (id >= 32) {
        ((volatile uint8_t *)(uintptr_t)(GICD + 0x800))[id] = 1;
    }
    R(GICD + 0x100 + id / 32 * 4) = 1u << (id % 32);
}

/*
 * Graphics: clear a tile, draw a textured triangle with two real shaders and
 * copy the tile to memory. Shader instructions are from Mesa's test cases
 * (freedreno/ir3/tests/disasm.c), register fields from its a3xx.xml.
 */
#define GPU(reg) R(0x01c00000 + (reg) * 4)
#define GPU_MEM  0x90000000u
#define GPU_VERT (GPU_MEM + 0x10000)
#define GPU_VS   (GPU_MEM + 0x11000)
#define GPU_FS   (GPU_MEM + 0x12000)
#define GPU_TEX  (GPU_MEM + 0x13000)
#define GPU_OUT  (GPU_MEM + 0x14000)
#define GPU_DONE (GPU_MEM + 0x15000)

static uint32_t ring_pos;

static void emit(uint32_t v)
{
    R(GPU_MEM + 4 * ring_pos++) = v;
}

static void emit_reg(uint32_t reg, uint32_t v)
{
    emit(reg);
    emit(v);
}

#define PKT3(op, ...) do { \
        uint32_t w_[] = { __VA_ARGS__ }; \
        emit(3u << 30 | (sizeof(w_) / 4 - 1) << 16 | (op) << 8); \
        for (uint32_t i_ = 0; i_ < sizeof(w_) / 4; i_++) { \
            emit(w_[i_]); \
        } \
    } while (0)

static void put(uint32_t addr, const uint32_t *v, uint32_t n)
{
    while (n--) {
        R(addr) = *v++;
        addr += 4;
    }
}

static uint32_t gpu_pixel(uint32_t x, uint32_t y)
{
    return R(GPU_OUT + (y * 32 + x) * 4);
}

static void gpu_test(void)
{
    /* x, y, then three texture coordinates */
    static const uint32_t vert[] = {
        0xbf800000, 0xbf800000, 0, 0, 0,
        0x3f800000, 0xbf800000, 0x3f800000, 0, 0,
        0xbf800000, 0x3f800000, 0, 0x3f800000, 0,
        /* Corners of a rectangle inside the fourth texel */
        0x3e800000, 0x3e800000, 0x3f400000, 0x3f400000, 0,
        0x3f400000, 0x3f400000, 0x3f400000, 0x3f400000, 0,
        /* And near the corner, inside the first texel */
        0x3f500000, 0x3f500000, 0x3e800000, 0x3e800000, 0,
        0x3f700000, 0x3f700000, 0x3e800000, 0x3e800000, 0,
        /* And above that one */
        0x3f500000, 0xbe800000, 0x3e800000, 0x3e800000, 0,
        0x3f700000, 0xbd800000, 0x3e800000, 0x3e800000, 0,
    };
    static const uint32_t vs[] = { 0, 0x03000000 };             /* end */
    static const uint32_t fs[] = {
        0x00002000, 0x47308a02,     /* (rpt2)bary.f (ei)r0.z, (r)0, r0.x */
        0x0cc00005, 0xa0c01f04,     /* sam (f32)(xyzw)r1.x, r0.z, s#6, t#6 */
        0, 0x03000000,              /* end */
    };
    static const uint32_t tex[] = { 0xff0000ff, 0xff00ff00 };
    static const uint32_t tex2[] = { 0xffff0000, 0xff80ff40 };
    /* The pitch in 0x20c5 is wrong on purpose: tiles do not depend on it */
    static const uint32_t state[][2] = {
        { 0x2040, 1 << 12 },                /* Perspective coordinates */
        { 0x2048, 0x41780000 }, { 0x2049, 0x41800000 },     /* 15.5, 16 */
        { 0x204a, 0x41780000 }, { 0x204b, 0x41800000 },
        { 0x204c, 0x3f000000 }, { 0x204d, 0 },
        { 0x2070, 0 },
        { 0x2074, 0 }, { 0x2075, 31 << 16 | 31 },
        { 0x2079, 0 }, { 0x207a, 31 << 16 | 31 },
        { 0x20c1, 1 << 4 | 1 << 13 }, { 0x20c2, 1 << 10 },
        { 0x20c4, 0xc << 8 | 0xf << 24 }, { 0x20c5, 8 | 1 << 17 },
        { 0x20c6, 0 }, { 0x20c7, 0 },
        { 0x2100, 0 }, { 0x2104, 0 }, { 0x210e, 0 },
        { 0x2203, 0 },
        { 0x2240, 2 << 22 | 1 << 27 }, { 0x2241, 0xfcfc0000 },
        { 0x2242, 0 }, { 0x2243, 0xffff }, { 0x2244, 0 }, { 0x2245, 0 },
        { 0x2246, 20 << 7 | 19 }, { 0x2247, GPU_VERT },
        { 0x2266, 0x1f | 1 << 6 | 8 << 24 | 1 << 29 },
        { 0x2267, 7 | 2 << 6 | 4 << 12 | 12 << 24 | 3 << 29 },
        { 0x2280, 3 }, { 0x2282, 0 },
        { 0x2286, 1 | 2 << 2 },             /* For points only */
        { 0x22c6, 0xfc << 8 | 1 << 20 }, { 0x22c7, 4 | 7 << 9 },
        { 0x22d0, 8 },
        { 0x22d5, GPU_VS }, { 0x22df, 1 },
        { 0x22e3, GPU_FS }, { 0x22ec, 0 }, { 0x22f0, 4 }, { 0x22ff, 1 },
        /* Copies: to GPU_OUT, 128 bytes for each row, RGBA */
        { 0x20e8, 0xff112233 },
        { 0x20ed, GPU_OUT >> 5 << 4 }, { 0x20ee, 4 }, { 0x20ef, 8 << 2 },
    };

    put(GPU_VERT, vert, sizeof(vert) / 4);
    put(GPU_VS, vs, 2);
    put(GPU_FS, fs, 6);
    put(GPU_TEX, tex, 2);
    put(GPU_TEX + 64, tex2, 2);
    R(GPU_DONE) = 0;
    for (uint32_t i = 0; i < 32 * 32; i++) {
        R(GPU_OUT + i * 4) = 0;
    }

    for (uint32_t i = 0; i < sizeof(state) / 8; i++) {
        emit_reg(state[i][0], state[i][1]);
    }
    /* Sampler 6: nearest; texture 6: 2x2 RGBA, 64 bytes for each row */
    PKT3(0x30, 6 | 2 << 19 | 1 << 22, 0, 0x9 << 6, 0);
    PKT3(0x30, 6 | 2 << 19 | 1 << 22, 1,
         1 << 7 | 2 << 10 | 3 << 13 | 0x33 << 22 | 1 << 30,
         2 << 14 | 2, 64 << 12, 0);
    PKT3(0x30, 3 << 19 | 1 << 22, 1, GPU_TEX);

    emit_reg(0x20c0, 0x8200);
    emit_reg(0x20ec, 2 << 4);               /* Clear */
    PKT3(0x22, 0, 8 | 2 << 6, 2);
    emit_reg(0x20c0, 0x8000);
    PKT3(0x22, 0, 4 | 2 << 6, 3);           /* One triangle */
    emit_reg(0x2245, 3);
    PKT3(0x22, 0, 8 | 2 << 6, 2);           /* One rectangle */
    /* The same bytes as a texture of only alpha */
    PKT3(0x30, 6 | 2 << 19 | 1 << 22, 1,
         1 << 7 | 2 << 10 | 3 << 13 | 0x2c << 22 | 1 << 30,
         2 << 14 | 2, 64 << 12, 0);
    PKT3(0x30, 3 << 19 | 1 << 22, 1, GPU_TEX);
    emit_reg(0x2245, 5);
    PKT3(0x22, 0, 8 | 2 << 6, 2);
    /* Qualcomm's driver clears a tile at 0, 0 before it moves the window */
    emit_reg(0x20c1, 1 << 4);
    emit_reg(0x210e, 16 << 16);
    emit_reg(0x2245, 7);
    PKT3(0x22, 0, 8 | 2 << 6, 2);
    emit_reg(0x20c1, 1 << 4 | 1 << 13);
    emit_reg(0x210e, 0);
    emit_reg(0x20c0, 0x8200);
    emit_reg(0x20ec, 1 << 4);               /* Copy */
    PKT3(0x22, 0, 8 | 2 << 6, 2);
    /* What the Linux driver waits for before it changes page tables */
    PKT3(0x52, 0x1f5, 1, 0xffffffff, 15);
    PKT3(0x78, 0x2808, 0xabfd8000);
    PKT3(0x46, 4, GPU_DONE, 0x600dc0de);

    GPU(0x1c0) = GPU_MEM;
    GPU(0x1c1) = 1 << 27 | 11;
    GPU(0x1c4) = 0;
    GPU(0x1c5) = 0;
    GPU(0x1f6) = 0;
    GPU(0x1c5) = ring_pos;
    for (int i = 0; i < 1000 && R(GPU_DONE) != 0x600dc0de; i++) {
        delay_ms(1);
    }
    check("gpu: commands finish", R(GPU_DONE) == 0x600dc0de);
    check("gpu: changes the SMMU's page table", R(0x01f09020) == 0xabfd8000);
    check("gpu: tile clear", gpu_pixel(28, 28) == 0xff112233 &&
                             gpu_pixel(31, 1) == 0xff112233);
    check("gpu: textured triangle", gpu_pixel(0, 0) == tex[0] &&
          gpu_pixel(15, 15) == tex[0] && gpu_pixel(16, 0) == tex[1] &&
          gpu_pixel(29, 1) == tex[1] && gpu_pixel(0, 16) == tex2[0] &&
          gpu_pixel(1, 29) == tex2[0]);
    check("gpu: textured rectangle", gpu_pixel(20, 20) == tex2[1] &&
          gpu_pixel(27, 20) == tex2[1] && gpu_pixel(27, 27) == tex2[1] &&
          gpu_pixel(19, 20) == 0xff112233 && gpu_pixel(28, 27) == 0xff112233);
    check("gpu: alpha texture is black", gpu_pixel(29, 29) == 0xff000000 &&
          gpu_pixel(30, 30) == 0xff000000);
    check("gpu: tile drawn without the window offset",
          gpu_pixel(29, 12) == 0xff000000 && gpu_pixel(30, 14) == 0xff000000 &&
          gpu_pixel(29, 11) == 0xff112233 && gpu_pixel(29, 15) == 0xff112233);
}

void main(uint64_t el)
{
    uart_init(UART2);
    puts_("MSM8916 bare-metal test, EL");
    puts_(el == 3 ? "3" : "2");
    puts_("\r\nMIDR ");
    hex(mrs(midr_el1));
    puts_("\r\n");
    check("cpu: Cortex-A53", ((mrs(midr_el1) >> 4) & 0xfff) == 0xd03);
    check("cpu: CNTFRQ 19.2 MHz", mrs(cntfrq_el0) == 19200000);

    /* RAM: probe both ends of the first GiB and the internal memories */
    R(0xbffffffc) = 0xa5a55a5a;
    R(0x86300000) = 0x12345678;
    check("ram: 1 GiB at 0x80000000",
          R(0xbffffffc) == 0xa5a55a5a && R(0x86300000) == 0x12345678);
    R(0x0860065c) = 0x77665500;
    R(0x00067ffc) = 0xcafef00d;
    check("ram: IMEM and RPM message RAM",
          R(0x0860065c) == 0x77665500 && R(0x00067ffc) == 0xcafef00d);

    check("uart: TX_READY latches and clears", ({
        int a = !!(R(UART2 + 0xb4) & 0x80);
        R(UART2 + 0xa8) = 3 << 8;
        a && !(R(UART2 + 0xb4) & 0x80);
    }));

    /* GIC and timers */
    check("gic: 288 interrupts, 4 cores",
          (R(GICD + 4) & 0xff) == (3 << 5 | 8));
    R(GICD) = 3;
    R(GICC + 4) = 0xff;
    R(GICC) = 3;
    asm volatile("msr daifclr, #3");

    check("qtimer: AC frequency", R(QT_AC) == 19200000);
    {
        uint32_t a = R(0x0b021000);
        delay_ms(5);
        uint32_t d = R(0x0b021000) - a;
        check("qtimer: counts at the CPU timer rate",
              d >= 5 * 19200 && d < 500 * 19200);
    }
    {
        int ok = 1;
        for (uint32_t f = 0; f < 7; f++) {
            uintptr_t b = f ? 0x0b022000 + f * 0x1000 : 0x0b021000;
            enable_irq(40 + f);
            R(b + 0x28) = 19200;
            R(b + 0x2c) = 1;
            delay_ms(3);
            ok &= irq_seen[40 + f] == 1;
        }
        check("qtimer: one interrupt from each of 7 frames", ok);
    }
    enable_irq(19);
    asm volatile("msr cntp_tval_el0, %0" :: "r"(19200UL));
    asm volatile("msr cntp_ctl_el0, %0" :: "r"(1UL));
    delay_ms(3);
    /* CNTP is the non-secure physical timer whenever SCR_EL3.NS is set */
    check("arch timer: physical PPI 3", irq_seen[19] == 1);
    enable_irq(20);
    asm volatile("msr cntvoff_el2, xzr");
    asm volatile("msr cntv_tval_el0, %0" :: "r"(19200UL));
    asm volatile("msr cntv_ctl_el0, %0" :: "r"(1UL));
    delay_ms(3);
    check("arch timer: virtual PPI 4", irq_seen[20] == 1);

    /* Clock controller handshakes, as bootloaders poll them */
    check("gcc: PLL locks only after a vote", ({
        int off = !(R(0x0182101c) & (1 << 17));
        R(0x01845000) = 1;
        off && (R(0x0182101c) & (1 << 17));
    }));
    check("gcc: UART2 branch clock follows its enable bit", ({
        int off = R(0x0180302c) >> 31;
        R(0x0180302c) |= 1;
        off && !(R(0x0180302c) >> 31);
    }));
    check("gcc: BLSP1 AHB clock follows the shared vote", ({
        int off = R(0x01801008) >> 31;
        R(0x01845004) |= 1 << 10;
        off && !(R(0x01801008) >> 31);
    }));
    check("gcc: clock generator update completes", ({
        R(0x01803034) = 1;
        !(R(0x01803034) & 1);
    }));

    /* GPIO 20: drive the pad and read it back, with an interrupt */
    R(0x01014000) = 1 << 9;
    R(0x01014004) = 0;
    check("tlmm: output low reads back", !(R(0x01014004) & 1));
    enable_irq(32 + 208);
    R(0x01014008) = 1 | 1 << 1 | 1 << 2 | 1 << 4 | 4 << 5;
    check("tlmm: no interrupt before the edge", !irq_seen[32 + 208]);
    R(0x01014004) = 2;
    delay_ms(1);
    check("tlmm: output high reads back", R(0x01014004) & 1);
    check("tlmm: one rising-edge interrupt", irq_seen[32 + 208] == 1);
    R(0x01014000) = 3;
    check("tlmm: pull-up reads high", R(0x01014004) & 1);
    R(0x01014000) = 1;
    check("tlmm: pull-down reads low", !(R(0x01014004) & 1));

    check("pmic: PM8916 identifies itself",
          pmic_read(0x104) == 0x51 && pmic_read(0x105) == 0x0b);
    check("pmic: write and read back",
          pmic_write(0x14046, 0x80, 0x02400000) && pmic_read(0x14046) == 0x80);
    check("pmic: observer channel cannot write",
          !pmic_write(0x14046, 0, 0x02c00000) && pmic_read(0x14046) == 0x80);
    check("pmic: battery measures 3.8 V", ({
        uint32_t code;

        pmic_write(0x3148, 6, 0x02400000);
        pmic_write(0x3152, 0x80, 0x02400000);
        code = pmic_read(0x3161) << 8 | pmic_read(0x3160);
        code = (code - 0x6000) * 1800 / (0xa800 - 0x6000) * 3;
        pmic_read(0x3108) == 1 && code > 3780 && code <= 3800;
    }));
    check("mpm: sleep clock runs at 32768 Hz", ({
        uint32_t t = R(0x004a3000);

        delay_ms(20);
        t = R(0x004a3000) - t;
        t >= 655 && t < 1500;
    }));

    gpu_test();

    enable_irq(32 + 138);
    R(0x078240e0) = 0xf;
    *(volatile uint8_t *)0x07824929 = 0xc;
    *(volatile uint8_t *)0x07824929 = 0xd;
    delay_ms(1);
    check("sdhc: switching bus power raises one request",
          irq_seen[32 + 138] == 1 && !R(0x078240dc));
    R(0x07824a00) = 1 << 16;
    check("sdhc: delay line locks", R(0x07824a08) & 0x80);

    /*
     * First boot: leave a reboot reason in the PMIC and drop PS_HOLD.
     * Second boot: the reason must have survived, with the right causes.
     */
    if (pmic_read(0x88f) != 0xa8) {
        puts_("REBOOTING through PS_HOLD\r\n");
        pmic_write(0x88f, 0xa8, 0x02400000);
        pmic_write(0x85a, 7, 0x02400000);
        pmic_write(0x85b, 0x80, 0x02400000);
        while (!(R(UART2 + 0xa4) & 8)) { }
        R(0x004ab000) = 0;
        for (;;) { }
    }
    check("reset: PS_HOLD hard reset keeps the reboot reason",
          pmic_read(0x808) == 1 && pmic_read(0x80c) == 2);

    /* An address without a model must not fault */
    (void)R(0x07824900);
    R(0x01000000) = 1;
    check("bus: unmodelled blocks do not fault", 1);

    if (el == 2) {
        for (int i = 1; i < 4; i++) {
            long r = smc(0xc4000003, i, (long)secondary_entry, 0);
            if (r) {
                puts_("PSCI CPU_ON error ");
                hex(r);
                puts_("\r\n");
            }
        }
        delay_ms(50);
        check("smp: 3 secondary cores started", cores_up == 3 &&
              (sec_mpidr[1] & 0xff) == 1 && (sec_mpidr[2] & 0xff) == 2 &&
              (sec_mpidr[3] & 0xff) == 3);
        if (cores_up == 3) {
            tlb_test();
        }
    }

    /* Receive path: the harness sends "abcde" to UART1 when it sees READY */
    uart_init(UART1);
    R(UART1 + 0x18) = 0xf;
    R(UART1 + 0x34) = 0x220;
    R(UART1 + 0xb0) = 8;
    R(UART1 + 0xa8) = 5 << 8;
    enable_irq(32 + 107);
    puts_("READY\r\n");
    for (int i = 0; i < 3000 && !uart_rx_len; i++) {
        delay_ms(1);
    }
    check("uart: 5 characters received by stale interrupt",
          uart_rx_len == 5 && uart_rx == 'e');

    puts_(failures ? "RESULT: FAIL\r\n" : "RESULT: PASS\r\n");
    if (el == 2) {
        smc(0x84000008, 0, 0, 0);       /* PSCI SYSTEM_OFF */
    }
    for (;;) { }
}

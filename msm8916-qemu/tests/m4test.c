/*
 * 64-bit code at EL1 on 8 cores, with translation; for tests/m4test.py
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdint.h>
#define UART 0x0098c000
#define GICD 0x17a00000
#define GICR 0x17a60000
#define R(a) (*(volatile uint32_t *)(uintptr_t)(a))
#define str2(x) #x
#define mrs(r) ({ uint64_t v_; asm volatile("mrs %0, " str2(r) : "=r"(v_)); v_; })
#define msr(r, v) asm volatile("msr " str2(r) ", %0\nisb" : : "r"((uint64_t)(v)))
#define CORES 8
#define VTIMER 19
#define WINDOW 0x100000000ULL
extern char _start[];
static uint64_t l1[512] __attribute__((aligned(4096)));
static uint64_t l2[512] __attribute__((aligned(4096)));
static volatile uint64_t l3[512] __attribute__((aligned(4096)));
static volatile uint64_t pages[2][512] __attribute__((aligned(4096)));
static volatile uint32_t code[1024] __attribute__((aligned(4096)));
static volatile uint32_t up, stage, done, bad, failures, timer_seen[CORES], sgi_seen[CORES];
static volatile uint64_t llsc, lse, mapped, stale;

static void puts_(const char *s)
{
    uint32_t n = 0;
    while (s[n]) n++;
    R(UART + 0x270) = n;
    R(UART + 0x600) = 1 << 27;
    for (uint32_t i = 0; i < n; i += 4) {
        uint32_t w = 0;
        for (uint32_t j = 0; j < 4 && i + j < n; j++) w |= (uint32_t)(uint8_t)s[i + j] << (8 * j);
        R(UART + 0x700) = w;
    }
    while (!(R(UART + 0x610) & 1)) { }
    R(UART + 0x618) = 1;
}
static void num(uint64_t v, unsigned base)
{
    char b[24]; int i = 23; b[i] = 0;
    do { b[--i] = "0123456789abcdef"[v % base]; v /= base; } while (v);
    puts_(b + i);
}
static void check(const char *name, int ok)
{
    puts_(ok ? "PASS " : "FAIL "); puts_(name); puts_("\r\n");
    failures += !ok;
}
void bad_handler(uint64_t esr, uint64_t elr, uint64_t far)
{
    puts_("FAIL exception esr "); num(esr, 16); puts_(" elr "); num(elr, 16);
    puts_(" far "); num(far, 16); puts_("\r\nRESULT: FAIL\r\n");
}
static unsigned core(void) { return mrs(mpidr_el1) >> 8 & 0xff; }
void irq_handler(void)
{
    uint32_t id = mrs(S3_0_C12_C12_0);
    if (id == VTIMER) { timer_seen[core()]++; msr(cntv_cval_el0, mrs(cntvct_el0) + 24000); }
    else if (id == 3) { sgi_seen[core()]++; }
    else if (id != 1023) { bad++; }
    if (id != 1023) msr(S3_0_C12_C12_1, id);
}
static uint64_t smc(uint64_t f, uint64_t a, uint64_t b, uint64_t c)
{
    register uint64_t x0 asm("x0") = f, x1 asm("x1") = a, x2 asm("x2") = b, x3 asm("x3") = c;
    asm volatile("smc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3) : "memory");
    return x0;
}
static void meet(uint32_t n)
{
    uint32_t t = __atomic_add_fetch(&done, 1, __ATOMIC_ACQ_REL);
    if (t == n * CORES) __atomic_store_n(&stage, n, __ATOMIC_RELEASE);
    while (__atomic_load_n(&stage, __ATOMIC_ACQUIRE) < n) { }
}
static uint64_t spin(uint64_t n)
{
    uint64_t a = 1;
    for (uint64_t i = 0; i < n; i++) { a = a * 6364136223846793005ULL + i; asm volatile("" : "+r"(a)); }
    return a;
}
void main(void)
{
    unsigned me = core();
    uint64_t t, a, rd = GICR + me * 0x20000;

    if (!me) {
        l1[0] = 0x401 | 1 << 2;                         /* Devices */
        l1[2] = 0x80000000 | 0x701;                     /* RAM */
        l1[4] = (uintptr_t)l2 | 3;
        l2[0] = (uintptr_t)l3 | 3;
        l3[0] = (uintptr_t)pages[0] | 0x703;
        for (int i = 0; i < 512; i++) { pages[0][i] = 0; pages[1][i] = 1; }
    }
    msr(mair_el1, 0x00ff);
    msr(ttbr0_el1, (uintptr_t)l1);
    msr(tcr_el1, 1ull << 32 | 1 << 23 | 3 << 12 | 1 << 10 | 1 << 8 | 25);
    asm volatile("tlbi vmalle1\ndsb nsh\nisb");
    msr(sctlr_el1, 0x30d0181d & ~2);
    if (!me) {
        puts_("counter "); num(mrs(cntfrq_el0), 10); puts_(" Hz\r\n");
        check("smc: PSCI version", smc(0x84000000, 0, 0, 0) >= 0x10000);
        R(GICD) = 0x12;
    }
    R(rd + 0x14) &= ~2u;
    while (R(rd + 0x14) & 4) { }
    R(rd + 0x10080) = ~0u;
    R(rd + 0x10100) = 1u << VTIMER | 1 << 3;
    R(rd + 0x10400) = 0x80808080; R(rd + 0x10418) = 0x80808080;
    msr(S3_0_C4_C6_0, 0xff);
    msr(S3_0_C12_C12_7, 1);
    if (!me) {
        int ok = 1;
        for (uint64_t i = 1; i < CORES; i++) ok &= smc(0xc4000003, i << 8, (uintptr_t)_start, 0) == 0;
        check("smc: starts 7 more cores", ok);
    }
    meet(1);
    if (!me) check("smp: all meet", 1);
    for (int i = 0; i < 200000; i++) {
        asm volatile("1: ldxr %0, [%2]\nadd %0, %0, #1\nstxr %w1, %0, [%2]\ncbnz %w1, 1b" : "=&r"(a), "=&r"(t) : "r"(&llsc) : "memory");
        if (!(i % 5000)) (void)R(GICD + 4);             /* Goes to TCG and back */
    }
    for (int i = 0; i < 200000; i++) {
        asm volatile(".arch armv8.1-a\nldadd %0, xzr, [%1]" : : "r"(1ull), "r"(&lse) : "memory");
        if (!(i % 5000)) (void)R(GICD + 4);
    }
    meet(2);
    if (!me) { check("atomics: exclusive", llsc == 200000 * CORES); check("atomics: LSE", lse == 200000 * CORES); }
    meet(3);
    /* Core 0 changes a mapping; what others read may never go back */
    for (int i = 1; i <= 2000; i++) {
        volatile uint64_t *w = (void *)WINDOW;
        if (!me) {
            l3[0] = 0; asm volatile("dsb ishst\ntlbi vaae1is, %0\ndsb ish\nisb" : : "r"(WINDOW >> 12));
            l3[0] = (uintptr_t)pages[i & 1] | 0x703; asm volatile("dsb ishst\nisb");
            __atomic_store_n(&mapped, i, __ATOMIC_RELEASE);
        } else {
            while (__atomic_load_n(&mapped, __ATOMIC_ACQUIRE) != i) { }
            asm volatile("isb");
            if (me & 1) (void)R(GICD + 4);
            if (*w != (i & 1)) __atomic_add_fetch(&stale, 1, __ATOMIC_RELAXED);
        }
        meet(3 + i);
    }
    if (!me) check("tlb: no old mappings", stale == 0);
    /* Code that changes, also where TCG has to execute it */
    if (!me) {
        int ok = 1;
        for (int i = 0; i < 300; i++) {
            code[0] = 0xd2800000 | (i & 0xffff) << 5;            /* mov x0, #i */
            code[1] = i & 1 ? 0xb9400021 : 0xb9400422;           /* ldr w1/w2, [x1, #0/4] */
            code[2] = 0xd65f03c0;
            asm volatile("dc cvau, %0\ndsb ish\nic ivau, %0\ndsb ish\nisb" : : "r"(code));
            register uint64_t x0 asm("x0"), x1 asm("x1") = GICD, x2 asm("x2") = 0;
            asm volatile("blr %3" : "=r"(x0), "+r"(x1), "+r"(x2) : "r"(code) : "x30", "memory");
            ok &= x0 == i && (i & 1 ? x1 != GICD && !x2 : x1 == GICD && x2);
        }
        check("code: changes are seen", ok);
        uint64_t q;
        asm volatile("fmov d8, %1\ndup v9.16b, %w2\nldr w9, [%3]\nfadd d8, d8, d8\nfmov %0, d8" : "=r"(q) : "r"(0x3ff8000000000000ull), "r"(0x5a), "r"((uint64_t)GICD) : "x9", "v8", "v9");
        asm volatile("umov %0, v9.d[1]" : "=r"(a));
        check("fp: kept while TCG works", q == 0x4008000000000000 && a == 0x5a5a5a5a5a5a5a5a);
    }
    meet(2004);
    msr(cntv_cval_el0, mrs(cntvct_el0) + 24000);
    msr(cntv_ctl_el0, 1);
    asm volatile("msr daifclr, #3");
    t = mrs(cntvct_el0);
    (void)spin(200000000);
    a = mrs(cntvct_el0) - t;
    __atomic_store_n(&pages[0][8 + me], a, __ATOMIC_RELAXED);
    msr(S3_0_C12_C11_5, 1ull << 40 | 3 << 24 | 1);      /* ICC_SGI1R: to all others */
    while (sgi_seen[me] < 1) { asm volatile("wfi"); }
    t = timer_seen[me];
    while (timer_seen[me] < t + 20) { asm volatile("wfi"); }
    meet(2005);
    if (!me) {
        int ok = 1;
        for (int i = 0; i < CORES; i++) {
            puts_("  core "); num(i, 10); puts_(" loop ms "); num(pages[0][8 + i] / 24000, 10);
            puts_(" timer "); num(timer_seen[i], 10); puts_(" sgi "); num(sgi_seen[i], 10); puts_("\r\n");
            ok &= timer_seen[i] >= 20 && sgi_seen[i] >= 1;
        }
        check("irq: timers and signals", ok && !bad);
        puts_(failures ? "RESULT: FAIL\r\n" : "RESULT: PASS\r\n");
        R(0x0c264000) = 0;
    }
    for (;;) asm volatile("wfi");
}

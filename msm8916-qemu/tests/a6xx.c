/*
 * Tests of the Adreno 619 model without a phone. a6xx.py builds and runs it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Runs single instructions, whose encodings are from Mesa's own test
 * (ir3/tests/disasm.c), and draws, copies and samples small pictures through
 * the registers that a driver sets.
 */

#include "qemu/osdep.h"
#include <math.h>
#include "qemu/error-report.h"
#include "qemu/timer.h"
#include "msm_a6xx_internal.h"
#include "msm_a6xx_surface.c"
#undef PLAIN
#undef PACKED
#include "msm_a6xx_shader.c"
#include "msm_a6xx_texture.c"
#include "msm_a6xx_draw.c"

#define MEMORY_SIZE (16 * MiB)
#define SIZE 64
#define PITCH 256

unsigned qemu_loglevel = ~0u;
static uint8_t mem[MEMORY_SIZE];
static uint32_t regs[0x10000];
static MsmA6xxGfx *g;
static A6xxExec *x;
static int fails;

void qemu_log(const char *format, ...)
{
    va_list args;

    va_start(args, format);
    vprintf(format, args);
    va_end(args);
}

uint8_t *a6xx_map(MsmA6xxGfx *gfx, uint64_t addr, bool write)
{
    return mem + addr % MEMORY_SIZE;
}

#ifdef CONFIG_MSM_A6XX_GL
#define REPORT(name)                                                           \
    void name(const char *format, ...)                                         \
    {                                                                          \
        va_list args;                                                          \
                                                                               \
        va_start(args, format);                                                \
        vprintf(format, args);                                                 \
        va_end(args);                                                          \
        puts("");                                                              \
    }
REPORT(info_report)
REPORT(warn_report)
REPORT(error_report)

bool error_report_once_cond(bool *printed, const char *format, ...)
{
    puts(format);
    return true;
}

int64_t qemu_clock_get_ns(QEMUClockType type)
{
    return 0;
}
#endif

/* Brings to memory what a graphics card has drawn, if one is used */
static void settle(void)
{
    if (g->metal) {
        a6xx_metal_sync_all(g);
        a6xx_metal_invalidate_textures(g);
    }
}

static uint32_t F(float f)
{
    uint32_t u;

    memcpy(&u, &f, sizeof(u));
    return u;
}

static void fail(int line, const char *what, uint32_t is, uint32_t wanted)
{
    printf("line %d: %s is 0x%08x, not 0x%08x\n", line, what, is, wanted);
    fails++;
}

static void check(int line, const char *what, uint32_t is, uint32_t wanted)
{
    if (is != wanted) {
        fail(line, what, is, wanted);
    }
}

#define EQ(a, b) check(__LINE__, #a, a, b)
#define HF(v) a6xx_float_to_half(v)
#define R(n) x->reg[n]
#define H(n) (x->reg[(n) / 2].u[0] >> ((n) % 2 * 16) & 0xffff)
#define ALL(n, v) set_all(n, v)
#define END 0x0300000000000000ull
#define MOV(r, v) (0x2044400000000000ull | (uint64_t)(r) << 32 | (uint32_t)(v))
#define RUN(...)                                                               \
    do {                                                                       \
        const uint64_t code[] = { __VA_ARGS__, END };                          \
        run(ARRAY_SIZE(code), code);                                           \
    } while (0)

static void reset(void)
{
    memset(x->reg, 0, sizeof(x->reg));
    memset(x->low, 0, sizeof(x->low));
    memset(g->consts, 0, sizeof(g->consts));
    x->prepared = false;
    x->masked = false;
    x->consts = g->consts[A6XX_VS];
    x->stage = A6XX_VS;
    x->gfx = g;
    x->n = 8;
}

static void set_all(unsigned reg, uint32_t val)
{
    for (int i = 0; i < 8; i++) {
        x->reg[reg].u[i] = val;
    }
}

static void run(int n, const uint64_t *code)
{
    static uint64_t addr = 0x10000;

    addr += 0x2000;
    memcpy(mem + addr, code, n * 8);
    a6xx_shader_run(x, a6xx_shader_get(g, A6XX_VS, addr, n, true));
}

static void test_numbers(void)
{
    static const uint8_t formats[] = { 0x03, 0x0f, 0x30, 0x62, 0x82 };
    static uint8_t seen[PITCH * 40 * 128];

    for (uint32_t h = 0; h < 0x10000; h++) {
        float f = a6xx_half_to_float(h);

        if (!isnan(f) && a6xx_float_to_half(f) != h) {
            fail(__LINE__, "half", a6xx_float_to_half(f), h);
        }
    }
    /* Every pixel of a tiled picture has a place of its own */
    for (int i = 0; i < ARRAY_SIZE(formats); i++) {
        for (int kib = 1; kib <= 9; kib++) {
            A6xxSurface s = {
                .fmt = formats[i], .pitch = kib * KiB, .tiled = true,
            };

            a6xx_surface_init(&s);
            memset(seen, 0, sizeof(seen));
            for (uint32_t y = 0; y < 128; y++) {
                for (uint32_t px = 0; px < s.pitch / s.cpp; px++) {
                    uint64_t at = a6xx_offset(&s, px, y);

                    if (at + s.cpp > s.pitch * 128 || seen[at]++) {
                        fail(__LINE__, "place", at, px | y << 16);
                        return;
                    }
                }
            }
        }
    }
}

static void test_instructions(void)
{
    reset();
    x->consts[32] = F(2.5);
    RUN(0x2024400000000020);
    EQ(R(0).u[7], F(2.5));
    reset();
    x->consts[32] = F(2.5);
    RUN(0x2020000000000020);
    EQ(H(0), HF(2.5));
    reset();
    ALL(0, -5);
    RUN(0x2015000000000000);
    EQ(H(0), 0xfffb);
    reset();
    x->consts[17 + 3] = 77;
    ALL(244, 3);
    RUN(0x2015600400000c11);
    EQ(R(4).u[0], 77);
    reset();
    ALL(0, 9);
    RUN(0x201100f400000000);
    EQ(R(244).u[0], 9);
    reset();
    x->consts[1040] = 5;
    x->consts[1041] = 6;
    RUN(0x2024490500000410);
    EQ(R(5).u[0], 5);
    EQ(R(6).u[0], 6);
    reset();
    ALL(244, 2);
    ALL(8, 42);
    RUN(0x2017400400000008);
    EQ(R(6).u[1], 42);
    reset();
    ALL(1, 11);
    ALL(2, 12);
    RUN(0x240cc00400030201);
    EQ(R(4).u[0], 11);
    EQ(R(3).u[0], 12);
    reset();
    RUN(0x2040000500003900);
    EQ(H(5), 0x3900);
    EQ(H(4), 0);
    reset();
    RUN(0x20510005ffffffff);
    EQ(H(5), 0xffff);
    reset();
    ALL(1, F(1.5));
    ALL(244, 1);
    x->consts[34] = F(2);
    RUN(0x401040020c210001);
    EQ(H(2), HF(3.5));
    reset();
    ALL(4, F(-3));
    x->consts[64] = F(4);
    RUN(0x40b8080410408004);
    EQ(R(4).u[0], 1);
    reset();
    R(0).u[0] = 0xfff00000;
    RUN(0x4348080100008001);
    EQ(H(1), 16);
    reset();
    ALL(0, 7);
    RUN(0x4228080727ff0000);
    EQ(H(7), 6);
    reset();
    ALL(2, HF(1));
    RUN(0x40a500f82c000004);
    EQ(R(248).u[0] != 0, 1);
    reset();
    ALL(4, HF(3) << 16);
    RUN(0x438000f820010009);
    EQ(R(248).u[0], HF(3) & 1);
    reset();
    R(3).u[0] = HF(1) | HF(2) << 16;
    x->consts[32] = F(4);
    RUN(0x4008090250200006);
    EQ(H(2), HF(-3));
    EQ(H(3), HF(2));
    reset();
    ALL(1, 0x7fffffff);
    ALL(4, 1);
    RUN(0x42380c0100040001);
    EQ(R(1).u[0], 0x7fffffff);
    reset();
    x->consts[32] = 0x00010000;
    RUN(0x46b0000100001020);
    EQ(R(1).u[0], 15);
    reset();
    ALL(9, 1);
    RUN(0x4670000900000009);
    EQ(R(9).u[0], 0x80000000);
    reset();
    x->consts[48] = F(2);
    ALL(4, F(3));
    x->consts[49] = F(1);
    RUN(0x6382000510315030);
    EQ(R(5).u[0], F(-5));
    reset();
    ALL(10, 0x01000003);
    ALL(9, 4);
    x->consts[0] = 5;
    RUN(0x6205000900091000);
    EQ(R(9).u[0], 19);
    reset();
    x->consts[51] = 0x30002;
    ALL(5, 7);
    ALL(8, 1);
    RUN(0x6182800800081033);
    EQ(R(8).u[0], (3 * 7 << 16) + 1);
    reset();
    R(16).u[0] = 3;
    RUN(0x65900820100cb008);
    EQ(H(32), 3 << 8 | 12);
    reset();
    ALL(3, F(4));
    RUN(0x8010000a00000003);
    EQ(R(10).u[0], F(0.25));
    reset();
    /* Textures that nobody has set up are black */
    RUN(0xa0c01f04c4600005);
    EQ(R(4).u[0], 0);
    for (int k = 0; k < 12; k++) {
        static const float v[] = { 0,
                                   .5,
                                   1,
                                   2,
                                   M_E,
                                   M_PI,
                                   1 / M_PI,
                                   1 / 1.4426950408889634,
                                   1.4426950408889634,
                                   1 / 3.321928094887362,
                                   3.321928094887362,
                                   4 };
        reset();
        ALL(8, F(10));
        RUN(0x4010000768000008 | (uint64_t)k << 16);
        if (fabsf(R(7).f[0] - (10 - v[k])) > 1e-5) {
            fail(__LINE__, "constant", k, R(7).u[0]);
        }
        reset();
        ALL(2, HF(1));
        RUN(0x506000042c000004 | (uint64_t)k << 16);
        if (fabsf(a6xx_half_to_float(H(4)) - v[k]) > 2e-3) {
            fail(__LINE__, "half constant", k, H(4));
        }
    }
    /* Uniform buffers and memory */
    {
        uint64_t a = 0x500000;
        float d[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
        memcpy(mem + a, d, 32);
        uint32_t desc[2] = { a, (2u << 17) };
        memcpy(g->ubo[0][0], desc, 8);
        reset();
        ALL(0, 1);
        RUN(0xc026000000478000);
        EQ(R(0).u[0], F(5));
        reset();
        ALL(0, 1);
        RUN(0xc026000000478600);
        EQ(R(0).u[0], F(8));
        reset();
        ALL(0, 2);
        RUN(0xc026000000478000);
        EQ(R(0).u[0], 0);
        regs[0xab10] = 0x600000;
        memcpy(mem + 0x600000, desc, 8);
        reset();
        ALL(245, 8);
        RUN(0xc036000100c78100);
        EQ(x->consts[8], F(1));
        EQ(x->consts[15], F(8));
    }
    {
        uint64_t a = 0x700000;
        for (int i = 0; i < 200; i++) {
            stl_le_p(mem + a + i * 4, i);
        }
        reset();
        ALL(3, a);
        RUN(0xc00600030180c269);
        EQ(R(3).u[0], 77);
        reset();
        ALL(2, a);
        ALL(33, 1);
        ALL(34, 2);
        ALL(35, 3);
        RUN(0xc0ca050503800042);
        EQ(ldl_le_p(mem + a + 5), 1);
        EQ(ldl_le_p(mem + a + 13), 3);
    }
    {
        uint64_t a = 0x700000;
        for (int i = 0; i < 200; i++) {
            stl_le_p(mem + a + i * 4, i);
        }
        reset();
        ALL(192, a);
        RUN(0xc016001000b001a1);
        EQ(x->consts[16], 52);
        EQ(x->consts[19], 55);
        EQ(x->consts[20], 0);
        reset();
        ALL(5, a);
        ALL(7, 2);
        RUN(0xc002000703c1740f);
        EQ(R(7).u[0], 18);
        EQ(R(9).u[0], 20);
        reset();
        ALL(8, a);
        ALL(4, 3);
        ALL(20, 99);
        RUN(0xc0d6110401802628);
        EQ(ldl_le_p(mem + a + 15 * 4), 99);
    }
    reset();
    ALL(0, 1);
    ALL(1, 2);
    ALL(2, 3);
    RUN(0xc706002003800000);
    EQ(x->consts[34], 3);
    /* flow: lanes 0-3 p0 set */
    {
        const uint64_t setp = 0x42b400f820010004;
        reset();
        FOR_LANES(i) R(4).u[i] = i < 4;
        RUN(setp, 0x0682000000000000, MOV(8, 1), 0x0702000000000000, MOV(8, 2),
            0x0782000000000000, MOV(9, 3));
        EQ(R(8).u[0], 1);
        EQ(R(8).u[7], 2);
        EQ(R(9).u[0], 3);
        EQ(R(9).u[7], 3);
        reset();
        FOR_LANES(i) R(4).u[i] = i < 4;
        RUN(setp, 0x0090000000000003, MOV(8, 1), 0x0100000000000002, MOV(8, 2),
            MOV(9, 3));
        EQ(R(8).u[0], 1);
        EQ(R(8).u[7], 2);
        EQ(R(9).u[0], 3);
        EQ(R(9).u[7], 3);
        reset();
        uint64_t pre[] = { 0x0382000000000003, MOV(8, 1), 0x0402000000000000,
                           MOV(9, 3), 0x0300000000000000 };
        run(5, pre);
        EQ(R(8).u[0], 1);
        EQ(R(9).u[0], 3);
        ALL(8, 0);
        ALL(9, 0);
        run(5, pre);
        EQ(R(8).u[0], 0);
        EQ(R(9).u[0], 3);
        reset();
        RUN(0x0282000000000002, MOV(8, 1), MOV(9, 2));
        EQ(R(8).u[0], 1);
        EQ(R(8).u[1], 0);
        EQ(R(9).u[1], 2);
    }
    /* bary.f */
    reset();
    x->var[0][0] = 1;
    x->var[1][0] = 2;
    x->var[2][0] = 4;
    x->var[0][1] = 9;
    ALL(0, F(.5));
    ALL(1, F(.25));
    RUN(0x4730880200002000);
    EQ(R(2).u[0], F(3));
    reset();
    ALL(0, F(.5));
    ALL(1, F(.25));
    RUN(0x47308a0200002000);
    EQ(R(2).u[0], F(3));
    EQ(R(3).u[0], F(9));
}

static uint32_t at(uint32_t base, uint32_t px, uint32_t y, bool tiled)
{
    A6xxSurface s = {
        .base = base, .pitch = PITCH, .fmt = 0x30, .tiled = tiled,
    };

    a6xx_surface_init(&s);
    return ldl_le_p(mem + base + a6xx_offset(&s, px, y));
}

/* A graphics card may round a colour the other way */
static bool same(uint32_t a, uint32_t b)
{
    for (int i = 0; i < 32; i += 8) {
        if (abs((int)extract32(a, i, 8) - (int)extract32(b, i, 8)) >
            (g->metal ? 1 : 0)) {
            return false;
        }
    }
    return true;
}

static void compare_pictures(int line, uint32_t a, uint32_t b, bool tiled)
{
    settle();
    for (int y = 0; y < SIZE; y++) {
        for (int px = 0; px < SIZE; px++) {
            if (!same(at(a, px, y, false), at(b, px, y, tiled))) {
                fail(line, "pixel", at(b, px, y, tiled), at(a, px, y, false));
                return;
            }
        }
    }
}

static void test_internal_memory(void)
{
    regs[UCHE_GMEM_RANGE_MIN] = 0x100000;
    regs[UCHE_GMEM_RANGE_MAX] = 0x100000 + A6XX_GMEM_SIZE - 1;
    EQ(a6xx_gmem_page(g, 0x100000) == g->gmem, 1);
    EQ(a6xx_gmem_page(g, 0x101004) == g->gmem + 0x1000, 1);
    EQ(a6xx_gmem_page(g, 0x100000 + A6XX_GMEM_SIZE - 1) ==
       g->gmem + A6XX_GMEM_SIZE - A6XX_PAGE_SIZE, 1);
    EQ(a6xx_gmem_page(g, 0xfffff) == NULL, 1);
    EQ(a6xx_gmem_page(g, 0x100000 + A6XX_GMEM_SIZE) == NULL, 1);
    EQ(a6xx_gmem_page(g, 0x500100000) == NULL, 1);
    regs[UCHE_GMEM_RANGE_MIN] = 0;
    regs[UCHE_GMEM_RANGE_MAX] = 0;
}

/*
 * Shaders read what is drawn at the moment by its position on the screen, of
 * which the internal memory only has a section
 */
static void test_drawn_texture(void)
{
    A6xxTexture t = {
        .desc = {
            A6XX_FMT_RGBA8 << 22 | TILE_DRAWN, 1080 | 2340 << 15,
            TEX_2D << 29 | (256 * 4) << 7, 0, 0x100000 + 0x8000, 0,
        },
    };
    uint8_t buf[16];
    /* The test's a6xx_map() does not know the internal memory */
    const uint8_t *p = mem + (0x108000 + 5 * 1024 + 7 * 4) % MEMORY_SIZE;

    regs[UCHE_GMEM_RANGE_MIN] = 0x100000;
    regs[UCHE_GMEM_RANGE_MAX] = 0x100000 + A6XX_GMEM_SIZE - 1;
    regs[TPL1_WINDOW_OFFSET] = 256 | 1920 << 16;
    texture_decode(g, &t);
    EQ(t.drawn, 1);
    EQ(texel(g, &t, 0, 0, 256 + 7, 1920 + 5, buf) == p, 1);
    /* Not for other data in there */
    t.desc[0] &= ~3u;
    texture_decode(g, &t);
    EQ(t.drawn, 0);
    EQ(texel(g, &t, 0, 0, 7, 5, buf) == p, 1);
    regs[TPL1_WINDOW_OFFSET] = 0;
    regs[UCHE_GMEM_RANGE_MIN] = 0;
    regs[UCHE_GMEM_RANGE_MAX] = 0;
    memset(g->page, 0, sizeof(g->page));
}

static void test_video_texture(void)
{
    static const uint32_t formats[] = {
        A6XX_FMT_NV12, A6XX_FMT_NV12_4R, A6XX_FMT_YV12,
    };

    for (unsigned i = 0; i < ARRAY_SIZE(formats); i++) {
        bool yv12 = formats[i] == A6XX_FMT_YV12;
        A6xxTexture t = {
            .desc = {
                formats[i] << 22, 16 | 8 << 15, TEX_2D << 29 | 64 << 7, 0,
                0x1000, 0, 64 << 8, 0x2000, 0, 0x3000, 0,
            },
        };
        A6xxSampler s = { };
        float c[4];

        /* 3, 5 has its colours at 1, 2 of the smaller planes */
        mem[0x1000 + 5 * 64 + 3] = 51;
        if (!yv12) {
            mem[0x2000 + 2 * 64 + 2] = 102;
            mem[0x2000 + 2 * 64 + 3] = 204;
        } else {
            mem[0x2000 + 2 * 64 + 1] = 102;
            mem[0x3000 + 2 * 64 + 1] = 204;
        }
        texture_decode(g, &t);
        EQ(t.planes, yv12 ? 3 : 2);
        EQ(t.levels, 1);
        video_sample(g, &t, &s, 0, false, 3.7f, 5.2f, c);
        EQ(lrintf(c[0] * 255), 51);
        EQ(lrintf(c[1] * 255), 102);
        EQ(lrintf(c[2] * 255), 204);
        EQ(c[3] == 1, 1);
        /* In the middle of that pixel, between two colours each way */
        s.chroma_linear = true;
        t.chroma_mid[0] = t.chroma_mid[1] = true;
        video_sample(g, &t, &s, 0, true, 3.5f, 5.5f, c);
        EQ(lrintf(c[0] * 255), 51);
        EQ(lrintf(c[1] * 255 * 16), 102 * 9);
        memset(mem + 0x1000, 0, 0x3000);
    }
}

static void test_drawing(void)
{
    /* The vertex shader does nothing: vertices are fetched to the outputs */
    static const uint64_t vs[] = { END };
    /* (rpt2)bary.f r0.z, 0, r0.x and an alpha of one */
    static const uint64_t fs[] = { 0x47308a0200002000ull, MOV(5, 0x3f800000),
                                   END };
    /* sam (f32)(xyzw)r0.z, r0.z, s#0, t#0 */
    static const uint64_t fs_tex[] = { 0x47308a0200002000ull,
                                       0xa0c01f0200000005ull, END };
    static const float colors[] = {
        -1, -1, 1, 0, 0, 1, -1, 0, 1, 0, -1, 1, 0, 0, 1, 1, 1, 0, 1, 1,
    };
    static const float coords[] = {
        -1, -1, 0, 1, 0, 1, -1, 1, 1, 0, -1, 1, 0, 0, 0, 1, 1, 1, 0, 0,
    };
    static const uint16_t indices[] = { 0, 1, 2, 2, 1, 3 };
    static const uint32_t draw[] = { 4 | 1 << 10, 1, 6, 0, 0x3800, 0, 6 };
    uint32_t state[19] = { 4 << 18 | 1 << 22 | 1 << 14 };
    uint32_t v;

    memset(regs, 0, sizeof(regs));
    memcpy(mem + 0x1000, vs, sizeof(vs));
    memcpy(mem + 0x2000, fs, sizeof(fs));
    memcpy(mem + 0x4000, fs_tex, sizeof(fs_tex));
    memcpy(mem + 0x3000, colors, sizeof(colors));
    memcpy(mem + 0x3800, indices, sizeof(indices));
    regs[SP_VS_BASE] = 0x1000;
    regs[SP_VS_INSTR_SIZE] = 1;
    regs[SP_VS_CNTL_0] = VS_MERGED_REGS;
    regs[SP_PS_BASE] = 0x2000;
    regs[SP_PS_INSTR_SIZE] = 1;
    regs[SP_PS_CNTL_0] = PS_MERGED_REGS;
    regs[VFD_CNTL_0] = 2 << 8;
    regs[VFD_CNTL_1] = 0xfcfc;
    regs[VFD_VERTEX_BUFFER(0)] = 0x3000;
    regs[VFD_VERTEX_BUFFER(0) + 2] = sizeof(colors);
    regs[VFD_VERTEX_BUFFER(0) + 3] = 20;
    regs[VFD_FETCH_INSTR(0)] = 0x67 << 20 | FETCH_FLOAT;
    regs[VFD_FETCH_INSTR(1)] = 8 << 5 | 0x74 << 20 | FETCH_FLOAT;
    regs[VFD_DEST(0)] = 0xf;
    regs[VFD_DEST(1)] = 0x7 | 4 << 4;
    regs[SP_VS_OUTPUT_CNTL] = 2;
    regs[SP_VS_OUTPUT(0)] = 0xf00 | (4 | 0x700) << 16;
    regs[SP_VS_VPC_DEST(0)] = 4;
    regs[VPC_VS_CNTL] = 8 | 4 << 8 | 0xff << 16;
    regs[GRAS_CL_CNTL] = CLIP_ZERO_TO_ONE;
    regs[GRAS_CL_VPORT] = regs[GRAS_CL_VPORT + 1] = F(SIZE / 2);
    regs[GRAS_CL_VPORT + 2] = F(SIZE / 2);
    regs[GRAS_CL_VPORT + 3] = F(-SIZE / 2);
    regs[GRAS_CL_VPORT + 5] = F(1);
    regs[GRAS_SC_SCREEN_SCISSOR + 1] = (SIZE - 1) * 0x10001;
    regs[GRAS_SC_VIEWPORT_SCISSOR + 1] = (SIZE - 1) * 0x10001;
    regs[GRAS_SC_WINDOW_SCISSOR + 1] = (SIZE - 1) * 0x10001;
    regs[SP_REG_PROG_ID_0] = regs[SP_REG_PROG_ID_2] = 0xfcfcfcfc;
    regs[SP_REG_PROG_ID_1] = 0xfcfcfc00;
    regs[RB_PS_MRT_CNTL] = 1;
    regs[RB_PS_OUTPUT_MASK] = 0xf;
    regs[SP_PS_OUTPUT(0)] = 2;
    regs[RB_MRT(0)] = 0xf << 7;
    regs[RB_MRT(0) + MRT_BUF_INFO] = 0x30;
    regs[RB_MRT(0) + MRT_PITCH] = PITCH / 64;
    regs[RB_MRT(0) + MRT_BASE] = 0x10000;
    regs[RB_CNTL] = BUFFERS_IN_MEMORY << 22;
    a6xx_draw(g, CP_DRAW_INDX_OFFSET, draw, 7);
    /* A corner is near the colour of its vertex */
    v = at(0x10000, 0, SIZE - 1, false);
    EQ(v & 0xfff8f8f8, 0xff0000f8);

    /* The same in tiles of 32 by 32, copied to a tiled picture */
    for (int by = 0; by < SIZE; by += 32) {
        for (int bx = 0; bx < SIZE; bx += 32) {
            uint32_t from = bx | by << 16, to = from + 31 * 0x10001;

            regs[RB_CNTL] = regs[RB_RESOLVE_BIN] = 1 | 2 << 8;
            regs[RB_WINDOW_OFFSET] = regs[RB_RESOLVE_WINDOW_OFFSET] = from;
            regs[GRAS_SC_WINDOW_SCISSOR] = regs[RB_RESOLVE_TL] = from;
            regs[GRAS_SC_WINDOW_SCISSOR + 1] = regs[RB_RESOLVE_BR] = to;
            regs[RB_RESOLVE_INFO] = 3 | 0x30 << 7;
            regs[RB_RESOLVE_PITCH] = PITCH / 64;
            regs[RB_RESOLVE_BASE] = 0x20000;
            regs[RB_RESOLVE_CLEAR_COLOR] = 0xff112233;
            regs[RB_RESOLVE_OPERATION] = RESOLVE_CLEAR | 0xf << 4;
            a6xx_resolve(g);
            settle();
            EQ(ldl_le_p(g->gmem), 0xff112233);
            a6xx_draw(g, CP_DRAW_INDX_OFFSET, draw, 7);
            regs[RB_RESOLVE_OPERATION] = RESOLVE_STORE;
            a6xx_resolve(g);
        }
    }
    compare_pictures(__LINE__, 0x10000, 0x20000, true);

    /* Copied to one with red and blue the other way round */
    regs[GRAS_A2D_BLT_CNTL] = 0xf << 20 | 0x30 << 8;
    regs[GRAS_A2D_SRC_XMAX] = regs[GRAS_A2D_SRC_YMAX] = (SIZE - 1) << 8;
    regs[GRAS_A2D_DEST_BR] = (SIZE - 1) * 0x10001;
    regs[RB_A2D_DEST_INFO] = 0x30 | 1 << 10;
    regs[RB_A2D_DEST_BASE] = 0x30000;
    regs[RB_A2D_DEST_PITCH] = PITCH / 64;
    regs[TPL1_A2D_SRC_INFO] = 0x30 | 3 << 8;
    regs[TPL1_A2D_SRC_SIZE] = SIZE | SIZE << 15;
    regs[TPL1_A2D_SRC_BASE] = 0x20000;
    regs[TPL1_A2D_SRC_PITCH] = PITCH / 64 << 9;
    a6xx_blit(g);
    v = at(0x30000, 20, 30, false);
    v = (v & 0xff00ff00) | (v & 0xff) << 16 | (v >> 16 & 0xff);
    EQ(v, at(0x10000, 20, 30, false));

    /* From sections in the internal memory, each with the whole picture's size */
    regs[UCHE_GMEM_RANGE_MIN] = 16 * MEMORY_SIZE;
    regs[UCHE_GMEM_RANGE_MAX] = 16 * MEMORY_SIZE + A6XX_GMEM_SIZE - 1;
    regs[GRAS_A2D_BLT_CNTL] |= A2D_SCISSOR;
    regs[RB_A2D_DEST_INFO] = 0x30;
    regs[RB_A2D_DEST_BASE] = 0x50000;
    regs[TPL1_A2D_SRC_INFO] = 0x30 | TILE_DRAWN << 8;
    for (int by = 0; by < SIZE; by += 32) {
        for (int bx = 0; bx < SIZE; bx += 32) {
            uint32_t from = bx | by << 16;

            regs[GRAS_A2D_SCISSOR_TL] = regs[SP_WINDOW_OFFSET] = from;
            regs[GRAS_A2D_SCISSOR_BR] = from + 31 * 0x10001;
            regs[TPL1_A2D_SRC_BASE] = 16 * MEMORY_SIZE + 0x10000 +
                                      by * PITCH + bx * 4;
            a6xx_blit(g);
        }
    }
    compare_pictures(__LINE__, 0x10000, 0x50000, false);

    /*
     * One section with four samples: its rows are four times as long. Of a
     * triangle's pixels some have all samples, some none and some a part. Both
     * ways to copy it out must agree.
     */
    {
        static const uint32_t one[] = { 4 | 1 << 10, 1, 3, 0, 0x3800, 0, 3 };
        unsigned full = 0, none = 0, part = 0;

        regs[RB_DEST_MSAA_CNTL] = regs[RB_RAS_MSAA_CNTL] = 2;
        regs[RB_BLEND_CNTL] = 0xffffu << 16;
        regs[RB_RESOLVE_GMEM_INFO] = 2 << 3;
        regs[RB_CNTL] = regs[RB_RESOLVE_BIN] = 1 | 2 << 8;
        regs[RB_WINDOW_OFFSET] = regs[RB_RESOLVE_WINDOW_OFFSET] = 0;
        regs[GRAS_SC_WINDOW_SCISSOR] = regs[RB_RESOLVE_TL] = 0;
        regs[GRAS_SC_WINDOW_SCISSOR + 1] = regs[RB_RESOLVE_BR] = 31 * 0x10001;
        regs[GRAS_CL_VPORT] = regs[GRAS_CL_VPORT + 1] = F(16);
        regs[GRAS_CL_VPORT + 2] = F(16);
        regs[GRAS_CL_VPORT + 3] = F(-15);
        regs[RB_RESOLVE_CLEAR_COLOR] = 0;
        regs[RB_RESOLVE_OPERATION] = RESOLVE_CLEAR | 0xf << 4;
        a6xx_resolve(g);
        a6xx_draw(g, CP_DRAW_INDX_OFFSET, one, 7);
        regs[RB_RESOLVE_OPERATION] = RESOLVE_STORE;
        regs[RB_RESOLVE_BASE] = 0x60000;
        regs[RB_RESOLVE_INFO] = 0x30 << 7;
        a6xx_resolve(g);
        regs[GRAS_A2D_BLT_CNTL] = 0xf << 20 | 0x30 << 8;
        regs[GRAS_A2D_DEST_BR] = 31 * 0x10001;
        regs[GRAS_A2D_SRC_XMAX] = regs[GRAS_A2D_SRC_YMAX] = 31 << 8;
        regs[SP_WINDOW_OFFSET] = 0;
        regs[RB_A2D_DEST_BASE] = 0x70000;
        regs[TPL1_A2D_SRC_INFO] = 0x30 | TILE_DRAWN << 8 | 2 << 14 |
                                  A2D_SRC_AVERAGE;
        regs[TPL1_A2D_SRC_BASE] = 16 * MEMORY_SIZE;
        regs[TPL1_A2D_SRC_PITCH] = 32 * 4 * 4 / 64 << 9;
        /* The test's memory is not the internal one: put its content there */
        settle();
        memcpy(mem, g->gmem, 0x1000);
        for (int i = 0; i < 32; i++) {
            memcpy(mem + i * 512, g->gmem + i * 512, 512);
        }
        a6xx_blit(g);
        settle();
        for (int y = 0; y < 32; y++) {
            for (int px = 0; px < 32; px++) {
                uint32_t a = at(0x60000, px, y, false) >> 24;

                EQ(at(0x70000, px, y, false), at(0x60000, px, y, false));
                full += a == 255;
                none += !a;
                part += a && a < 255;
            }
        }
        EQ(full > 300 && none > 300 && part > 20 && part < 80, 1);
        regs[RB_DEST_MSAA_CNTL] = regs[RB_RAS_MSAA_CNTL] = 0;
        regs[RB_RESOLVE_GMEM_INFO] = 0;
        regs[GRAS_CL_VPORT] = regs[GRAS_CL_VPORT + 1] = F(SIZE / 2);
        regs[GRAS_CL_VPORT + 2] = F(SIZE / 2);
        regs[GRAS_CL_VPORT + 3] = F(-SIZE / 2);
        regs[GRAS_SC_WINDOW_SCISSOR + 1] = (SIZE - 1) * 0x10001;
        memcpy(mem + 0x1000, vs, sizeof(vs));
        memcpy(mem + 0x2000, fs, sizeof(fs));
        memcpy(mem + 0x4000, fs_tex, sizeof(fs_tex));
        memcpy(mem + 0x3800, indices, sizeof(indices));
    }
    regs[UCHE_GMEM_RANGE_MIN] = regs[UCHE_GMEM_RANGE_MAX] = 0;

    /* As a texture that fits the pixels exactly */
    memcpy(mem + 0x3000, coords, sizeof(coords));
    state[3] = 3 | 0x688 << 4 | 0x30 << 22;
    state[4] = SIZE | SIZE << 15;
    state[5] = PITCH << 7 | 1 << 29;
    state[7] = 0x20000;
    state[8] = 1 << 17;
    a6xx_load_state(g, state, 19);
    state[0] = 4 << 18 | 1 << 22;
    state[3] = 1 << 1 | 1 << 3 | 1 << 5 | 1 << 8;
    state[4] = state[5] = 0;
    a6xx_load_state(g, state, 7);
    regs[SP_PS_BASE] = 0x4000;
    regs[RB_CNTL] = BUFFERS_IN_MEMORY << 22;
    regs[RB_MRT(0) + MRT_BASE] = 0x40000;
    regs[RB_WINDOW_OFFSET] = regs[GRAS_SC_WINDOW_SCISSOR] = 0;
    a6xx_draw(g, CP_DRAW_INDX_OFFSET, draw, 7);
    compare_pictures(__LINE__, 0x10000, 0x40000, false);
}

/*
 * Two triangles that face different ways, with a stencil operation for each:
 * a second picture is only drawn where the one in front was. Its shader
 * branches on two conditions and has a loop.
 */
/* Shaders get the place of a pixel as an integer, in sixteenths */
static void test_position(void)
{
    /* cov.u32f32 r0.z, r1.z; the same for r0.w, r1.w; mul.f both with c0.x */
    static const uint64_t fs[] = {
        0x200c400200000006ull, 0x200c400300000007ull,
        0x4070000210000002ull, 0x4070000310000003ull,
        MOV(4, 0), MOV(5, 0x3f800000), END,
    };
    static const uint32_t draw[] = { 4 | 1 << 10, 1, 6, 0, 0x3800, 0, 6 };
    uint32_t inputs = regs[SP_REG_PROG_ID_2];

    memcpy(mem + 0x6000, fs, sizeof(fs));
    regs[SP_PS_BASE] = 0x6000;
    regs[SP_REG_PROG_ID_2] = deposit32(inputs, 16, 8, 6);
    g->consts[A6XX_FS][0] = F(1 / 16.0f / 32);
    regs[RB_MRT(0)] = 0xf << 7;
    regs[RB_RESOLVE_INFO] = 0x30 << 7;
    regs[RB_RESOLVE_GMEM_BASE] = 0;
    for (int card = 0; card < 2; card++) {
        uint32_t base = card ? 0x20000 : 0x10000;

        regs[RB_CNTL] = 1 | 2 << 8 | (card ? 0 : BUFFERS_IN_MEMORY << 22);
        regs[RB_MRT(0) + MRT_BASE] = regs[RB_RESOLVE_BASE] = base;
        a6xx_draw(g, CP_DRAW_INDX_OFFSET, draw, 7);
        if (card) {
            regs[RB_RESOLVE_OPERATION] = RESOLVE_STORE;
            a6xx_resolve(g);
        }
        settle();
        for (int i = 0; i < 32 * 32; i++) {
            uint32_t want = lrintf((i % 32 + 0.5f) / 32 * 255) |
                            lrintf((i / 32 + 0.5f) / 32 * 255) << 8 |
                            0xffu << 24;

            if (!same(at(base, i % 32, i / 32, false), want)) {
                fail(__LINE__, "pixel", at(base, i % 32, i / 32, false), want);
                break;
            }
        }
    }
    regs[SP_REG_PROG_ID_2] = inputs;
}

static void test_faces(void)
{
    /* (rpt2)bary.f r0.z, 0, r0.x; p0.x = 1; p0.y = 0; br.or !p0.x, !p0.y */
    static const uint64_t fs[] = {
        0x47308a0200002000ull, MOV(5, 0x3f800000), MOV(0xf8, 1), MOV(0xf9, 0),
        0x00900000ull << 32 | 1ull << 37 | 1ull << 45 | 1ull << 46 | 2,
        MOV(4, 0x3f000000),
        /* A loop: p0.x = 0; br p0.x, +3; p0.x = 1; jump -2; r0.w = 0.5 */
        MOV(0xf8, 0), 0x0080000000000003ull, MOV(0xf8, 1),
        0x01000000fffffffeull, MOV(3, 0x3f000000), END,
    };
    static const uint16_t indices[] = { 0, 1, 2, 1, 2, 3 };
    static const uint32_t draw[] = { 4 | 1 << 10, 1, 6, 0, 0x3800, 0, 6 };
    uint32_t picture[2][32 * 32], front = 0, clear = 0;

    memcpy(mem + 0x5000, fs, sizeof(fs));
    memcpy(mem + 0x3800, indices, sizeof(indices));
    regs[SP_PS_BASE] = 0x5000;
    regs[GRAS_CL_VPORT] = regs[GRAS_CL_VPORT + 1] = F(16);
    regs[GRAS_CL_VPORT + 2] = F(16);
    regs[GRAS_CL_VPORT + 3] = F(-16);
    regs[RB_RESOLVE_BIN] = 1 | 2 << 8;
    regs[RB_WINDOW_OFFSET] = regs[RB_RESOLVE_WINDOW_OFFSET] = 0;
    regs[GRAS_SC_WINDOW_SCISSOR] = regs[RB_RESOLVE_TL] = 0;
    regs[GRAS_SC_WINDOW_SCISSOR + 1] = regs[RB_RESOLVE_BR] = 31 * 0x10001;
    regs[RB_RESOLVE_GMEM_INFO] = 0;
    regs[RB_RESOLVE_PITCH] = PITCH / 64;
    regs[RB_DEPTH_BUFFER_INFO] = DEPTH_24_8;
    regs[RB_DEPTH_GMEM_BASE] = 0x8000;
    regs[RB_DEPTH_BUFFER_BASE] = 0x60000;
    regs[RB_DEPTH_BUFFER_PITCH] = PITCH / 64;
    regs[RB_DEPTH_CNTL] = 0;
    regs[RB_STENCIL_MASK] = regs[RB_STENCIL_WRITE_MASK] = 0xffff;
    regs[RB_STENCIL_REF_CNTL] = 5 | 9 << 8;

    for (int card = 0; card < 2; card++) {
        uint32_t base = card ? 0x20000 : 0x10000;

        /* In memory the software draws */
        regs[RB_CNTL] = 1 | 2 << 8 | (card ? 0 : BUFFERS_IN_MEMORY << 22);
        regs[RB_MRT(0) + MRT_BASE] = base;
        for (int y = 0; y < 32; y++) {
            memset(mem + base + y * PITCH, 0, 32 * 4);
            memset(mem + 0x60000 + y * PITCH, 0, 32 * 4);
        }
        if (card) {
            regs[RB_RESOLVE_CLEAR_COLOR] = 0;
            regs[RB_RESOLVE_OPERATION] = RESOLVE_CLEAR | 0xf << 4;
            regs[RB_RESOLVE_INFO] = 0x30 << 7;
            regs[RB_RESOLVE_GMEM_BASE] = 0;
            a6xx_resolve(g);
            regs[RB_RESOLVE_INFO] = A6XX_FMT_Z24S8 << 7;
            regs[RB_RESOLVE_GMEM_BASE] = 0x8000;
            a6xx_resolve(g);
        }
        /* Always, and the reference stays there: 5 in front, 9 behind */
        regs[RB_MRT(0)] = 0;
        regs[RB_STENCIL_CNTL] = STENCIL_ENABLE | STENCIL_ENABLE_BF |
                                (7 | 2 << 6) << 8 | (7 | 2 << 6) << 20;
        a6xx_draw(g, CP_DRAW_INDX_OFFSET, draw, 7);
        if (card) {
            /* Out to memory and in again, like for a second pass */
            regs[RB_RESOLVE_INFO] = A6XX_FMT_Z24S8 << 7;
            regs[RB_RESOLVE_GMEM_BASE] = 0x8000;
            regs[RB_RESOLVE_BASE] = 0x60000;
            regs[RB_RESOLVE_OPERATION] = RESOLVE_STORE;
            a6xx_resolve(g);
            settle();
            EQ(at(0x60000, 1, 30, false) >> 24 != at(0x60000, 30, 1, false) >> 24,
               1);
            regs[RB_RESOLVE_OPERATION] = RESOLVE_CLEAR | 0xf << 4;
            a6xx_resolve(g);
            regs[RB_RESOLVE_OPERATION] = RESOLVE_LOAD;
            a6xx_resolve(g);
        }
        /* Where it is 5, whatever the side */
        regs[RB_MRT(0)] = 0xf << 7;
        regs[RB_STENCIL_CNTL] = STENCIL_ENABLE | 2 << 8;
        a6xx_draw(g, CP_DRAW_INDX_OFFSET, draw, 7);
        if (card) {
            regs[RB_RESOLVE_INFO] = 0x30 << 7;
            regs[RB_RESOLVE_GMEM_BASE] = 0;
            regs[RB_RESOLVE_BASE] = base;
            regs[RB_RESOLVE_OPERATION] = RESOLVE_STORE;
            a6xx_resolve(g);
        }
        settle();
        for (int i = 0; i < 32 * 32; i++) {
            picture[card][i] = at(base, i % 32, i / 32, false);
        }
    }
    for (int i = 0; i < 32 * 32; i++) {
        if (!same(picture[0][i], picture[1][i])) {
            fail(__LINE__, "pixel", picture[1][i], picture[0][i]);
            break;
        }
        front += picture[0][i] >> 24 == 255;
        clear += !picture[0][i];
    }
    EQ(front > 400 && clear > 400, 1);

    /*
     * The same with four samples. The stencil goes to memory and comes back in
     * the middle, which leaves one of them. Only the edge may differ a little.
     */
    regs[RB_DEST_MSAA_CNTL] = regs[RB_RAS_MSAA_CNTL] = 2;
    regs[RB_BLEND_CNTL] = 0xffffu << 16;
    regs[RB_RESOLVE_GMEM_INFO] = 2 << 3;
    regs[RB_RESOLVE_INFO] = 0x30 << 7;
    regs[RB_RESOLVE_GMEM_BASE] = 0;
    regs[RB_RESOLVE_OPERATION] = RESOLVE_CLEAR | 0xf << 4;
    a6xx_resolve(g);
    regs[RB_RESOLVE_INFO] = A6XX_FMT_Z24S8 << 7;
    regs[RB_RESOLVE_GMEM_BASE] = 0x8000;
    a6xx_resolve(g);
    regs[RB_MRT(0)] = 0;
    regs[RB_STENCIL_CNTL] = STENCIL_ENABLE | STENCIL_ENABLE_BF |
                            (7 | 2 << 6) << 8 | (7 | 2 << 6) << 20;
    a6xx_draw(g, CP_DRAW_INDX_OFFSET, draw, 7);
    regs[RB_RESOLVE_BASE] = 0x60000;
    regs[RB_RESOLVE_OPERATION] = RESOLVE_STORE;
    a6xx_resolve(g);
    regs[RB_RESOLVE_OPERATION] = RESOLVE_CLEAR | 0xf << 4;
    a6xx_resolve(g);
    regs[RB_RESOLVE_OPERATION] = RESOLVE_LOAD;
    a6xx_resolve(g);
    regs[RB_MRT(0)] = 0xf << 7;
    regs[RB_STENCIL_CNTL] = STENCIL_ENABLE | 2 << 8;
    a6xx_draw(g, CP_DRAW_INDX_OFFSET, draw, 7);
    regs[RB_RESOLVE_INFO] = 0x30 << 7;
    regs[RB_RESOLVE_GMEM_BASE] = 0;
    regs[RB_RESOLVE_BASE] = 0x20000;
    regs[RB_RESOLVE_OPERATION] = RESOLVE_STORE;
    a6xx_resolve(g);
    settle();
    for (int i = front = 0; i < 32 * 32; i++) {
        front += at(0x20000, i % 32, i / 32, false) >> 24 !=
                 picture[0][i] >> 24;
    }
    EQ(front < 64, 1);

    /* A picture that goes to four samples and back stays the same */
    regs[RB_RESOLVE_BASE] = 0x10000;
    regs[RB_RESOLVE_OPERATION] = RESOLVE_LOAD;
    a6xx_resolve(g);
    regs[RB_RESOLVE_BASE] = 0x30000;
    regs[RB_RESOLVE_OPERATION] = RESOLVE_STORE;
    a6xx_resolve(g);
    settle();
    for (int i = 0; i < 32 * 32; i++) {
        EQ(at(0x30000, i % 32, i / 32, false), picture[0][i]);
    }
    regs[RB_DEST_MSAA_CNTL] = regs[RB_RAS_MSAA_CNTL] = 0;
    regs[RB_RESOLVE_GMEM_INFO] = 0;
    regs[RB_STENCIL_CNTL] = regs[RB_DEPTH_BUFFER_INFO] = 0;
    test_position();
}

int main(void)
{
    void *p;

    if (posix_memalign(&p, 64, sizeof(*g))) {
        return 1;
    }
    g = p;
    memset(g, 0, sizeof(*g));
    g->regs = regs;
    x = &g->exec;
    test_numbers();
    test_instructions();
    test_internal_memory();
    test_drawn_texture();
    test_video_texture();
    test_drawing();
    test_faces();
#ifdef CONFIG_MSM_A6XX_GL
    /* The same again with the graphics card, if there is one */
    a6xx_metal_init(g);
    if (g->metal) {
        uint32_t refused;

        test_drawing();
        test_faces();
        refused = a6xx_gl_refused(g);
        /* Five copies are from memory, which is not for the graphics card */
        EQ(refused, 5);
        a6xx_metal_destroy(g);
    }
#endif
    printf("RESULT: %s\n", fails ? "FAIL" : "PASS");
    return !!fails;
}

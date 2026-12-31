/*
 * Qualcomm Adreno 619 graphics processor: parts of the model
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_DISPLAY_MSM_A6XX_INTERNAL_H
#define HW_DISPLAY_MSM_A6XX_INTERNAL_H

#include "hw/display/msm_tiles.h"
#include "hw/display/msm_a6xx.h"
#include "msm_a6xx_metal.h"
#include "qemu/bitops.h"
#include "qemu/units.h"

#define A6XX_PAGE_SIZE          4096
#define A6XX_NUM_PAGES          8192
#define A6XX_GMEM_SIZE          (512 * KiB)
#define A6XX_NUM_CONSTS         (512 * 4)
#define A6XX_NUM_GROUPS         32

/* Stages, as the blocks of CP_LOAD_STATE6 count them */
enum {
    A6XX_VS, A6XX_HS, A6XX_DS, A6XX_GS, A6XX_FS, A6XX_CS, A6XX_STAGES,
};

typedef struct A6xxPage {
    uint64_t tag;               /* Page address, with the lowest bit set */
    bool writable;
    uint8_t *host;
} A6xxPage;

/* Instructions run on this many vertices or fragments at once */
#define A6XX_LANES              128
#define A6XX_VEC_LANES          4
#define A6XX_VECS               (A6XX_LANES / A6XX_VEC_LANES)

typedef float A6xxF32 __attribute__((vector_size(16)));
typedef uint32_t A6xxU32 __attribute__((vector_size(16)));
typedef int32_t A6xxS32 __attribute__((vector_size(16)));

/* One register component in every lane */
typedef union A6xxVec {
    float f[A6XX_LANES];
    uint32_t u[A6XX_LANES];
    int32_t i[A6XX_LANES];
    A6xxF32 vf[A6XX_VECS];
    A6xxU32 vu[A6XX_VECS];
    A6xxS32 vi[A6XX_VECS];
} A6xxVec;

#define A6XX_NUM_VARYINGS       128
#define A6XX_NUM_TEXTURES       64
#define A6XX_NUM_SAMPLERS       32
#define A6XX_NUM_UBOS           64
#define A6XX_NUM_BINDLESS       5
#define A6XX_NUM_SHADERS        64
#define A6XX_MAX_LEVELS         15
#define A6XX_TEX_WORDS          16
#define A6XX_SAMP_WORDS         4

/* Component numbers of the special registers */
#define A6XX_REG_SHARED         (48 * 4)
#define A6XX_REG_A0             (61 * 4)
#define A6XX_REG_A1             (61 * 4 + 1)
#define A6XX_REG_P0             (62 * 4)
#define A6XX_REG_NONE           (63 * 4)

typedef enum A6xxSrcKind {
    A6XX_SRC_REG,
    A6XX_SRC_CONST,
    A6XX_SRC_REL_REG,           /* Relative to a0.x */
    A6XX_SRC_REL_CONST,
    A6XX_SRC_IMMEDIATE,
} A6xxSrcKind;

typedef struct A6xxSrc {
    uint8_t kind;
    bool half;
    bool repeat;                /* Next component at each repetition */
    bool neg;
    bool abs;
    int32_t num;                /* Component, offset or immediate */
} A6xxSrc;

typedef struct A6xxInstr {
    uint8_t cat;
    uint8_t opc;
    uint8_t repeat;
    uint8_t cond;
    uint8_t dst;
    bool dst_half;
    bool dst_rel;
    bool sat;
    A6xxSrc src[3];
    /* Flow control */
    int32_t target;
    bool inv[2];
    uint8_t comp[2];
    /* Conversion and texture results */
    uint8_t src_type;
    uint8_t type;
    /* Textures */
    uint8_t wrmask;
    uint8_t samp;
    uint8_t tex;
    uint8_t flags;
    uint8_t desc_mode;
    uint8_t desc_base;
    /* What is needed of rare instructions only */
    uint32_t lo;
    uint32_t hi;
} A6xxInstr;

#define A6XX_TEX_3D             BIT(0)
#define A6XX_TEX_ARRAY          BIT(1)
#define A6XX_TEX_SHADOW         BIT(2)
#define A6XX_TEX_INDIRECT       BIT(3)
#define A6XX_TEX_OFFSET         BIT(4)
#define A6XX_TEX_PROJ           BIT(5)

/* Types of cat1, cat5 and cat6 instructions */
enum {
    A6XX_F16, A6XX_F32, A6XX_U16, A6XX_U32, A6XX_S16, A6XX_S32, A6XX_U8,
    A6XX_S8,
};

/* Texture instructions, in the order of their operation codes */
enum {
    A6XX_ISAM, A6XX_ISAML, A6XX_ISAMM, A6XX_SAM, A6XX_SAMB, A6XX_SAML,
    A6XX_SAMGQ, A6XX_GETLOD, A6XX_CONV, A6XX_CONVM, A6XX_GETSIZE, A6XX_GETBUF,
    A6XX_GETPOS, A6XX_GETINFO, A6XX_DSX, A6XX_DSY, A6XX_GATHER4R,
    A6XX_GATHER4G, A6XX_GATHER4B, A6XX_GATHER4A, A6XX_SAMGP0,
    A6XX_DSXPP = 24, A6XX_DSYPP, A6XX_RGETPOS, A6XX_RGETINFO, A6XX_TCINV,
};

typedef struct A6xxShader {
    uint64_t addr;
    uint32_t words;
    uint32_t *code;
    A6xxInstr *instr;
    uint32_t count;
    bool kills;
    bool merged;                /* Half registers are parts of full ones */
} A6xxShader;

/* What a pixel or texel consists of */
typedef enum A6xxKind {
    A6XX_UNKNOWN, A6XX_UNORM, A6XX_SNORM, A6XX_UINT, A6XX_SINT, A6XX_FLOAT,
    A6XX_FIXED,
} A6xxKind;

typedef struct A6xxFormat {
    uint8_t kind;
    uint8_t cpp;                /* Bytes, or 0 if it is not modelled */
    uint8_t comps;
    uint8_t bits[4];
} A6xxFormat;

#define A6XX_FMT_A8             0x02
#define A6XX_FMT_R8             0x03
#define A6XX_FMT_4444           0x08
#define A6XX_FMT_5551           0x0a
#define A6XX_FMT_1555           0x0c
#define A6XX_FMT_565            0x0e
#define A6XX_FMT_RG8            0x0f
#define A6XX_FMT_L8A8           0x13
#define A6XX_FMT_R16            0x15
#define A6XX_FMT_RGB8           0x21
#define A6XX_FMT_RGBA8          0x30
#define A6XX_FMT_RGBX8          0x31
#define A6XX_FMT_9995           0x35
#define A6XX_FMT_111110         0x42
#define A6XX_FMT_R32F           0x4a
#define A6XX_FMT_NV12           0x8e    /* Y; U and V */
#define A6XX_FMT_YV12           0x90    /* Y; U; V */
#define A6XX_FMT_Z24S8_RGBA8    0x91
#define A6XX_FMT_NV12_4R        0x97    /* Y; U and V, also for rendering */
#define A6XX_FMT_Z24S8          0xa0

/* A picture in memory, or in GMEM where it has no tiles */
typedef struct A6xxSurface {
    uint8_t *gmem;              /* NULL for memory */
    uint64_t base;
    uint32_t pitch;
    uint8_t samples;            /* Of a pixel in GMEM, side by side; or 0 */
    uint8_t cpp;
    uint8_t fmt;
    uint8_t swap;
    bool srgb;
    bool tiled;
    MsmTiles tiles;
} A6xxSurface;

/* The tile mode of what is drawn at the moment, for textures and copies */
#define TILE_DRAWN              2

typedef struct A6xxTexture {
    uint32_t desc[A6XX_TEX_WORDS];
    bool valid;
    bool unorm8;                /* Four components of eight bits or less */
    bool drawn;                 /* What is drawn at the moment, not memory */
    uint8_t samples;            /* If so, for each pixel */
    uint8_t type;
    uint8_t swiz[4];
    uint8_t levels;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint64_t layer_size[A6XX_MAX_LEVELS];
    A6xxSurface level[A6XX_MAX_LEVELS];
    uint8_t planes;             /* Of a video, or 0; the first is level 0 */
    bool chroma_mid[2];         /* Colours are between two pixels */
    A6xxSurface chroma[2];      /* Half as wide and as high */
} A6xxTexture;

typedef struct MsmA6xxGfx MsmA6xxGfx;

typedef struct A6xxExec {
    MsmA6xxGfx *gfx;
    uint32_t *consts;
    unsigned stage;
    unsigned n;                 /* Lanes in use, a multiple of four */
    bool masked;                /* Lanes disagree on where to continue */
    bool merged;
    bool prepared;              /* What runs once for a draw has run */
    A6xxVec mask;
    A6xxVec killed;
    uint32_t pc[A6XX_LANES];
    /* Varyings: the value at one vertex and the change towards the others */
    float var[3][A6XX_NUM_VARYINGS];
    A6xxVec tmp[4];
    A6xxVec src[4];
    A6xxVec reg[256];
    A6xxVec low[128];           /* Half registers that are not merged */
} A6xxExec;

struct MsmA6xxGfx {
    AddressSpace *as;
    const uint32_t *regs;
    /* State that CP_LOAD_STATE6 fills in */
    uint32_t consts[A6XX_STAGES][A6XX_NUM_CONSTS];
    uint32_t samp[A6XX_STAGES][A6XX_NUM_SAMPLERS][A6XX_SAMP_WORDS];
    uint32_t tex[A6XX_STAGES][A6XX_NUM_TEXTURES][A6XX_TEX_WORDS];
    uint32_t ubo[A6XX_STAGES][A6XX_NUM_UBOS][2];
    A6xxTexture texture[A6XX_NUM_TEXTURES * 2];
    A6xxShader shader[A6XX_STAGES][A6XX_NUM_SHADERS];
    A6xxPage page[A6XX_NUM_PAGES];
    uint8_t zero[A6XX_PAGE_SIZE];
    uint8_t scratch[A6XX_PAGE_SIZE];
    uint8_t gmem[A6XX_GMEM_SIZE];
    A6xxExec exec;
    struct MsmA6xxMetal *metal;
};

static inline uint64_t a6xx_addr(uint32_t lo, uint32_t hi)
{
    return ((uint64_t)hi << 32 | lo) & MAKE_64BIT_MASK(0, 49);
}

static inline uint64_t a6xx_reg64(const uint32_t *regs, uint32_t reg)
{
    return a6xx_addr(regs[reg], regs[reg + 1]);
}

#define UCHE_GMEM_RANGE_MIN     0xe0b
#define UCHE_GMEM_RANGE_MAX     0xe0d

/* The internal memory has addresses too, which no page table contains */
static inline uint8_t *a6xx_gmem_page(MsmA6xxGfx *g, uint64_t addr)
{
    uint64_t min = a6xx_reg64(g->regs, UCHE_GMEM_RANGE_MIN);
    uint64_t max = a6xx_reg64(g->regs, UCHE_GMEM_RANGE_MAX);

    addr &= -(uint64_t)A6XX_PAGE_SIZE;
    if (addr < min || addr > max ||
        addr - min > A6XX_GMEM_SIZE - A6XX_PAGE_SIZE) {
        return NULL;
    }
    return g->gmem + (addr - min);
}

/* Whether a page is part of the machine's memory */
static inline bool a6xx_page_is_mapped(MsmA6xxGfx *g, const A6xxPage *page)
{
    return page->tag && page->host != g->zero && page->host != g->scratch &&
           !(page->host >= g->gmem && page->host < g->gmem + A6XX_GMEM_SIZE);
}

uint8_t *a6xx_map(MsmA6xxGfx *g, uint64_t addr, bool write);

/* Memory of the machine at an address, up to the end of its page */
static inline uint8_t *a6xx_host(MsmA6xxGfx *g, uint64_t addr, bool write)
{
    A6xxPage *page = &g->page[addr / A6XX_PAGE_SIZE % A6XX_NUM_PAGES];

    if (likely(page->tag == ((addr & -(uint64_t)A6XX_PAGE_SIZE) | 1) &&
               (page->writable || !write))) {
        return page->host + addr % A6XX_PAGE_SIZE;
    }
    return a6xx_map(g, addr, write);
}

/* Addresses must be a multiple of four */
static inline uint32_t a6xx_read32(MsmA6xxGfx *g, uint64_t addr)
{
    return ldl_le_p(a6xx_host(g, addr & ~3ULL, false));
}

static inline void a6xx_write32(MsmA6xxGfx *g, uint64_t addr, uint32_t val)
{
    stl_le_p(a6xx_host(g, addr & ~3ULL, true), val);
}

/* Gives the pages back; the driver may put something else at an address */
void a6xx_unmap_all(MsmA6xxGfx *g);

/* Values of registers that the shaders of a stage need */
static inline uint64_t a6xx_bindless_base(const MsmA6xxGfx *g, unsigned stage,
                                          unsigned num)
{
    uint32_t reg = (stage == A6XX_CS ? 0xa9e8 : 0xab10) + num * 2;

    return a6xx_reg64(g->regs, reg) & ~63ULL;
}

static inline uint32_t a6xx_branch_constants(const MsmA6xxGfx *g,
                                             unsigned stage)
{
    return g->regs[stage == A6XX_FS ? 0xa981 : stage == A6XX_CS ? 0xa9b2
                                                               : 0xa801];
}

/* Surfaces */
extern const A6xxFormat a6xx_formats[256];
/* Which colour is at each position, for the four orders of a format */
extern const uint8_t a6xx_swap_order[4][4];

/* Fills in what follows from the format, the pitch and "tiled" */
void a6xx_surface_init(A6xxSurface *s);
void a6xx_read_bytes(MsmA6xxGfx *g, uint64_t addr, void *buf, uint32_t len);
void a6xx_write_bytes(MsmA6xxGfx *g, uint64_t addr, const void *buf,
                      uint32_t len);
/* Between the bytes of a pixel and red, green, blue and alpha */
void a6xx_unpack(const A6xxSurface *s, const uint8_t *p, bool raw, float *c);
void a6xx_pack(const A6xxSurface *s, uint8_t *p, const float *c);

/* Where a pixel is, counted from the base */
static inline uint64_t a6xx_offset(const A6xxSurface *s, uint32_t x, uint32_t y)
{
    if (!s->tiled) {
        return (uint64_t)y * s->pitch + x * s->cpp;
    }
    return msm_tiles_offset(&s->tiles, x, y);
}

/* Commands */
void a6xx_load_state(MsmA6xxGfx *g, const uint32_t *p, uint32_t n);
void a6xx_draw(MsmA6xxGfx *g, uint8_t opcode, const uint32_t *p, uint32_t n);
void a6xx_blit(MsmA6xxGfx *g);
void a6xx_resolve(MsmA6xxGfx *g);

/* Shaders. "count" is a number of instructions. */
const A6xxShader *a6xx_shader_get(MsmA6xxGfx *g, unsigned stage, uint64_t addr,
                                  uint32_t count, bool merged);
void a6xx_shader_run(A6xxExec *x, const A6xxShader *sh);
void a6xx_shader_run_preamble(A6xxExec *x, const A6xxShader *sh);
void a6xx_shader_cleanup(MsmA6xxGfx *g);
/* Registers from outside; floats are in single precision */
const A6xxVec *a6xx_reg_get(A6xxExec *x, unsigned num, bool half, bool is_float,
                            A6xxVec *buf);
void a6xx_reg_set(A6xxExec *x, unsigned num, bool half, bool is_float,
                  const A6xxVec *v);

/* Texture instructions; results go to tmp[0] to tmp[3] */
void a6xx_texture_instr(A6xxExec *x, const A6xxInstr *in);
/* The same with coordinates that are not in registers */
void a6xx_texture_fetch(A6xxExec *x, const A6xxInstr *in, const A6xxVec *u,
                        const A6xxVec *v);

static inline A6xxF32 a6xx_from_half(A6xxU32 h)
{
    const union {
        uint32_t u;
        float f;
    } scale = { .u = 0x77800000 };      /* 2 to the 112th */
    A6xxU32 m = (h & 0x7fff) << 13;
    A6xxF32 f = (A6xxF32)m * scale.f;
    A6xxU32 inf = (A6xxU32)(m >= 0x0f800000);

    return (A6xxF32)((A6xxU32)f | (inf & 0x7f800000) | (h & 0x8000) << 16);
}

/* Rounds to the nearest, or to the even one of two */
static inline A6xxU32 a6xx_to_half(A6xxF32 f)
{
    A6xxU32 v = (A6xxU32)f;
    A6xxU32 a = v & 0x7fffffff;
    A6xxU32 nan = (A6xxU32)(a > 0x7f800000);
    A6xxU32 big = (A6xxU32)(a >= 0x477ff000);
    A6xxU32 small = (A6xxU32)(a < 0x38800000);
    A6xxU32 d = (A6xxU32)((A6xxF32)a + 0.5f) - 0x3f000000;
    A6xxU32 b = a - 0x38000000;

    b = (b + 0xfff + ((b >> 13) & 1)) >> 13;
    b = (b & ~big) | (big & 0x7c00) | (nan & 0x200);
    return (v >> 16 & 0x8000) | (d & small) | (b & ~small);
}

static inline float a6xx_half_to_float(uint16_t h)
{
    return a6xx_from_half((A6xxU32) { h })[0];
}

static inline uint16_t a6xx_float_to_half(float f)
{
    return a6xx_to_half((A6xxF32) { f })[0];
}

/* The power controller */
void a6xx_gmu_reset(MsmA6xxState *s);
uint64_t a6xx_gmu_read(void *opaque, hwaddr addr, unsigned size);
void a6xx_gmu_write(void *opaque, hwaddr addr, uint64_t val, unsigned size);
void a6xx_reset_regs(MsmA6xxState *s);
bool a6xx_is_busy(MsmA6xxState *s);

#endif

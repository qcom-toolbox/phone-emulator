/*
 * Qualcomm Adreno 306 graphics processor: shaders and drawing
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_DISPLAY_MSM_A3XX_INTERNAL_H
#define HW_DISPLAY_MSM_A3XX_INTERNAL_H

#include "hw/display/msm_a3xx.h"
#include "qemu/bitops.h"
#include "qemu/units.h"

/* Context registers: the ones that describe drawing */
#define A3XX_CTX_BASE           0x2000
#define A3XX_CTX_REGS           0x400

/* Instructions run on this many vertices or fragments at once */
#define A3XX_LANES              128
#define A3XX_VEC_LANES          4
#define A3XX_VECS               (A3XX_LANES / A3XX_VEC_LANES)

typedef float A3xxF32 __attribute__((vector_size(16)));
typedef uint32_t A3xxU32 __attribute__((vector_size(16)));
typedef int32_t A3xxS32 __attribute__((vector_size(16)));

/* One register component in every lane */
typedef union A3xxVec {
    float f[A3XX_LANES];
    uint32_t u[A3XX_LANES];
    int32_t i[A3XX_LANES];
    A3xxF32 vf[A3XX_VECS];
    A3xxU32 vu[A3XX_VECS];
    A3xxS32 vi[A3XX_VECS];
} A3xxVec;

#define A3XX_NUM_CONSTS         (512 * 4)
#define A3XX_NUM_VARYINGS       64
/* Component numbers of the address and predicate registers */
#define A3XX_REG_A0             (61 * 4)
#define A3XX_REG_P0             (62 * 4)
#define A3XX_REG_NONE           (63 * 4)

typedef enum A3xxSrcKind {
    A3XX_SRC_REG,
    A3XX_SRC_CONST,
    A3XX_SRC_REL_REG,           /* Relative to a0.x */
    A3XX_SRC_REL_CONST,
    A3XX_SRC_IMMEDIATE,
} A3xxSrcKind;

typedef struct A3xxSrc {
    uint8_t kind;
    bool half;
    bool repeat;                /* Next component at each repetition */
    bool neg;
    bool abs;
    int32_t num;                /* Component, offset or immediate */
} A3xxSrc;

typedef struct A3xxInstr {
    uint8_t cat;
    uint8_t opc;
    uint8_t repeat;
    uint8_t cond;
    uint8_t dst;
    bool dst_half;
    bool dst_rel;
    bool sat;
    A3xxSrc src[3];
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
} A3xxInstr;

#define A3XX_TEX_3D             BIT(0)
#define A3XX_TEX_ARRAY          BIT(1)
#define A3XX_TEX_SHADOW         BIT(2)
#define A3XX_TEX_INDIRECT       BIT(3)
#define A3XX_TEX_OFFSET         BIT(4)
#define A3XX_TEX_PROJ           BIT(5)

/* Types of cat1 and cat5 instructions */
enum {
    A3XX_F16, A3XX_F32, A3XX_U16, A3XX_U32, A3XX_S16, A3XX_S32, A3XX_U8,
    A3XX_S8,
};

/* Texture instructions, in the order of their operation codes */
enum {
    A3XX_ISAM, A3XX_ISAML, A3XX_ISAMM, A3XX_SAM, A3XX_SAMB, A3XX_SAML,
    A3XX_SAMGQ, A3XX_GETLOD, A3XX_CONV, A3XX_CONVM, A3XX_GETSIZE, A3XX_GETBUF,
    A3XX_GETPOS, A3XX_GETINFO, A3XX_DSX, A3XX_DSY,
};

typedef struct A3xxShader {
    uint32_t addr;
    uint32_t words;
    uint32_t *code;
    A3xxInstr *instr;
    uint32_t count;
    bool kills;
} A3xxShader;

typedef struct MsmA3xxGfx MsmA3xxGfx;

typedef struct A3xxExec {
    MsmA3xxGfx *gfx;
    const uint32_t *consts;
    bool fragment;
    unsigned n;                 /* Lanes in use, a multiple of four */
    bool masked;                /* Lanes disagree on where to continue */
    A3xxVec mask;
    A3xxVec killed;
    uint32_t pc[A3XX_LANES];
    /* Varyings: the value at one vertex and the change towards the others */
    float var[3][A3XX_NUM_VARYINGS];
    A3xxVec tmp[4];
    A3xxVec src[3];
    /*
     * Half registers are a file of their own. A half-precision number is kept
     * in single-precision format, rounded to what the register can hold.
     */
    A3xxVec full[256];
    A3xxVec half[256];
} A3xxExec;

typedef struct A3xxPage {
    uint32_t tag;               /* Page number, with the lowest bit set */
    bool writable;
    uint8_t *host;
} A3xxPage;

#define A3XX_PAGE_SIZE          4096
#define A3XX_NUM_PAGES          2048
#define A3XX_GMEM_SIZE          (128 * KiB)
#define A3XX_NUM_SHADERS        64
#define A3XX_NUM_TEXTURES       64
#define A3XX_NUM_MIPADDRS       1024
#define A3XX_MAX_LEVELS         14

typedef struct A3xxTexture {
    bool valid;
    bool unorm8;                /* Four components of eight bits or less */
    uint8_t fmt;
    uint8_t type;
    uint8_t tile;
    uint8_t swap;
    uint8_t swiz[4];
    uint8_t cpp;
    uint8_t levels;
    bool srgb;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t layer_size;
    uint32_t pitch[A3XX_MAX_LEVELS];
    uint32_t addr[A3XX_MAX_LEVELS];
} A3xxTexture;

struct MsmA3xxGfx {
    AddressSpace *as;
    /* State that CP_LOAD_STATE fills in, vertex shader first */
    uint32_t consts[2][A3XX_NUM_CONSTS];
    uint32_t samp[A3XX_NUM_TEXTURES][2];
    uint32_t tex[A3XX_NUM_TEXTURES][4];
    uint32_t mipaddr[A3XX_NUM_MIPADDRS];
    /* The registers as they are for the current draw */
    uint32_t regs[A3XX_CTX_REGS];
    A3xxTexture texture[A3XX_NUM_TEXTURES];
    A3xxShader shader[2][A3XX_NUM_SHADERS];
    A3xxPage page[A3XX_NUM_PAGES];
    uint8_t zero[A3XX_PAGE_SIZE];
    uint8_t scratch[A3XX_PAGE_SIZE];
    uint8_t gmem[A3XX_GMEM_SIZE];
    A3xxExec exec;
};

static inline uint32_t a3xx_ctx(const MsmA3xxGfx *g, uint32_t reg)
{
    return g->regs[reg - A3XX_CTX_BASE];
}

uint8_t *a3xx_map(MsmA3xxGfx *g, uint32_t addr, bool write);

/* Memory of the machine at an address, up to the end of its page */
static inline uint8_t *a3xx_host(MsmA3xxGfx *g, uint32_t addr, bool write)
{
    A3xxPage *page = &g->page[addr / A3XX_PAGE_SIZE % A3XX_NUM_PAGES];

    if (likely(page->tag == ((addr & -A3XX_PAGE_SIZE) | 1) &&
               (page->writable || !write))) {
        return page->host + addr % A3XX_PAGE_SIZE;
    }
    return a3xx_map(g, addr, write);
}

/* Gives the pages back; the driver may put something else at an address */
void a3xx_unmap_all(MsmA3xxGfx *g);

void a3xx_load_state(MsmA3xxGfx *g, const uint32_t *p, uint32_t n);
/* Works on the registers in "regs"; indices follow the command inline or not */
void a3xx_draw(MsmA3xxGfx *g, const uint32_t *p, uint32_t n, bool inline_idx);

const A3xxShader *a3xx_shader_get(MsmA3xxGfx *g, bool fragment, uint32_t addr,
                                  uint32_t count);
void a3xx_shader_run(A3xxExec *x, const A3xxShader *sh);
void a3xx_shader_cleanup(MsmA3xxGfx *g);

/* Texture instructions; results go to tmp[0] to tmp[3] */
void a3xx_texture_instr(A3xxExec *x, const A3xxInstr *in);

/* Rounds to half precision */
static inline A3xxU32 a3xx_round_half(A3xxU32 v)
{
    return (v + 0xfff + ((v >> 13) & 1)) & ~0x1fffu;
}

static inline float a3xx_half_to_float(uint16_t h)
{
    uint32_t exp = extract32(h, 10, 5);
    uint32_t man = extract32(h, 0, 10);
    union {
        uint32_t u;
        float f;
    } v;

    if (!exp) {
        v.f = man * (1.0f / (1 << 24));
        v.u |= (uint32_t)(h & 0x8000) << 16;
        return v.f;
    }
    v.u = (uint32_t)(h & 0x8000) << 16 |
          (exp == 31 ? 0xff : exp + 112) << 23 | man << 13;
    return v.f;
}

#endif

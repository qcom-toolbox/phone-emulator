/*
 * Qualcomm Adreno 619 graphics processor: hardware backends
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_DISPLAY_MSM_A6XX_METAL_H
#define HW_DISPLAY_MSM_A6XX_METAL_H

#include "qemu/osdep.h"

typedef struct MsmA6xxGfx MsmA6xxGfx;
typedef struct A6xxShader A6xxShader;
typedef struct A6xxSurface A6xxSurface;

typedef struct A6xxMetalTri {
    /* Screen-space vertices (pixel center at integer, matching Vertex.x/y) */
    float x[3];
    float y[3];
    float z[3];
    float iw[3];
    float z_offset;
    uint32_t back;
    /* Offset into the draw's packed varyings float array (3 * num_var floats) */
    uint32_t var_off;
} A6xxMetalTri;

typedef struct A6xxMetalTarget {
    const A6xxSurface *s;
    uint32_t control;
    uint32_t blend;
    uint8_t regid;
    bool half;
} A6xxMetalTarget;

typedef struct A6xxMetalDraw {
    const A6xxShader *fs;
    unsigned num_var;
    int x0, y0, x1, y1;
    int offset_x, offset_y;
    unsigned bin_w, bin_h;
    bool gmem;
    unsigned samples;
    unsigned num_targets;
    A6xxMetalTarget target[8];
    bool dual_color;
    const A6xxSurface *depth;
    const A6xxSurface *stencil;
    uint32_t depth_control;
    uint32_t stencil_control;
    float blend_color[4];
} A6xxMetalDraw;

/* By msm_a6xx_metal.m on a Mac, by msm_a6xx_gl.c with OpenGL elsewhere */
#if defined(CONFIG_MSM_A6XX_METAL) || defined(CONFIG_MSM_A6XX_GL)

void a6xx_metal_init(MsmA6xxGfx *g);
void a6xx_metal_destroy(MsmA6xxGfx *g);
bool a6xx_metal_enabled(MsmA6xxGfx *g);

/* Flush pending GPU command buffer and write back all stored tiles to RAM. */
void a6xx_metal_flush(MsmA6xxGfx *g);

/* Defer a mid-IB 32-bit timestamp write until the next Metal flush. */
bool a6xx_metal_defer_write32(MsmA6xxGfx *g, uint64_t addr, uint32_t val);

/* Flush Metal if addr overlaps a pending deferred write or tile writeback. */
bool a6xx_metal_needs_flush_for_addr(MsmA6xxGfx *g, uint64_t addr);

/* Sync GPU GMEM + pending writebacks back into CPU g->gmem[] / RAM before CPU fallback. */
void a6xx_metal_sync_all(MsmA6xxGfx *g);

/* Mark GPU GMEM slots dirty-on-CPU after a CPU draw/resolve/blit modifies GMEM. */
void a6xx_metal_mark_cpu_gmem(MsmA6xxGfx *g, bool is_sysmem, bool is_blit);

/* Invalidate cached guest textures (called at submission / SMMU boundaries). */
void a6xx_metal_invalidate_textures(MsmA6xxGfx *g);

/* Try executing a resolve (CLEAR / LOAD / STORE / STORE_AND_CLEAR) on Metal. */
bool a6xx_metal_resolve(MsmA6xxGfx *g);

/* Try executing a CP_BLIT (A2D GMEM->RAM store / MSAA resolve) on Metal. */
bool a6xx_metal_blit(MsmA6xxGfx *g);

/* Try executing a draw's clipped triangles on Metal. */
bool a6xx_metal_draw(MsmA6xxGfx *g, const A6xxMetalDraw *d,
                     const A6xxMetalTri *tris, uint32_t n_tris,
                     const float *tri_vars, uint32_t var_floats);

/* How much the OpenGL backend has left to the software renderer, for tests */
uint64_t a6xx_gl_refused(MsmA6xxGfx *g);

#else

static inline void a6xx_metal_init(MsmA6xxGfx *g) {}
static inline void a6xx_metal_destroy(MsmA6xxGfx *g) {}
static inline bool a6xx_metal_enabled(MsmA6xxGfx *g) { return false; }
static inline void a6xx_metal_flush(MsmA6xxGfx *g) {}
static inline bool a6xx_metal_defer_write32(MsmA6xxGfx *g, uint64_t addr, uint32_t val) { return false; }
static inline bool a6xx_metal_needs_flush_for_addr(MsmA6xxGfx *g, uint64_t addr) { return false; }
static inline void a6xx_metal_sync_all(MsmA6xxGfx *g) {}
static inline void a6xx_metal_mark_cpu_gmem(MsmA6xxGfx *g, bool is_sysmem, bool is_blit) {}
static inline void a6xx_metal_invalidate_textures(MsmA6xxGfx *g) {}
static inline bool a6xx_metal_resolve(MsmA6xxGfx *g) { return false; }
static inline bool a6xx_metal_blit(MsmA6xxGfx *g) { return false; }
static inline bool a6xx_metal_draw(MsmA6xxGfx *g, const A6xxMetalDraw *d,
                                   const A6xxMetalTri *tris, uint32_t n_tris,
                                   const float *tri_vars, uint32_t var_floats)
{
    return false;
}

#endif

#endif

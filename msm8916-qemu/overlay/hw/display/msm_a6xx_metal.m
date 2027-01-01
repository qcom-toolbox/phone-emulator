/*
 * Qualcomm Adreno 619 graphics processor: Apple Metal hardware backend
 *
 * Translates Adreno 619 fragment shaders (ir3), render targets (GMEM tiles),
 * textures (linear, macro-tiled, and YUV 4:2:0), and resolves onto the host
 * macOS Metal GPU with unified-memory zero-overhead staging and seamless
 * fallback to the software renderer for rare or unsupported operations.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "qemu/osdep.h"
#include <math.h>
#include "msm_a6xx_internal.h"
#include "msm_a6xx_metal.h"
#include "qemu/bswap.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/timer.h"

/* Register offsets shared with msm_a6xx_draw.c */
#define RB_CNTL                 0x8800
#define   BIN_WIDTH(v)              (extract32(v, 0, 6) << 5)
#define   BIN_HEIGHT(v)             (extract32(v, 8, 7) << 4)
#define RB_RENDER_CNTL          0x8801
#define   RENDER_FS_DISABLE         BIT(7)
#define RB_PS_OUTPUT_CNTL       0x880b
#define   OUTPUT_DUAL_COLOR         BIT(0)
#define   OUTPUT_DEPTH              BIT(1)
#define   OUTPUT_SAMPLE_MASK        BIT(2)
#define RB_MRT_BLEND            (BIT(0) | BIT(1))
#define RB_MRT_ROP_ENABLE       BIT(2)
#define RB_MRT_ROP(v)           extract32(v, 3, 4)
#define RB_MRT_COMPONENTS(v)    extract32(v, 7, 4)
#define RB_ALPHA_TEST_CNTL      0x8864
#define   ALPHA_TEST                BIT(8)
#define RB_DEPTH_CNTL           0x8871
#define   DEPTH_TEST                BIT(0)
#define   DEPTH_WRITE               BIT(1)
#define   DEPTH_FUNC(v)             extract32(v, 2, 3)
#define RB_STENCIL_CNTL         0x8880
#define   STENCIL_ENABLE            BIT(0)
#define   STENCIL_ENABLE_BF         BIT(1)
#define RB_STENCIL_REF_CNTL     0x8887
#define RB_STENCIL_MASK         0x8888
#define RB_STENCIL_WRITE_MASK   0x8889
#define RB_RESOLVE_TL           0x88d1
#define RB_RESOLVE_BR           0x88d2
#define RB_RESOLVE_BIN          0x88d3
#define RB_RESOLVE_WINDOW_OFFSET 0x88d4
#define RB_RESOLVE_GMEM_INFO    0x88d5
#define RB_RESOLVE_GMEM_BASE    0x88d6
#define RB_RESOLVE_INFO         0x88d7
#define RB_RESOLVE_BASE         0x88d8
#define RB_RESOLVE_PITCH        0x88da
#define RB_RESOLVE_CLEAR_COLOR  0x88df
#define RB_RESOLVE_OPERATION    0x88e3
#define   RESOLVE_TYPE(v)           extract32(v, 0, 2)
#define     RESOLVE_STORE               0
#define     RESOLVE_STORE_AND_CLEAR     1
#define     RESOLVE_CLEAR               2
#define     RESOLVE_LOAD                3
#define   RESOLVE_SAMPLE_0          BIT(2)
#define   RESOLVE_CLEAR_MASK(v)     extract32(v, 4, 4)
#define SP_PS_OUTPUT_CNTL       0xa98c
#define SP_PS_INITIAL_TEX_LOAD_CNTL 0xa99e
#define SP_PS_INITIAL_TEX_LOAD(n) (0xa99f + (n))
#define SP_PS_INITIAL_TEX_INDEX(n) (0xa9a3 + (n))
#define TPL1_GFX_BORDER_COLOR_BASE 0xb302
#define TPL1_WINDOW_OFFSET      0xb307
#define   BORDER_COLOR_SIZE         128
#define SP_REG_PROG_ID_0        0xb983
#define SP_REG_PROG_ID_1        0xb984
#define SP_REG_PROG_ID_2        0xb985
#define GRAS_A2D_BLT_CNTL       0x8400
#define   A2D_ROTATE(v)             extract32(v, 0, 3)
#define   A2D_SOLID_COLOR           BIT(7)
#define   A2D_SCISSOR               BIT(16)
#define   A2D_MASK(v)               extract32(v, 20, 4)
#define   A2D_IFMT(v)               extract32(v, 24, 3)
#define     IFMT_INTEGER                5
#define GRAS_A2D_SRC_XMIN       0x8401
#define GRAS_A2D_SRC_XMAX       0x8402
#define GRAS_A2D_SRC_YMIN       0x8403
#define GRAS_A2D_SRC_YMAX       0x8404
#define GRAS_A2D_DEST_TL        0x8405
#define GRAS_A2D_DEST_BR        0x8406
#define GRAS_A2D_SCISSOR_TL     0x840a
#define GRAS_A2D_SCISSOR_BR     0x840b
#define RB_A2D_DEST_INFO        0x8c17
#define RB_A2D_DEST_BASE        0x8c18
#define RB_A2D_DEST_PITCH       0x8c1a
#define TPL1_A2D_SRC_INFO       0xb4c0
#define   A2D_SAMPLES(v)            MSAA_SAMPLES((v) >> 14)
#define   A2D_SRC_AVERAGE           BIT(18)
#define TPL1_A2D_SRC_SIZE       0xb4c1
#define TPL1_A2D_SRC_BASE       0xb4c2
#define TPL1_A2D_SRC_PITCH      0xb4c4
#define SP_WINDOW_OFFSET        0xb4d1

#define MSAA_SAMPLES(v)         (1u << MIN(extract32(v, 0, 2), 2))

/* ir3 opcodes (matching msm_a6xx_shader.c) */
enum {
    OPC_NOP, OPC_BR, OPC_JUMP, OPC_CALL, OPC_RET, OPC_KILL, OPC_END,
    OPC_EMIT, OPC_CUT, OPC_CHMASK, OPC_CHSH, OPC_FLOW_REV,
    OPC_BKT = 16, OPC_GETLAST = 20, OPC_GETONE = 21, OPC_SHPS = 23,
    OPC_SHPE = 24, OPC_PREDT = 29, OPC_PREDF, OPC_PREDE,
};
enum { BR, BR_OR, BR_AND, BR_CONST, BR_ANY, BR_ALL, BR_X };
enum {
    ADD_F, MIN_F, MAX_F, MUL_F, SIGN_F, CMPS_F, ABSNEG_F, CMPV_F,
    FLOOR_F = 9, CEIL_F, RNDNE_F, RNDAZ_F, TRUNC_F,
    ADD_U = 16, ADD_S, SUB_U, SUB_S, CMPS_U, CMPS_S, MIN_U, MIN_S, MAX_U,
    MAX_S, ABSNEG_S,
    AND_B = 28, OR_B, NOT_B, XOR_B,
    CMPV_U = 33, CMPV_S,
    MUL_F_MUL2 = 35, ADD_F_MUL2, MUL_F_DIV2, ADD_F_DIV2,
    MUL_U = 48, MUL_S, MULL_U, BFREV_B, CLZ_S, CLZ_B, SHL_B, SHR_B, ASHR_B,
    BARY_F, MGEN_B, GETBIT_B, SETRM, CBITS_B,
};
enum {
    MAD_U16, MADSH_U16, MAD_S16, MADSH_M16, MAD_U24, MAD_S24, MAD_F16,
    MAD_F32, SEL_B16, SEL_B32, SEL_S16, SEL_S32, SEL_F16, SEL_F32, SAD_S16,
    SAD_S32,
    MAD_F16_MUL2 = 20, MAD_F32_MUL2, MAD_F16_DIV2, MAD_F32_DIV2,
    SHRM, SHLM, SHRG, SHLG, ANDG, DPACC, WMM,
};
enum {
    RCP, RSQ, LOG2, EXP2, SIN, COS, SQRT, HRSQ = 9, HLOG2, HEXP2,
};
enum {
    LDIB = 6, RESBASE = 12, RESINFO = 15, STIB = 29, LDC = 30,
    GETSPID = 36, GETWID, GETFIBERID,
    OLD = 64, LDG = OLD, LDL, LDP, STG, STL, STP, LDLW = OLD + 10, STLW,
    STC = OLD + 28, STSC, LDLV = OLD + 31,
};
enum { TEX_1D, TEX_2D, TEX_CUBE, TEX_3D, TEX_BUFFER };
enum { WRAP_REPEAT, WRAP_CLAMP, WRAP_MIRROR, WRAP_BORDER, WRAP_MIRROR_CLAMP };
enum {
    DESC_UNIFORM, DESC_BINDLESS_A1_UNIFORM, DESC_BINDLESS_NONUNIFORM,
    DESC_BINDLESS_A1_NONUNIFORM, DESC_NONUNIFORM, DESC_BINDLESS_UNIFORM,
    DESC_BINDLESS_IMM, DESC_BINDLESS_A1_IMM,
};

#define METAL_MAX_TEX_BINDINGS  16
#define METAL_MAX_UBO_BINDINGS  8
#define METAL_MAX_GMEM_SLOTS    16
#define METAL_MAX_PIPELINES     512
#define METAL_MAX_TEXTURES      256
#define METAL_MAX_SAMPLERS      128
#define METAL_MAX_DS_STATES     128
#define METAL_MAX_WRITEBACKS    256
#define METAL_MAX_TS_WRITES     256
#define METAL_RING_SIZE         (32 * 1024 * 1024)
#define METAL_WB_SIZE           (32 * 1024 * 1024)
#define METAL_UPLOAD_SIZE       (64 * 1024 * 1024)

static bool metal_log_on(void)
{
    static int on = -1;
    if (on < 0) {
        on = getenv("FP4_METAL_LOG") != NULL;
    }
    return on;
}

#define MLOG(fmt, ...) do { \
    if (metal_log_on()) { \
        fprintf(stderr, "a6xx-metal: " fmt "\n", ##__VA_ARGS__); \
    } \
} while (0)

/* ---- Texture / UBO bindings discovered during shader analysis ---- */

typedef struct MetalTexBind {
    bool bindless;
    uint8_t desc_base;
    uint8_t tex_num;
    uint8_t samp_num;
    bool is_int;
    bool need_samp;
} MetalTexBind;

typedef struct MetalUboBind {
    bool bindless;
    uint8_t desc_base;
    uint8_t ubo_num;
} MetalUboBind;

/* ---- Pipeline cache entry ---- */

typedef struct MetalPipeKey {
    uint64_t fs_hash;
    uint32_t fs_words;
    uint32_t prog_id0;
    uint32_t prog_id1;
    uint32_t prog_id2;
    uint32_t ps_out_cntl;
    uint32_t rb_ps_out_cntl;
    uint32_t init_tex_cntl;
    uint32_t init_tex_load[4];
    uint32_t init_tex_idx[4];
    uint32_t branch_consts;
    uint8_t num_targets;
    uint8_t samples;
    uint8_t dual_color;
    uint8_t fs_merged;
    uint8_t depth_fmt;      /* 0, R16, Z24S8, R32F */
    uint8_t has_stencil;
    uint8_t fs_disable;
    uint8_t pad;
    struct {
        uint8_t fmt;
        uint8_t srgb;
        uint8_t regid;
        uint8_t half;
        uint32_t control;
        uint32_t blend;
    } rt[8];
} MetalPipeKey;

typedef struct MetalPipeEntry {
    bool used;
    bool failed;
    MetalPipeKey key;
    id<MTLRenderPipelineState> pso;
    uint8_t num_tex;
    MetalTexBind tex[METAL_MAX_TEX_BINDINGS];
    uint8_t num_ubo;
    MetalUboBind ubo[METAL_MAX_UBO_BINDINGS];
} MetalPipeEntry;

/* ---- GMEM tile shadow slot ---- */

typedef struct MetalGmemSlot {
    bool valid;
    uint32_t gmem_base;
    uint32_t bin_w;
    uint32_t bin_h;
    uint8_t fmt;
    uint8_t samples;
    bool is_depth;
    MTLPixelFormat pix_fmt;
    id<MTLTexture> tex;
    id<MTLTexture> srgb_view;
    id<MTLTexture> stencil_view;
    bool dirty_on_gpu;
    bool dirty_on_cpu;
    bool has_clear;
    bool has_clear_stencil;
    int last_off_x;
    int last_off_y;
    bool has_last_off;
    uint64_t use_seq;
    double clear_rgba[4];
    double clear_depth;
    uint32_t clear_stencil;
} MetalGmemSlot;

#define METAL_MAX_CLEAR_PSOS    32
typedef struct MetalClearPso {
    bool used;
    MTLPixelFormat pix_fmt;
    uint8_t samples;
    bool is_depth;
    id<MTLRenderPipelineState> pso;
} MetalClearPso;

/* ---- Cached guest texture ---- */

typedef struct MetalTexEntry {
    bool used;
    uint32_t desc[A6XX_TEX_WORDS];
    id<MTLTexture> tex;
    uint64_t addr_start;
    uint64_t addr_end;
} MetalTexEntry;

/* ---- Cached sampler ---- */

typedef struct MetalSampEntry {
    bool used;
    uint32_t words[A6XX_SAMP_WORDS];
    id<MTLSamplerState> samp;
} MetalSampEntry;

/* ---- Cached depth-stencil state ---- */

typedef struct MetalDsEntry {
    bool used;
    uint32_t depth_cntl;
    uint32_t stencil_cntl;
    uint32_t stencil_mask;
    uint32_t stencil_wmask;
    id<MTLDepthStencilState> state;
} MetalDsEntry;

/* ---- Pending GPU -> guest RAM tile writeback ---- */

typedef struct MetalWriteback {
    A6xxSurface mem;
    int x0, y0, x1, y1;
    uint32_t wb_off;
    uint32_t row_bytes;
    bool tiled_packed;
    uint32_t w_blk;
    uint32_t rem_off;
    uint32_t rem_row;
    uint64_t addr_start;
    uint64_t addr_end;
} MetalWriteback;

/* ---- Pending GPU -> CPU gmem[] readback ---- */

typedef struct MetalGmemSync {
    MetalGmemSlot *slot;
    uint32_t wb_off;
    uint32_t bytes;
} MetalGmemSync;

/* ---- Main Metal backend state ---- */

typedef struct MsmA6xxMetal {
    id<MTLDevice> dev;
    id<MTLCommandQueue> queue;
    id<MTLLibrary> util_lib;
    id<MTLFunction> vs_func;
    id<MTLFunction> clear_vs_func;
    id<MTLFunction> clear_fs_func;
    id<MTLComputePipelineState> untile_pso;
    id<MTLComputePipelineState> yuv_pso;
    id<MTLComputePipelineState> store_color_pso;
    id<MTLComputePipelineState> store_msaa_pso;
    id<MTLComputePipelineState> readback_msaa_pso;
    id<MTLComputePipelineState> store_z24s8_pso;
    id<MTLComputePipelineState> load_z24s8_pso;
    id<MTLTexture> dummy_tex;
    id<MTLSamplerState> dummy_samp;

    /* Per-submission active command buffer & open render pass */
    id<MTLCommandBuffer> cmd_buf;
    id<MTLRenderCommandEncoder> enc;
    MetalGmemSlot *enc_rt[8];
    uint8_t enc_rt_srgb[8];
    uint8_t enc_num_rt;
    MetalGmemSlot *enc_ds;
    int enc_off_x, enc_off_y;
    unsigned enc_bin_w, enc_bin_h;
    unsigned enc_samples;

    /* Unified-memory ring buffers (MTLStorageModeShared) */
    id<MTLBuffer> data_buf;
    uint32_t data_off;
    id<MTLBuffer> wb_buf;
    uint32_t wb_off;
    id<MTLBuffer> up_buf;
    uint32_t up_off;

    /* Caches */
    MetalGmemSlot gmem[METAL_MAX_GMEM_SLOTS];
    MetalPipeEntry pipes[METAL_MAX_PIPELINES];
    MetalTexEntry tex_cache[METAL_MAX_TEXTURES];
    MetalSampEntry samp_cache[METAL_MAX_SAMPLERS];
    MetalDsEntry ds_cache[METAL_MAX_DS_STATES];
    MetalClearPso clear_psos[METAL_MAX_CLEAR_PSOS];

    /* Pending writebacks & deferred mid-IB timestamp writes */
    MetalWriteback wbs[METAL_MAX_WRITEBACKS];
    uint32_t num_wbs;
    struct { uint64_t addr; uint32_t val; } ts_writes[METAL_MAX_TS_WRITES];
    uint32_t num_ts_writes;

    /* Stats & profiling */
    uint64_t draws_gpu;
    uint64_t draws_culled;
    uint64_t draws_cpu;
    uint64_t draws_sysmem;
    uint64_t blits_gpu;
    uint64_t blits_cpu;
    uint64_t resolves_gpu;
    uint64_t resolves_cpu;
    uint64_t flushes;
    uint64_t fl_event, fl_inval, fl_overlap, fl_ring;
    uint64_t pipe_compiles;
    uint64_t cf_pipes;
    uint64_t ns_gpu_exec;
    uint64_t max_cmd_gpu_us;
    uint64_t tex_hits;
    uint64_t tex_misses;
    uint64_t tex_inval;
    uint64_t fb_alpha, fb_smask, fb_rop, fb_pipe, fb_gmem;
    uint64_t fb_sep_stencil, fb_tex, fb_ring, fb_dirty_cpu;
    uint64_t res_fb_cmask, res_fb_load, res_fb_depth, res_fb_slot;
    uint64_t res_fb_subclear, res_fb_clean, res_fb_ring, res_fb_dirty_cpu;
    uint64_t ns_flush_wait;
    uint64_t ns_writeback;
    uint64_t ns_tex_upload;
    uint64_t ns_pipe_compile;
    uint64_t ns_sync_all;
    uint64_t ns_draw_total;
    uint64_t ns_cpu_blit;
    uint64_t ns_cpu_vs;
    uint64_t ns_cpu_draw;
    uint64_t blit_solid, blit_gmem_dst, blit_gmem_src, blit_ram2ram;
    uint32_t log_msl_fail;
    uint32_t log_tex_fail;
    uint32_t log_pipe_fail;
    uint32_t log_gmem_fail;
    uint32_t log_blit_cnt;
    uint32_t log_res_load_cnt;
    uint64_t use_seq;
} MsmA6xxMetal;

/* ---- Utility Metal Shaders (VS + Untile + YUV + Tile Store) ---- */

static const char *UTIL_MSL =
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"\n"
"struct A6xxVert { float4 pos; };\n"
"vertex float4 a6xx_vs(const device A6xxVert *v [[buffer(0)]],\n"
"                      uint vid [[vertex_id]]) {\n"
"    return v[vid].pos;\n"
"}\n"
"vertex float4 a6xx_clear_vs(constant float &z [[buffer(0)]],\n"
"                            uint vid [[vertex_id]]) {\n"
"    float2 p = float2((vid == 1u) ? 3.0f : -1.0f, (vid == 2u) ? 3.0f : -1.0f);\n"
"    return float4(p, z, 1.0f);\n"
"}\n"
"fragment float4 a6xx_clear_fs(constant float4 &clr [[buffer(0)]]) {\n"
"    return clr;\n"
"}\n"
"\n"
"struct UntileParams {\n"
"    uint width, height, pitch, cpp;\n"
"    uint shift_x, shift_y, banks, tiled;\n"
"    uint swap, fmt, dst_row_bytes, pad;\n"
"};\n"
"\n"
"static inline uint msm_tile_off(uint x, uint y, uint pitch, uint cpp,\n"
"                                uint shift_x, uint shift_y, uint banks) {\n"
"    uint bx = x >> shift_x;\n"
"    uint by = y >> shift_y;\n"
"    uint lx = x & ((1u << shift_x) - 1u);\n"
"    uint ly = y & ((1u << shift_y) - 1u);\n"
"    uint pixel = (lx & 1u) | ((ly & 1u) << 1) | ((lx & 2u) << 1) |\n"
"                 ((ly & 2u) << 2) | ((lx & 0x1cu) << 2) | ((ly & 4u) << 5);\n"
"    uint block = ((bx & 1u) * 7u) ^ (cpp < 16u ? (bx & 2u) : 0u) ^\n"
"                 ((bx >> 1) << 3) ^ ((by & 1u) * 6u) ^\n"
"                 (((by >> 1) & 1u) * 3u) ^ (((by >> 2) & banks) << 5);\n"
"    return ((by >> 2) * (pitch << (shift_y + 2u))) + ((block << 8) | (pixel * cpp));\n"
"}\n"
"\n"
"kernel void a6xx_untile_buf(const device uint8_t *src [[buffer(0)]],\n"
"                            device uint8_t *dst [[buffer(1)]],\n"
"                            constant UntileParams &p [[buffer(2)]],\n"
"                            uint2 gid [[thread_position_in_grid]]) {\n"
"    if (gid.x >= p.width || gid.y >= p.height) return;\n"
"    uint soff = p.tiled ? msm_tile_off(gid.x, gid.y, p.pitch, p.cpp,\n"
"                                       p.shift_x, p.shift_y, p.banks)\n"
"                        : (gid.y * p.pitch + gid.x * p.cpp);\n"
"    uint doff = gid.y * p.dst_row_bytes + gid.x * p.cpp;\n"
"    if (p.cpp == 4u && p.swap != 0u && (p.fmt == 0x30u || p.fmt == 0x31u)) {\n"
"        uint8_t b0 = src[soff + 0], b1 = src[soff + 1];\n"
"        uint8_t b2 = src[soff + 2], b3 = src[soff + 3];\n"
"        if (p.swap == 1u) { /* BGRA -> RGBA */\n"
"            dst[doff + 0] = b2; dst[doff + 1] = b1;\n"
"            dst[doff + 2] = b0; dst[doff + 3] = b3;\n"
"        } else if (p.swap == 2u) { /* ARGB -> RGBA */\n"
"            dst[doff + 0] = b1; dst[doff + 1] = b2;\n"
"            dst[doff + 2] = b3; dst[doff + 3] = b0;\n"
"        } else { /* ABGR -> RGBA */\n"
"            dst[doff + 0] = b3; dst[doff + 1] = b2;\n"
"            dst[doff + 2] = b1; dst[doff + 3] = b0;\n"
"        }\n"
"    } else {\n"
"        for (uint i = 0; i < p.cpp; i++) {\n"
"            dst[doff + i] = src[soff + i];\n"
"        }\n"
"    }\n"
"}\n"
"\n"
"struct YuvParams {\n"
"    uint width, height, planes, tiled;\n"
"    uint y_pitch, y_sx, y_sy, y_banks;\n"
"    uint c_pitch, c_sx, c_sy, c_banks;\n"
"    uint c_cpp, u_off, v_off, dst_row_bytes;\n"
"};\n"
"\n"
"kernel void a6xx_yuv_to_rgba(const device uint8_t *src [[buffer(0)]],\n"
"                             device uint8_t *dst [[buffer(1)]],\n"
"                             constant YuvParams &p [[buffer(2)]],\n"
"                             uint2 gid [[thread_position_in_grid]]) {\n"
"    if (gid.x >= p.width || gid.y >= p.height) return;\n"
"    uint yoff = p.tiled ? msm_tile_off(gid.x, gid.y, p.y_pitch, 1u,\n"
"                                       p.y_sx, p.y_sy, p.y_banks)\n"
"                        : (gid.y * p.y_pitch + gid.x);\n"
"    uint cx = gid.x >> 1, cy = gid.y >> 1;\n"
"    uint coff = p.tiled ? msm_tile_off(cx, cy, p.c_pitch, p.c_cpp,\n"
"                                       p.c_sx, p.c_sy, p.c_banks)\n"
"                        : (cy * p.c_pitch + cx * p.c_cpp);\n"
"    uint8_t yv = src[yoff];\n"
"    uint8_t uv, vv;\n"
"    if (p.planes == 2u) {\n"
"        uv = src[p.u_off + coff + 0];\n"
"        vv = src[p.u_off + coff + 1];\n"
"    } else {\n"
"        uv = src[p.u_off + coff];\n"
"        vv = src[p.v_off + coff];\n"
"    }\n"
"    uint doff = gid.y * p.dst_row_bytes + gid.x * 4u;\n"
"    dst[doff + 0] = yv; dst[doff + 1] = uv; dst[doff + 2] = vv; dst[doff + 3] = 255u;\n"
"}\n"
"\n"
"struct StoreParams {\n"
"    uint x0, y0, w, h;\n"
"    uint cpp, swap, fmt, row_bytes;\n"
"    uint samples, mean, tiled_pack, nbx;\n"
"    uint shift_x, shift_y, to_srgb, rem_off;\n"
"    uint w_blk, rem_row, pad0, pad1;\n"
"};\n"
"\n"
"static inline float lin2srgb(float v) {\n"
"    v = clamp(v, 0.0f, 1.0f);\n"
"    return (v <= 0.0031308f) ? (v * 12.92f) : (1.055f * pow(v, 1.0f / 2.4f) - 0.055f);\n"
"}\n"
"\n"
"static inline uint store_byte_off(uint2 gid, constant StoreParams &p) {\n"
"    if (p.tiled_pack) {\n"
"        if (gid.x < p.w_blk) {\n"
"            uint bx = gid.x >> p.shift_x;\n"
"            uint by = gid.y >> p.shift_y;\n"
"            uint lx = gid.x & ((1u << p.shift_x) - 1u);\n"
"            uint ly = gid.y & ((1u << p.shift_y) - 1u);\n"
"            uint pixel = (lx & 1u) | ((ly & 1u) << 1) | ((lx & 2u) << 1) |\n"
"                         ((ly & 2u) << 2) | ((lx & 0x1cu) << 2) | ((ly & 4u) << 5);\n"
"            return ((by * p.nbx + bx) << 8) + pixel * p.cpp;\n"
"        }\n"
"        return p.rem_off + gid.y * p.rem_row + (gid.x - p.w_blk) * p.cpp;\n"
"    }\n"
"    return gid.y * p.row_bytes + gid.x * p.cpp;\n"
"}\n"
"\n"
"static inline uint8_t u8_norm(float v) {\n"
"    return (uint8_t)clamp(v * 255.0f + 0.5f, 0.0f, 255.0f);\n"
"}\n"
"\n"
"static inline void pack_color(device uint8_t *out, float4 c, constant StoreParams &p) {\n"
"    if (p.to_srgb) {\n"
"        c = float4(lin2srgb(c.r), lin2srgb(c.g), lin2srgb(c.b), c.a);\n"
"    }\n"
"    float4 s = c;\n"
"    if (p.swap == 1u) s = float4(c.b, c.g, c.r, c.a);\n"
"    else if (p.swap == 2u) s = float4(c.a, c.r, c.g, c.b);\n"
"    else if (p.swap == 3u) s = float4(c.a, c.b, c.g, c.r);\n"
"    if (p.fmt == 0x30u || p.fmt == 0x31u) {\n"
"        out[0] = u8_norm(s.r); out[1] = u8_norm(s.g);\n"
"        out[2] = u8_norm(s.b); out[3] = u8_norm(s.a);\n"
"    } else if (p.fmt == 0x03u || p.fmt == 0x02u) {\n"
"        out[0] = u8_norm(c.r);\n"
"    } else if (p.fmt == 0x0fu || p.fmt == 0x13u) {\n"
"        out[0] = u8_norm(c.r); out[1] = u8_norm(c.g);\n"
"    } else if (p.fmt == 0x0eu) {\n"
"        uint r = (uint)clamp(s.r * 31.0f + 0.5f, 0.0f, 31.0f);\n"
"        uint g = (uint)clamp(s.g * 63.0f + 0.5f, 0.0f, 63.0f);\n"
"        uint b = (uint)clamp(s.b * 31.0f + 0.5f, 0.0f, 31.0f);\n"
"        uint v = r | (g << 5) | (b << 11);\n"
"        out[0] = v & 0xffu; out[1] = (v >> 8) & 0xffu;\n"
"    } else if (p.fmt == 0x62u) {\n"
"        half4 h = half4(s);\n"
"        ushort4 u = as_type<ushort4>(h);\n"
"        for (uint i = 0; i < 4; i++) {\n"
"            out[i*2] = u[i] & 0xffu; out[i*2+1] = (u[i] >> 8) & 0xffu;\n"
"        }\n"
"    } else if (p.fmt == 0x36u || p.fmt == 0x37u) {\n"
"        uint r = (uint)clamp(s.r * 1023.0f + 0.5f, 0.0f, 1023.0f);\n"
"        uint g = (uint)clamp(s.g * 1023.0f + 0.5f, 0.0f, 1023.0f);\n"
"        uint b = (uint)clamp(s.b * 1023.0f + 0.5f, 0.0f, 1023.0f);\n"
"        uint a = (uint)clamp(s.a * 3.0f + 0.5f, 0.0f, 3.0f);\n"
"        uint v = r | (g << 10) | (b << 20) | (a << 30);\n"
"        out[0] = v & 0xffu; out[1] = (v >> 8) & 0xffu;\n"
"        out[2] = (v >> 16) & 0xffu; out[3] = (v >> 24) & 0xffu;\n"
"    } else if (p.fmt == 0x4au) {\n"
"        uint v = as_type<uint>(c.r);\n"
"        out[0] = v & 0xffu; out[1] = (v >> 8) & 0xffu;\n"
"        out[2] = (v >> 16) & 0xffu; out[3] = (v >> 24) & 0xffu;\n"
"    } else if (p.fmt == 0x82u) {\n"
"        uint4 u = as_type<uint4>(s);\n"
"        for (uint i = 0; i < 4; i++) {\n"
"            out[i*4+0] = u[i] & 0xffu; out[i*4+1] = (u[i] >> 8) & 0xffu;\n"
"            out[i*4+2] = (u[i] >> 16) & 0xffu; out[i*4+3] = (u[i] >> 24) & 0xffu;\n"
"        }\n"
"    }\n"
"}\n"
"\n"
"kernel void a6xx_store_color(texture2d<float, access::read> tex [[texture(0)]],\n"
"                             device uint8_t *dst [[buffer(0)]],\n"
"                             constant StoreParams &p [[buffer(1)]],\n"
"                             uint2 gid [[thread_position_in_grid]]) {\n"
"    if (gid.x >= p.w || gid.y >= p.h) return;\n"
"    float4 c = tex.read(uint2(p.x0 + gid.x, p.y0 + gid.y));\n"
"    pack_color(dst + store_byte_off(gid, p), c, p);\n"
"}\n"
"\n"
"kernel void a6xx_store_msaa(texture2d_ms<float, access::read> tex [[texture(0)]],\n"
"                            device uint8_t *dst [[buffer(0)]],\n"
"                            constant StoreParams &p [[buffer(1)]],\n"
"                            uint2 gid [[thread_position_in_grid]]) {\n"
"    if (gid.x >= p.w || gid.y >= p.h) return;\n"
"    uint2 coord = uint2(p.x0 + gid.x, p.y0 + gid.y);\n"
"    float4 c = tex.read(coord, 0);\n"
"    if (p.mean && p.samples > 1u) {\n"
"        for (uint i = 1u; i < p.samples; i++) c += tex.read(coord, i);\n"
"        c /= float(p.samples);\n"
"    }\n"
"    pack_color(dst + store_byte_off(gid, p), c, p);\n"
"}\n"
"\n"
"kernel void a6xx_readback_msaa(texture2d_ms<float, access::read> tex [[texture(0)]],\n"
"                               device uint8_t *dst [[buffer(0)]],\n"
"                               constant StoreParams &p [[buffer(1)]],\n"
"                               uint2 gid [[thread_position_in_grid]]) {\n"
"    if (gid.x >= p.w || gid.y >= p.h) return;\n"
"    uint2 coord = uint2(p.x0 + gid.x, p.y0 + gid.y);\n"
"    uint base = gid.y * p.row_bytes + gid.x * p.cpp * p.samples;\n"
"    for (uint s = 0u; s < p.samples; s++) {\n"
"        pack_color(dst + base + s * p.cpp, tex.read(coord, s), p);\n"
"    }\n"
"}\n"
"\n"
"kernel void a6xx_store_z24s8(texture2d<float, access::read> dtex [[texture(0)]],\n"
"                             texture2d<uint, access::read> stex [[texture(1)]],\n"
"                             device uint32_t *dst [[buffer(0)]],\n"
"                             constant StoreParams &p [[buffer(1)]],\n"
"                             uint2 gid [[thread_position_in_grid]]) {\n"
"    if (gid.x >= p.w || gid.y >= p.h) return;\n"
"    uint2 coord = uint2(p.x0 + gid.x, p.y0 + gid.y);\n"
"    float d = clamp(dtex.read(coord).r, 0.0f, 1.0f);\n"
"    uint z24 = (uint)(d * 16777215.0f + 0.5f) & 0xffffffu;\n"
"    uint s8 = stex.read(coord).r & 0xffu;\n"
"    dst[store_byte_off(gid, p) >> 2] = z24 | (s8 << 24);\n"
"}\n";

/* ---- Format & State Mapping Helpers ---- */

static MTLPixelFormat a6xx_fmt_to_mtl_rt(uint8_t fmt, bool srgb)
{
    switch (fmt) {
    case A6XX_FMT_RGBA8:
    case A6XX_FMT_RGBX8:
        return srgb ? MTLPixelFormatRGBA8Unorm_sRGB : MTLPixelFormatRGBA8Unorm;
    case A6XX_FMT_R8:
    case A6XX_FMT_A8:
        return MTLPixelFormatR8Unorm;
    case A6XX_FMT_RG8:
    case A6XX_FMT_L8A8:
        return MTLPixelFormatRG8Unorm;
    case A6XX_FMT_565:
        return MTLPixelFormatRGBA8Unorm; /* Render in RGBA8, pack 565 on store */
    case 0x36:
    case 0x37:
        return MTLPixelFormatRGB10A2Unorm;
    case A6XX_FMT_R32F:
        return MTLPixelFormatR32Float;
    case 0x62: /* RGBA16F */
        return MTLPixelFormatRGBA16Float;
    case 0x82: /* RGBA32F */
        return MTLPixelFormatRGBA32Float;
    default:
        return MTLPixelFormatInvalid;
    }
}

static MTLPixelFormat a6xx_fmt_to_mtl_tex(uint8_t fmt, bool srgb, bool *need_rgba8_conv)
{
    *need_rgba8_conv = false;
    switch (fmt) {
    case A6XX_FMT_RGBA8:
    case A6XX_FMT_RGBX8:
        return srgb ? MTLPixelFormatRGBA8Unorm_sRGB : MTLPixelFormatRGBA8Unorm;
    case A6XX_FMT_R8:
    case A6XX_FMT_A8:
        return MTLPixelFormatR8Unorm;
    case A6XX_FMT_RG8:
    case A6XX_FMT_L8A8:
        return MTLPixelFormatRG8Unorm;
    case A6XX_FMT_565:
    case A6XX_FMT_4444:
    case A6XX_FMT_5551:
    case A6XX_FMT_1555:
    case A6XX_FMT_RGB8:
    case A6XX_FMT_9995:
        *need_rgba8_conv = true;
        return srgb ? MTLPixelFormatRGBA8Unorm_sRGB : MTLPixelFormatRGBA8Unorm;
    case 0x15: /* R16_UNORM */
        return MTLPixelFormatR16Unorm;
    case 0x17: /* R16F */
        return MTLPixelFormatR16Float;
    case 0x36:
    case 0x37:
        return MTLPixelFormatRGB10A2Unorm;
    case A6XX_FMT_111110:
        return MTLPixelFormatRG11B10Float;
    case 0x43:
        return MTLPixelFormatRG16Unorm;
    case 0x45:
        return MTLPixelFormatRG16Float;
    case A6XX_FMT_R32F:
        return MTLPixelFormatR32Float;
    case 0x60:
        return MTLPixelFormatRGBA16Unorm;
    case 0x62:
        return MTLPixelFormatRGBA16Float;
    case 0x67:
        return MTLPixelFormatRG32Float;
    case 0x82:
        return MTLPixelFormatRGBA32Float;
    default:
        return MTLPixelFormatInvalid;
    }
}

static MTLPixelFormat a6xx_depth_to_mtl(uint8_t fmt)
{
    switch (fmt) {
    case A6XX_FMT_Z24S8:
        return MTLPixelFormatDepth32Float_Stencil8;
    case A6XX_FMT_R16:
        return MTLPixelFormatDepth16Unorm;
    case A6XX_FMT_R32F:
        return MTLPixelFormatDepth32Float;
    default:
        return MTLPixelFormatInvalid;
    }
}

static bool a6xx_blend_factor_to_mtl(unsigned f, MTLBlendFactor *out)
{
    switch (f) {
    case 0:  *out = MTLBlendFactorZero; return true;
    case 1:  *out = MTLBlendFactorOne; return true;
    case 4:  *out = MTLBlendFactorSourceColor; return true;
    case 5:  *out = MTLBlendFactorOneMinusSourceColor; return true;
    case 6:  *out = MTLBlendFactorSourceAlpha; return true;
    case 7:  *out = MTLBlendFactorOneMinusSourceAlpha; return true;
    case 8:  *out = MTLBlendFactorDestinationColor; return true;
    case 9:  *out = MTLBlendFactorOneMinusDestinationColor; return true;
    case 10: *out = MTLBlendFactorDestinationAlpha; return true;
    case 11: *out = MTLBlendFactorOneMinusDestinationAlpha; return true;
    case 12: *out = MTLBlendFactorBlendColor; return true;
    case 13: *out = MTLBlendFactorOneMinusBlendColor; return true;
    case 14: *out = MTLBlendFactorBlendAlpha; return true;
    case 15: *out = MTLBlendFactorOneMinusBlendAlpha; return true;
    case 16: *out = MTLBlendFactorSourceAlphaSaturated; return true;
    case 20: *out = MTLBlendFactorSource1Color; return true;
    case 21: *out = MTLBlendFactorOneMinusSource1Color; return true;
    case 22: *out = MTLBlendFactorSource1Alpha; return true;
    case 23: *out = MTLBlendFactorOneMinusSource1Alpha; return true;
    default: return false;
    }
}

static MTLBlendOperation a6xx_blend_op_to_mtl(unsigned op)
{
    switch (op) {
    case 0: return MTLBlendOperationAdd;
    case 1: return MTLBlendOperationSubtract;
    case 2: return MTLBlendOperationReverseSubtract;
    case 3: return MTLBlendOperationMin;
    default: return MTLBlendOperationMax;
    }
}

static MTLCompareFunction a6xx_cmp_to_mtl(unsigned func)
{
    switch (func & 7) {
    case 0: return MTLCompareFunctionNever;
    case 1: return MTLCompareFunctionLess;
    case 2: return MTLCompareFunctionEqual;
    case 3: return MTLCompareFunctionLessEqual;
    case 4: return MTLCompareFunctionGreater;
    case 5: return MTLCompareFunctionNotEqual;
    case 6: return MTLCompareFunctionGreaterEqual;
    default: return MTLCompareFunctionAlways;
    }
}

static MTLStencilOperation a6xx_stencil_op_to_mtl(unsigned op)
{
    switch (op & 7) {
    case 0: return MTLStencilOperationKeep;
    case 1: return MTLStencilOperationZero;
    case 2: return MTLStencilOperationReplace;
    case 3: return MTLStencilOperationIncrementClamp;
    case 4: return MTLStencilOperationDecrementClamp;
    case 5: return MTLStencilOperationInvert;
    case 6: return MTLStencilOperationIncrementWrap;
    default: return MTLStencilOperationDecrementWrap;
    }
}

static MTLTextureSwizzle a6xx_swiz_to_mtl(unsigned sw)
{
    switch (sw) {
    case 0: return MTLTextureSwizzleRed;
    case 1: return MTLTextureSwizzleGreen;
    case 2: return MTLTextureSwizzleBlue;
    case 3: return MTLTextureSwizzleAlpha;
    case 4: return MTLTextureSwizzleZero;
    default: return MTLTextureSwizzleOne;
    }
}

static MTLSamplerAddressMode a6xx_wrap_to_mtl(unsigned w)
{
    switch (w) {
    case WRAP_REPEAT:       return MTLSamplerAddressModeRepeat;
    case WRAP_CLAMP:        return MTLSamplerAddressModeClampToEdge;
    case WRAP_MIRROR:       return MTLSamplerAddressModeMirrorRepeat;
    case WRAP_BORDER:       return MTLSamplerAddressModeClampToBorderColor;
    case WRAP_MIRROR_CLAMP: return MTLSamplerAddressModeMirrorClampToEdge;
    default:                return MTLSamplerAddressModeClampToEdge;
    }
}

/* ---- Ring-buffer allocator helpers ---- */

static uint32_t ring_alloc(uint32_t *off, uint32_t cap, uint32_t bytes, uint32_t align)
{
    uint32_t a = (*off + align - 1) & ~(align - 1);
    if (a + bytes > cap) {
        return UINT32_MAX;
    }
    *off = a + bytes;
    return a;
}

/* ---- Command buffer & encoder lifecycle ---- */

static void metal_end_encoder(MsmA6xxMetal *m)
{
    if (m->enc) {
        [m->enc endEncoding];
        [m->enc release];
        m->enc = nil;
        m->enc_num_rt = 0;
        m->enc_ds = NULL;
    }
}

static id<MTLCommandBuffer> metal_get_cmd(MsmA6xxMetal *m)
{
    if (!m->cmd_buf) {
        m->cmd_buf = [[m->queue commandBuffer] retain];
    }
    return m->cmd_buf;
}

static inline int64_t metal_now_ns(void)
{
    return metal_log_on() ? qemu_clock_get_ns(QEMU_CLOCK_REALTIME) : 0;
}

/* Copy a completed linear or GPU-block-packed writeback buffer back into guest RAM */
static void metal_apply_writeback(MsmA6xxGfx *g, MsmA6xxMetal *m,
                                  const MetalWriteback *wb)
{
    int64_t t0 = metal_now_ns();
    const uint8_t *src = (const uint8_t *)[m->wb_buf contents] + wb->wb_off;
    int w = wb->x1 - wb->x0;
    int h = wb->y1 - wb->y0;
    uint32_t cpp = wb->mem.cpp;

    if (!wb->mem.tiled) {
        for (int row = 0; row < h; row++) {
            uint64_t addr = wb->mem.base +
                            (uint64_t)(wb->y0 + row) * wb->mem.pitch +
                            (uint64_t)wb->x0 * cpp;
            a6xx_write_bytes(g, addr, src + (size_t)row * wb->row_bytes,
                             (uint32_t)w * cpp);
        }
        if (t0) m->ns_writeback += (uint64_t)(metal_now_ns() - t0);
        return;
    }

    if (wb->tiled_packed) {
        /* GPU already swizzled each 256-byte Adreno micro-block -> 64x fewer calls! */
        uint32_t sx = wb->mem.tiles.shift_x, sy = wb->mem.tiles.shift_y;
        uint32_t bw = 1u << sx, bh = 1u << sy;
        uint32_t nbx = wb->w_blk >> sx, nby = (uint32_t)h >> sy;
        for (uint32_t by = 0; by < nby; by++) {
            int gy = wb->y0 + (int)(by * bh);
            for (uint32_t bx = 0; bx < nbx; bx++) {
                int gx = wb->x0 + (int)(bx * bw);
                uint64_t addr = wb->mem.base + msm_tiles_offset(&wb->mem.tiles, gx, gy);
                const uint8_t *blk = src + ((size_t)(by * nbx + bx) << 8);
                if (likely(addr % A6XX_PAGE_SIZE + 256 <= A6XX_PAGE_SIZE)) {
                    memcpy(a6xx_host(g, addr, true), blk, 256);
                } else {
                    a6xx_write_bytes(g, addr, blk, 256);
                }
            }
        }
        /* Copy any narrow right-edge strip (e.g. 8px on 1080px screen edge) */
        if ((int)wb->w_blk < w) {
            const uint8_t *rsrc = src + wb->rem_off;
            int rem_w = w - (int)wb->w_blk;
            for (int row = 0; row < h; row++) {
                int gy = wb->y0 + row;
                const uint8_t *srow = rsrc + (size_t)row * wb->rem_row;
                for (int col = 0; col < rem_w; col++) {
                    int gx = wb->x0 + (int)wb->w_blk + col;
                    uint64_t addr = wb->mem.base + msm_tiles_offset(&wb->mem.tiles, gx, gy);
                    if (likely(addr % A6XX_PAGE_SIZE + cpp <= A6XX_PAGE_SIZE)) {
                        memcpy(a6xx_host(g, addr, true), srow + (size_t)col * cpp, cpp);
                    } else {
                        a6xx_write_bytes(g, addr, srow + (size_t)col * cpp, cpp);
                    }
                }
            }
        }
        if (t0) m->ns_writeback += (uint64_t)(metal_now_ns() - t0);
        return;
    }

    /* Fallback for non-block-aligned edge tiles (e.g. rightmost 1080%16=8 strip) */
    for (int row = 0; row < h; row++) {
        int gy = wb->y0 + row;
        const uint8_t *srow = src + (size_t)row * wb->row_bytes;
        for (int col = 0; col < w; col++) {
            int gx = wb->x0 + col;
            uint64_t addr = wb->mem.base + msm_tiles_offset(&wb->mem.tiles, gx, gy);
            if (likely(addr % A6XX_PAGE_SIZE + cpp <= A6XX_PAGE_SIZE)) {
                memcpy(a6xx_host(g, addr, true), srow + (size_t)col * cpp, cpp);
            } else {
                a6xx_write_bytes(g, addr, srow + (size_t)col * cpp, cpp);
            }
        }
    }
    if (t0) m->ns_writeback += (uint64_t)(metal_now_ns() - t0);
}

void a6xx_metal_flush(MsmA6xxGfx *g)
{
    MsmA6xxMetal *m = g->metal;
    if (!m) {
        return;
    }
    @autoreleasepool {
        metal_end_encoder(m);
        if (m->cmd_buf) {
            int64_t t0 = metal_now_ns();
            [m->cmd_buf commit];
            [m->cmd_buf waitUntilCompleted];
            if (t0) m->ns_flush_wait += (uint64_t)(metal_now_ns() - t0);
            double gdt = [m->cmd_buf GPUEndTime] - [m->cmd_buf GPUStartTime];
            if (gdt > 0.0) {
                uint64_t gns = (uint64_t)(gdt * 1e9);
                m->ns_gpu_exec += gns;
                if (gns / 1000 > m->max_cmd_gpu_us) {
                    m->max_cmd_gpu_us = gns / 1000;
                }
            }
            if ([m->cmd_buf status] != MTLCommandBufferStatusCompleted) {
                NSError *err = [m->cmd_buf error];
                MLOG("cmd_buf ERROR status=%ld: %s", (long)[m->cmd_buf status],
                     err ? [[err localizedDescription] UTF8String] : "?");
            }
            [m->cmd_buf release];
            m->cmd_buf = nil;
            m->flushes++;
        }
        for (uint32_t i = 0; i < m->num_wbs; i++) {
            metal_apply_writeback(g, m, &m->wbs[i]);
        }
        m->num_wbs = 0;
        for (uint32_t i = 0; i < m->num_ts_writes; i++) {
            a6xx_write32(g, m->ts_writes[i].addr, m->ts_writes[i].val);
        }
        m->num_ts_writes = 0;
        m->data_off = 0;
        m->wb_off = 0;
        m->up_off = 0;
    }
}

bool a6xx_metal_defer_write32(MsmA6xxGfx *g, uint64_t addr, uint32_t val)
{
    MsmA6xxMetal *m = g->metal;
    if (!m || (!m->cmd_buf && m->num_wbs == 0 && m->num_ts_writes == 0)) {
        return false;
    }
    if (m->num_ts_writes >= METAL_MAX_TS_WRITES) {
        return false;
    }
    m->ts_writes[m->num_ts_writes].addr = addr;
    m->ts_writes[m->num_ts_writes].val = val;
    m->num_ts_writes++;
    return true;
}

bool a6xx_metal_needs_flush_for_addr(MsmA6xxGfx *g, uint64_t addr)
{
    MsmA6xxMetal *m = g->metal;
    if (!m) {
        return false;
    }
    for (uint32_t i = 0; i < m->num_ts_writes; i++) {
        if (m->ts_writes[i].addr == addr) {
            return true;
        }
    }
    for (uint32_t i = 0; i < m->num_wbs; i++) {
        if (addr >= m->wbs[i].addr_start && addr < m->wbs[i].addr_end) {
            return true;
        }
    }
    return false;
}

/* Upload CPU-modified g->gmem[] back into a GPU GMEM slot before Metal uses it */
static bool metal_upload_gmem_slot(MsmA6xxGfx *g, MsmA6xxMetal *m, MetalGmemSlot *s)
{
    if (!s->dirty_on_cpu) {
        return true;
    }
    /* MSAA and depth/stencil textures cannot be blitted directly from linear buffers */
    if (s->is_depth || s->samples > 1 || s->fmt == A6XX_FMT_565) {
        return false;
    }
    uint32_t cpp = a6xx_formats[s->fmt].cpp;
    uint32_t row_bytes = s->bin_w * cpp;
    uint32_t total = row_bytes * s->bin_h;
    if (!cpp || s->gmem_base + total > A6XX_GMEM_SIZE) {
        return false;
    }
    uint32_t off = ring_alloc(&m->up_off, METAL_UPLOAD_SIZE, total, 256);
    if (off == UINT32_MAX) {
        a6xx_metal_flush(g);
        off = ring_alloc(&m->up_off, METAL_UPLOAD_SIZE, total, 256);
        if (off == UINT32_MAX) {
            return false;
        }
    }
    memcpy((uint8_t *)[m->up_buf contents] + off, g->gmem + s->gmem_base, total);
    metal_end_encoder(m);
    id<MTLBlitCommandEncoder> blit = [metal_get_cmd(m) blitCommandEncoder];
    [blit copyFromBuffer:m->up_buf
            sourceOffset:off
       sourceBytesPerRow:row_bytes
     sourceBytesPerImage:total
              sourceSize:MTLSizeMake(s->bin_w, s->bin_h, 1)
               toTexture:s->tex
        destinationSlice:0
        destinationLevel:0
       destinationOrigin:MTLOriginMake(0, 0, 0)];
    [blit endEncoding];
    s->dirty_on_cpu = false;
    s->dirty_on_gpu = true;
    return true;
}

/* Sync all dirty GPU GMEM slots back to CPU g->gmem[] before a CPU fallback */
void a6xx_metal_sync_all(MsmA6xxGfx *g)
{
    MsmA6xxMetal *m = g->metal;
    if (!m) {
        return;
    }
    int64_t ts0 = metal_now_ns();
    @autoreleasepool {
        bool need_gmem_copy = false;
        for (int i = 0; i < METAL_MAX_GMEM_SLOTS; i++) {
            if (m->gmem[i].valid &&
                (m->gmem[i].dirty_on_gpu || m->gmem[i].has_clear ||
                 m->gmem[i].has_clear_stencil)) {
                need_gmem_copy = true;
                break;
            }
        }
        if (!need_gmem_copy && !m->cmd_buf && !m->num_wbs) {
            return;
        }
        metal_end_encoder(m);

        /* Materialize any pending clear-only GMEM slots before readback */
        for (int i = 0; i < METAL_MAX_GMEM_SLOTS; i++) {
            MetalGmemSlot *s = &m->gmem[i];
            if (!s->valid || (!s->has_clear && !s->has_clear_stencil)) {
                continue;
            }
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            if (s->is_depth) {
                rpd.depthAttachment.texture = s->tex;
                rpd.depthAttachment.loadAction = s->has_clear ? MTLLoadActionClear : MTLLoadActionLoad;
                rpd.depthAttachment.storeAction = MTLStoreActionStore;
                rpd.depthAttachment.clearDepth = s->clear_depth;
                if (s->pix_fmt == MTLPixelFormatDepth32Float_Stencil8) {
                    rpd.stencilAttachment.texture = s->tex;
                    rpd.stencilAttachment.loadAction = s->has_clear_stencil ? MTLLoadActionClear : MTLLoadActionLoad;
                    rpd.stencilAttachment.storeAction = MTLStoreActionStore;
                    rpd.stencilAttachment.clearStencil = s->clear_stencil;
                }
            } else {
                rpd.colorAttachments[0].texture = s->tex;
                rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                rpd.colorAttachments[0].clearColor = MTLClearColorMake(
                    s->clear_rgba[0], s->clear_rgba[1],
                    s->clear_rgba[2], s->clear_rgba[3]);
            }
            id<MTLRenderCommandEncoder> ce = [metal_get_cmd(m) renderCommandEncoderWithDescriptor:rpd];
            [ce endEncoding];
            s->has_clear = false;
            s->has_clear_stencil = false;
            s->dirty_on_gpu = true;
        }

        /* Encode readbacks of dirty GMEM slots into wb_buf, then flush */
        MetalGmemSync syncs[METAL_MAX_GMEM_SLOTS];
        int nsync = 0;
        for (int i = 0; i < METAL_MAX_GMEM_SLOTS; i++) {
            MetalGmemSlot *s = &m->gmem[i];
            if (!s->valid || !s->dirty_on_gpu) {
                continue;
            }
            uint32_t cpp = a6xx_formats[s->fmt].cpp;
            uint32_t row_bytes = s->bin_w * cpp * s->samples;
            uint32_t total = row_bytes * s->bin_h;
            if (!cpp || (s->is_depth && s->samples > 1) ||
                s->gmem_base + total > A6XX_GMEM_SIZE) {
                s->dirty_on_gpu = false;
                continue;
            }
            uint32_t off = ring_alloc(&m->wb_off, METAL_WB_SIZE, total, 256);
            if (off == UINT32_MAX) {
                a6xx_metal_flush(g);
                off = ring_alloc(&m->wb_off, METAL_WB_SIZE, total, 256);
            }
            struct {
                uint32_t x0, y0, w, h;
                uint32_t cpp, swap, fmt, row_bytes;
                uint32_t samples, mean, tiled_pack, nbx;
                uint32_t shift_x, shift_y, to_srgb, rem_off;
                uint32_t w_blk, rem_row, pad0, pad1;
            } sp = { 0, 0, s->bin_w, s->bin_h, cpp, 0, s->fmt, row_bytes,
                     s->samples, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };

            id<MTLComputeCommandEncoder> cenc = [metal_get_cmd(m) computeCommandEncoder];
            if (s->is_depth && s->fmt == A6XX_FMT_Z24S8) {
                [cenc setComputePipelineState:m->store_z24s8_pso];
                [cenc setTexture:s->tex atIndex:0];
                [cenc setTexture:s->stencil_view atIndex:1];
            } else if (s->samples > 1) {
                [cenc setComputePipelineState:m->readback_msaa_pso];
                [cenc setTexture:s->tex atIndex:0];
            } else {
                [cenc setComputePipelineState:m->store_color_pso];
                [cenc setTexture:s->tex atIndex:0];
            }
            [cenc setBuffer:m->wb_buf offset:off atIndex:0];
            [cenc setBytes:&sp length:sizeof(sp) atIndex:1];
            MTLSize grid = MTLSizeMake(s->bin_w, s->bin_h, 1);
            MTLSize tg = MTLSizeMake(16, 16, 1);
            [cenc dispatchThreads:grid threadsPerThreadgroup:tg];
            [cenc endEncoding];
            syncs[nsync++] = (MetalGmemSync){ s, off, total };
        }

        if (m->cmd_buf) {
            int64_t tw = metal_now_ns();
            [m->cmd_buf commit];
            [m->cmd_buf waitUntilCompleted];
            if (tw) m->ns_flush_wait += (uint64_t)(metal_now_ns() - tw);
            if ([m->cmd_buf status] != MTLCommandBufferStatusCompleted) {
                NSError *err = [m->cmd_buf error];
                MLOG("sync cmd_buf ERROR status=%ld: %s", (long)[m->cmd_buf status],
                     err ? [[err localizedDescription] UTF8String] : "?");
            }
            [m->cmd_buf release];
            m->cmd_buf = nil;
            m->flushes++;
        }
        for (uint32_t i = 0; i < m->num_wbs; i++) {
            metal_apply_writeback(g, m, &m->wbs[i]);
        }
        m->num_wbs = 0;
        for (uint32_t i = 0; i < m->num_ts_writes; i++) {
            a6xx_write32(g, m->ts_writes[i].addr, m->ts_writes[i].val);
        }
        m->num_ts_writes = 0;
        const uint8_t *wbase = (const uint8_t *)[m->wb_buf contents];
        for (int i = 0; i < nsync; i++) {
            MetalGmemSlot *s = syncs[i].slot;
            memcpy(g->gmem + s->gmem_base, wbase + syncs[i].wb_off, syncs[i].bytes);
            s->dirty_on_gpu = false;
        }
        m->data_off = 0;
        m->wb_off = 0;
        m->up_off = 0;
    }
    if (ts0) m->ns_sync_all += (uint64_t)(metal_now_ns() - ts0);
}

static void metal_invalidate_tex_range(MsmA6xxMetal *m, uint64_t start, uint64_t end);

void a6xx_metal_mark_cpu_gmem(MsmA6xxGfx *g, bool is_sysmem, bool is_blit)
{
    MsmA6xxMetal *m = g->metal;
    if (!m) {
        return;
    }
    if (is_sysmem) {
        m->draws_sysmem++;
        /* Sysmem draw writes guest RAM -> invalidate cached textures */
        @autoreleasepool {
            for (int i = 0; i < METAL_MAX_TEXTURES; i++) {
                if (m->tex_cache[i].used) {
                    [m->tex_cache[i].tex release];
                    m->tex_cache[i].tex = nil;
                    m->tex_cache[i].used = false;
                }
            }
        }
        return;
    }
    if (is_blit) {
        m->blits_cpu++;
        uint64_t dst_base = a6xx_reg64(g->regs, 0x8c18); /* RB_A2D_DEST_BASE */
        if (!a6xx_gmem_page(g, dst_base)) {
            /* Blit writes guest RAM -> invalidate overlapping cached textures */
            uint32_t pitch = (g->regs[0x8c1a] & 0xffff) << 6;
            uint32_t br = g->regs[0x8406];
            uint64_t h = extract32(br, 16, 14) + 33;
            uint64_t est_end = dst_base + h * MAX(pitch, 4096u);
            @autoreleasepool {
                metal_invalidate_tex_range(m, dst_base, est_end);
            }
            return;
        }
    }
    for (int i = 0; i < METAL_MAX_GMEM_SLOTS; i++) {
        if (m->gmem[i].valid) {
            m->gmem[i].dirty_on_cpu = true;
            m->gmem[i].dirty_on_gpu = false;
            m->gmem[i].has_clear = false;
            m->gmem[i].has_clear_stencil = false;
        }
    }
}

void a6xx_metal_invalidate_textures(MsmA6xxGfx *g)
{
    MsmA6xxMetal *m = g->metal;
    if (!m) {
        return;
    }
    if (m->cmd_buf) m->fl_inval++;
    a6xx_metal_flush(g);
    m->tex_inval++;
    @autoreleasepool {
        for (int i = 0; i < METAL_MAX_TEXTURES; i++) {
            if (m->tex_cache[i].used) {
                [m->tex_cache[i].tex release];
                m->tex_cache[i].tex = nil;
                m->tex_cache[i].used = false;
            }
        }
    }
}

static void metal_flush_if_overlapping(MsmA6xxGfx *g, uint64_t start, uint64_t end)
{
    MsmA6xxMetal *m = g->metal;
    for (uint32_t i = 0; i < m->num_wbs; i++) {
        if (start < m->wbs[i].addr_end && end > m->wbs[i].addr_start) {
            m->fl_overlap++;
            a6xx_metal_flush(g);
            return;
        }
    }
}

static void metal_invalidate_tex_range(MsmA6xxMetal *m, uint64_t start, uint64_t end)
{
    for (int i = 0; i < METAL_MAX_TEXTURES; i++) {
        if (m->tex_cache[i].used &&
            start < m->tex_cache[i].addr_end && end > m->tex_cache[i].addr_start) {
            [m->tex_cache[i].tex release];
            m->tex_cache[i].tex = nil;
            m->tex_cache[i].used = false;
        }
    }
}

/* ---- GMEM Slot Manager ---- */

static MetalGmemSlot *metal_get_gmem_slot(MsmA6xxMetal *m, uint32_t gmem_base,
                                          uint32_t bin_w, uint32_t bin_h,
                                          uint8_t fmt, uint8_t samples,
                                          bool is_depth)
{
    MTLPixelFormat pf = is_depth ? a6xx_depth_to_mtl(fmt)
                                 : a6xx_fmt_to_mtl_rt(fmt, false);
    if (pf == MTLPixelFormatInvalid || !bin_w || !bin_h ||
        (samples != 1 && samples != 2 && samples != 4)) {
        if (m->log_gmem_fail < 20) {
            m->log_gmem_fail++;
            MLOG("gmem_slot_fail: fmt=0x%02x depth=%d bin=%ux%u samp=%u",
                 fmt, is_depth, bin_w, bin_h, samples);
        }
        return NULL;
    }

    int free_idx = -1;
    for (int i = 0; i < METAL_MAX_GMEM_SLOTS; i++) {
        MetalGmemSlot *s = &m->gmem[i];
        if (s->valid && s->gmem_base == gmem_base && s->bin_w == bin_w &&
            s->bin_h == bin_h && s->fmt == fmt && s->samples == samples &&
            s->is_depth == is_depth) {
            return s;
        }
        if (!s->valid && free_idx < 0) {
            free_idx = i;
        }
    }
    if (free_idx < 0) {
        /* Evict an idle slot */
        for (int i = 0; i < METAL_MAX_GMEM_SLOTS; i++) {
            if (!m->gmem[i].dirty_on_gpu && !m->gmem[i].has_clear) {
                free_idx = i;
                break;
            }
        }
        if (free_idx < 0) {
            if (m->log_gmem_fail < 20) {
                m->log_gmem_fail++;
                MLOG("gmem_slot_fail: ALL %d SLOTS BUSY (fmt=0x%02x base=0x%x bin=%ux%u)",
                     METAL_MAX_GMEM_SLOTS, fmt, gmem_base, bin_w, bin_h);
            }
            return NULL;
        }
        [m->gmem[free_idx].srgb_view release];
        [m->gmem[free_idx].stencil_view release];
        [m->gmem[free_idx].tex release];
        memset(&m->gmem[free_idx], 0, sizeof(m->gmem[free_idx]));
    }

    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pf
                                                                                  width:bin_w
                                                                                 height:bin_h
                                                                              mipmapped:NO];
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    if (!is_depth) {
        td.usage |= MTLTextureUsagePixelFormatView;
    } else if (pf == MTLPixelFormatDepth32Float_Stencil8) {
        td.usage |= MTLTextureUsagePixelFormatView;
    }
    if (samples > 1) {
        td.textureType = MTLTextureType2DMultisample;
        td.sampleCount = samples;
    }
    id<MTLTexture> tex = [m->dev newTextureWithDescriptor:td];
    if (!tex) {
        return NULL;
    }

    MetalGmemSlot *s = &m->gmem[free_idx];
    s->valid = true;
    s->gmem_base = gmem_base;
    s->bin_w = bin_w;
    s->bin_h = bin_h;
    s->fmt = fmt;
    s->samples = samples;
    s->is_depth = is_depth;
    s->pix_fmt = pf;
    s->tex = tex;
    s->srgb_view = nil;
    s->stencil_view = nil;
    if (!is_depth && (fmt == A6XX_FMT_RGBA8 || fmt == A6XX_FMT_RGBX8)) {
        s->srgb_view = [tex newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm_sRGB];
    }
    if (is_depth && pf == MTLPixelFormatDepth32Float_Stencil8) {
        s->stencil_view = [tex newTextureViewWithPixelFormat:MTLPixelFormatX32_Stencil8];
    }
    return s;
}

/* Mark a GMEM slot as the active owner of its physical GMEM byte range */
static void metal_activate_gmem_slot(MsmA6xxMetal *m, MetalGmemSlot *s,
                                     int off_x, int off_y)
{
    uint32_t cpp = a6xx_formats[s->fmt].cpp;
    uint32_t s_start = s->gmem_base;
    uint32_t s_end = s_start + s->bin_w * s->bin_h * MAX(cpp, 1u) * s->samples;
    s->use_seq = ++m->use_seq;
    s->last_off_x = off_x;
    s->last_off_y = off_y;
    s->has_last_off = true;
    for (int i = 0; i < METAL_MAX_GMEM_SLOTS; i++) {
        MetalGmemSlot *o = &m->gmem[i];
        if (!o->valid || o == s) {
            continue;
        }
        uint32_t ocpp = a6xx_formats[o->fmt].cpp;
        uint32_t o_start = o->gmem_base;
        uint32_t o_end = o_start + o->bin_w * o->bin_h * MAX(ocpp, 1u) * o->samples;
        if (s_start < o_end && s_end > o_start) {
            o->dirty_on_gpu = false;
            o->dirty_on_cpu = false;
            o->has_clear = false;
            o->has_clear_stencil = false;
        }
    }
}

/* ---- Sub-tile GPU Clear & Clear Materialization Helpers ---- */

static id<MTLRenderPipelineState> metal_get_clear_pso(MsmA6xxMetal *m,
                                                      MTLPixelFormat pf,
                                                      uint8_t samples,
                                                      bool is_depth)
{
    int free_idx = -1;
    for (int i = 0; i < METAL_MAX_CLEAR_PSOS; i++) {
        MetalClearPso *c = &m->clear_psos[i];
        if (c->used && c->pix_fmt == pf && c->samples == samples &&
            c->is_depth == is_depth) {
            return c->pso;
        }
        if (!c->used && free_idx < 0) {
            free_idx = i;
        }
    }
    if (free_idx < 0) {
        free_idx = 0;
        [m->clear_psos[0].pso release];
    }

    MTLRenderPipelineDescriptor *pd = [[MTLRenderPipelineDescriptor alloc] init];
    pd.vertexFunction = m->clear_vs_func;
    pd.rasterSampleCount = samples;
    if (is_depth) {
        pd.fragmentFunction = nil;
        pd.depthAttachmentPixelFormat = pf;
        if (pf == MTLPixelFormatDepth32Float_Stencil8) {
            pd.stencilAttachmentPixelFormat = pf;
        }
    } else {
        pd.fragmentFunction = m->clear_fs_func;
        pd.colorAttachments[0].pixelFormat = pf;
    }
    NSError *err = nil;
    id<MTLRenderPipelineState> pso = [m->dev newRenderPipelineStateWithDescriptor:pd error:&err];
    [pd release];
    if (!pso) {
        return nil;
    }
    m->clear_psos[free_idx] = (MetalClearPso){
        .used = true, .pix_fmt = pf, .samples = samples,
        .is_depth = is_depth, .pso = pso,
    };
    return pso;
}

static void metal_materialize_clear(MsmA6xxMetal *m, MetalGmemSlot *slot)
{
    if (!slot->has_clear && !slot->has_clear_stencil) {
        return;
    }
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    if (slot->is_depth) {
        rpd.depthAttachment.texture = slot->tex;
        rpd.depthAttachment.loadAction = slot->has_clear ? MTLLoadActionClear : MTLLoadActionLoad;
        rpd.depthAttachment.storeAction = MTLStoreActionStore;
        rpd.depthAttachment.clearDepth = slot->clear_depth;
        if (slot->pix_fmt == MTLPixelFormatDepth32Float_Stencil8) {
            rpd.stencilAttachment.texture = slot->tex;
            rpd.stencilAttachment.loadAction = slot->has_clear_stencil ? MTLLoadActionClear : MTLLoadActionLoad;
            rpd.stencilAttachment.storeAction = MTLStoreActionStore;
            rpd.stencilAttachment.clearStencil = slot->clear_stencil;
        }
    } else {
        rpd.colorAttachments[0].texture = slot->tex;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(
            slot->clear_rgba[0], slot->clear_rgba[1],
            slot->clear_rgba[2], slot->clear_rgba[3]);
    }
    id<MTLRenderCommandEncoder> ce = [metal_get_cmd(m) renderCommandEncoderWithDescriptor:rpd];
    [ce endEncoding];
    slot->has_clear = false;
    slot->has_clear_stencil = false;
    slot->dirty_on_gpu = true;
}

/* Clear a scissored sub-rectangle of an already-dirty GMEM slot on Metal */
static bool metal_clear_subrect(MsmA6xxMetal *m, MetalGmemSlot *slot,
                                uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh,
                                const float rgba[4], float depth_val,
                                uint32_t stencil_val, bool clr_d, bool clr_s)
{
    id<MTLRenderPipelineState> pso = metal_get_clear_pso(m, slot->pix_fmt,
                                                         slot->samples,
                                                         slot->is_depth);
    if (!pso) {
        return false;
    }
    metal_materialize_clear(m, slot);

    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    if (slot->is_depth) {
        rpd.depthAttachment.texture = slot->tex;
        rpd.depthAttachment.loadAction = MTLLoadActionLoad;
        rpd.depthAttachment.storeAction = MTLStoreActionStore;
        if (slot->pix_fmt == MTLPixelFormatDepth32Float_Stencil8) {
            rpd.stencilAttachment.texture = slot->tex;
            rpd.stencilAttachment.loadAction = MTLLoadActionLoad;
            rpd.stencilAttachment.storeAction = MTLStoreActionStore;
        }
    } else {
        rpd.colorAttachments[0].texture = slot->tex;
        rpd.colorAttachments[0].loadAction = MTLLoadActionLoad;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    }
    id<MTLRenderCommandEncoder> ce = [metal_get_cmd(m) renderCommandEncoderWithDescriptor:rpd];
    [ce setRenderPipelineState:pso];
    MTLViewport vp = { 0.0, 0.0, (double)slot->bin_w, (double)slot->bin_h, 0.0, 1.0 };
    [ce setViewport:vp];
    MTLScissorRect sc = { sx, sy, sw, sh };
    [ce setScissorRect:sc];
    float z = slot->is_depth ? depth_val : 0.0f;
    [ce setVertexBytes:&z length:sizeof(z) atIndex:0];
    if (slot->is_depth) {
        MTLDepthStencilDescriptor *dd = [[MTLDepthStencilDescriptor alloc] init];
        dd.depthCompareFunction = MTLCompareFunctionAlways;
        dd.depthWriteEnabled = clr_d ? YES : NO;
        if (clr_s && slot->pix_fmt == MTLPixelFormatDepth32Float_Stencil8) {
            MTLStencilDescriptor *sd = [[MTLStencilDescriptor alloc] init];
            sd.stencilCompareFunction = MTLCompareFunctionAlways;
            sd.depthStencilPassOperation = MTLStencilOperationReplace;
            sd.readMask = 0xff;
            sd.writeMask = 0xff;
            dd.frontFaceStencil = sd;
            dd.backFaceStencil = sd;
            [sd release];
        }
        id<MTLDepthStencilState> ds = [m->dev newDepthStencilStateWithDescriptor:dd];
        [dd release];
        [ce setDepthStencilState:ds];
        if (clr_s) {
            [ce setStencilReferenceValue:stencil_val];
        }
        [ce drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [ce endEncoding];
        [ds release];
    } else {
        float c4[4] = { rgba[0], rgba[1], rgba[2], rgba[3] };
        if (slot->fmt == A6XX_FMT_A8) {
            c4[0] = rgba[3]; c4[1] = 0.0f; c4[2] = 0.0f; c4[3] = 1.0f;
        }
        [ce setFragmentBytes:c4 length:sizeof(c4) atIndex:0];
        [ce drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [ce endEncoding];
    }
    slot->dirty_on_gpu = true;
    return true;
}

/* ---- RESOLVE (CLEAR / LOAD / STORE / STORE_AND_CLEAR) ---- */

bool a6xx_metal_resolve(MsmA6xxGfx *g)
{
    MsmA6xxMetal *m = g->metal;
    if (!m) {
        return false;
    }
    @autoreleasepool {
        uint32_t op = g->regs[RB_RESOLVE_OPERATION];
        uint32_t info = g->regs[RB_RESOLVE_INFO];
        uint32_t tl = g->regs[RB_RESOLVE_TL], br = g->regs[RB_RESOLVE_BR];
        uint32_t offset = g->regs[RB_RESOLVE_WINDOW_OFFSET];
        uint32_t bin = g->regs[RB_RESOLVE_BIN];
        unsigned type = RESOLVE_TYPE(op);
        unsigned bin_w = BIN_WIDTH(bin), bin_h = BIN_HEIGHT(bin);
        int off_x = extract32(offset, 0, 14), off_y = extract32(offset, 16, 14);
        int x0 = MAX((int)extract32(tl, 0, 14), off_x);
        int y0 = MAX((int)extract32(tl, 16, 14), off_y);
        int x1 = MIN((int)extract32(br, 0, 14) + 1, off_x + (int)bin_w);
        int y1 = MIN((int)extract32(br, 16, 14) + 1, off_y + (int)bin_h);
        uint32_t gmem_base = g->regs[RB_RESOLVE_GMEM_BASE];
        uint8_t samples = MSAA_SAMPLES(g->regs[RB_RESOLVE_GMEM_INFO] >> 3);
        uint8_t fmt = extract32(info, 7, 8);
        uint8_t swap = extract32(info, 5, 2);
        bool tiled = extract32(info, 0, 2) != 0;
        bool is_depth = (fmt == A6XX_FMT_Z24S8 || fmt == A6XX_FMT_R16);

        if (x0 >= x1 || y0 >= y1) {
            m->resolves_gpu++;
            return true;
        }
        /* Check clear mask for CLEAR / STORE_AND_CLEAR */
        unsigned cmask = RESOLVE_CLEAR_MASK(op);
        if (type == RESOLVE_CLEAR && cmask == 0) {
            m->resolves_gpu++;
            return true;
        }
        if ((type == RESOLVE_CLEAR || type == RESOLVE_STORE_AND_CLEAR) &&
            is_depth && fmt == A6XX_FMT_Z24S8) {
            /* Z24S8 clear mask: bit 0 = depth, bit 1 = stencil (0xf = both) */
            if (cmask != 0xf && (cmask & ~3u) != 0) {
                m->res_fb_cmask++;
                m->resolves_cpu++;
                return false;
            }
        } else if ((type == RESOLVE_CLEAR || type == RESOLVE_STORE_AND_CLEAR) &&
                   cmask != 0xf) {
            unsigned comps = a6xx_formats[fmt].comps;
            unsigned all_mask = (fmt == A6XX_FMT_A8) ? 8u :
                                (fmt == A6XX_FMT_RGBX8) ? 7u :
                                (comps ? ((1u << comps) - 1u) : 0xfu);
            if ((cmask & all_mask) != all_mask) {
                m->res_fb_cmask++;
                m->resolves_cpu++;
                return false;
            }
        }
        if (type == RESOLVE_LOAD) {
            /* LOAD from guest RAM -> GMEM: handle any 1x color format with direct Metal RT */
            if (is_depth || samples > 1 || fmt == A6XX_FMT_565 ||
                a6xx_fmt_to_mtl_rt(fmt, false) == MTLPixelFormatInvalid) {
                if (m->log_res_load_cnt < 15) {
                    m->log_res_load_cnt++;
                    MLOG("res_load_fb#%u: fmt=0x%02x depth=%d samp=%u %dx%d",
                         m->log_res_load_cnt, fmt, is_depth, samples, x1 - x0, y1 - y0);
                }
                m->res_fb_load++;
                m->resolves_cpu++;
                return false;
            }
        }
        if ((type == RESOLVE_STORE || type == RESOLVE_STORE_AND_CLEAR) &&
            is_depth && fmt != A6XX_FMT_Z24S8) {
            m->res_fb_depth++;
            m->resolves_cpu++;
            return false;
        }

        MetalGmemSlot *slot = metal_get_gmem_slot(m, gmem_base, bin_w, bin_h,
                                                  fmt, samples, is_depth);
        if (!slot) {
            m->res_fb_slot++;
            m->resolves_cpu++;
            return false;
        }

        /* Close any open render pass before resolving */
        metal_end_encoder(m);

        uint8_t color_bytes[16];
        for (int i = 0; i < 4; i++) {
            stl_le_p(color_bytes + i * 4, g->regs[RB_RESOLVE_CLEAR_COLOR + i]);
        }

        if (type == RESOLVE_CLEAR) {
            bool is_new_tile = !slot->has_last_off ||
                               slot->last_off_x != off_x || slot->last_off_y != off_y;
            bool is_subrect = (x0 != off_x || y0 != off_y ||
                               x1 != off_x + (int)bin_w || y1 != off_y + (int)bin_h);
            bool clr_d = (cmask == 0xf) || (cmask & 1u);
            bool clr_s = (cmask == 0xf) || (cmask & 2u);
            float cf[4] = { 0 };
            float dval = 0.0f;
            uint32_t sval = 0;

            if (is_depth && fmt == A6XX_FMT_Z24S8) {
                uint32_t v = ldl_le_p(color_bytes);
                dval = (float)((double)(v & 0xffffffu) / 16777215.0);
                sval = (v >> 24) & 0xffu;
            } else if (is_depth && fmt == A6XX_FMT_R16) {
                dval = (float)((double)lduw_le_p(color_bytes) / 65535.0);
            } else {
                A6xxSurface gs = { .fmt = fmt, .cpp = a6xx_formats[fmt].cpp };
                a6xx_unpack(&gs, color_bytes, false, cf);
            }

            if (is_subrect && !is_new_tile) {
                if (slot->dirty_on_cpu) {
                    m->res_fb_subclear++;
                    m->resolves_cpu++;
                    return false;
                }
                if (slot->dirty_on_gpu || slot->has_clear || slot->has_clear_stencil) {
                    if (!metal_clear_subrect(m, slot,
                                             (uint32_t)(x0 - off_x),
                                             (uint32_t)(y0 - off_y),
                                             (uint32_t)(x1 - x0),
                                             (uint32_t)(y1 - y0),
                                             cf, dval, sval,
                                             is_depth ? (fmt == A6XX_FMT_Z24S8 ? clr_d : true) : false,
                                             is_depth && fmt == A6XX_FMT_Z24S8 ? clr_s : false)) {
                        m->res_fb_subclear++;
                        m->resolves_cpu++;
                        return false;
                    }
                    metal_activate_gmem_slot(m, slot, off_x, off_y);
                    m->resolves_gpu++;
                    return true;
                }
            }

            /* Whole-tile clear (or brand-new tile where prior pixels are dead) */
            if (is_depth && fmt == A6XX_FMT_Z24S8) {
                if (is_new_tile) {
                    slot->dirty_on_gpu = false;
                    slot->dirty_on_cpu = false;
                    slot->has_clear = false;
                    slot->has_clear_stencil = false;
                }
                if (clr_d) {
                    slot->clear_depth = dval;
                    slot->has_clear = true;
                }
                if (clr_s) {
                    slot->clear_stencil = sval;
                    slot->has_clear_stencil = true;
                }
                if (clr_d && clr_s) {
                    slot->dirty_on_gpu = false;
                    slot->dirty_on_cpu = false;
                }
            } else if (is_depth && fmt == A6XX_FMT_R16) {
                slot->clear_depth = dval;
                slot->has_clear = true;
                slot->dirty_on_gpu = false;
                slot->dirty_on_cpu = false;
            } else {
                for (int c = 0; c < 4; c++) {
                    slot->clear_rgba[c] = cf[c];
                }
                slot->has_clear = true;
                slot->dirty_on_gpu = false;
                slot->dirty_on_cpu = false;
            }
            metal_activate_gmem_slot(m, slot, off_x, off_y);
            m->resolves_gpu++;
            return true;
        }

        A6xxSurface mem = {
            .base = a6xx_reg64(g->regs, RB_RESOLVE_BASE),
            .pitch = g->regs[RB_RESOLVE_PITCH] << 6,
            .fmt = fmt,
            .swap = swap,
            .tiled = tiled,
        };
        a6xx_surface_init(&mem);
        if (!mem.cpp) {
            m->res_fb_slot++;
            m->resolves_cpu++;
            return false;
        }
        uint64_t mem_end = mem.base +
            (uint64_t)(mem.tiled ? ROUND_UP(y1, mem.cpp == 1 ? 32 : 16) : y1) * mem.pitch;

        if (type == RESOLVE_LOAD) {
            metal_flush_if_overlapping(g, mem.base, mem_end);
            uint32_t w = x1 - x0, h = y1 - y0;
            uint32_t row_bytes = ROUND_UP(w * mem.cpp, 16);
            uint32_t up_bytes = row_bytes * h;
            uint32_t up_off = ring_alloc(&m->up_off, METAL_UPLOAD_SIZE, up_bytes, 256);
            if (up_off == UINT32_MAX) {
                a6xx_metal_flush(g);
                up_off = ring_alloc(&m->up_off, METAL_UPLOAD_SIZE, up_bytes, 256);
                if (up_off == UINT32_MAX) {
                    m->res_fb_ring++;
                    m->resolves_cpu++;
                    return false;
                }
            }
            uint8_t *dst = (uint8_t *)[m->up_buf contents] + up_off;
            const uint8_t *ord = a6xx_swap_order[swap];
            for (uint32_t r = 0; r < h; r++) {
                uint8_t *drow = dst + (size_t)r * row_bytes;
                for (uint32_t c = 0; c < w; c++) {
                    uint64_t addr = mem.base + a6xx_offset(&mem, x0 + c, y0 + r);
                    uint8_t px[4];
                    if (likely(addr % A6XX_PAGE_SIZE + mem.cpp <= A6XX_PAGE_SIZE)) {
                        memcpy(px, a6xx_host(g, addr, false), mem.cpp);
                    } else {
                        a6xx_read_bytes(g, addr, px, mem.cpp);
                    }
                    if (swap && mem.cpp == 4) {
                        uint8_t *dp = drow + c * 4;
                        dp[ord[0]] = px[0]; dp[ord[1]] = px[1];
                        dp[ord[2]] = px[2]; dp[ord[3]] = px[3];
                    } else {
                        memcpy(drow + c * mem.cpp, px, mem.cpp);
                    }
                }
            }
            id<MTLBlitCommandEncoder> blit = [metal_get_cmd(m) blitCommandEncoder];
            [blit copyFromBuffer:m->up_buf
                    sourceOffset:up_off
               sourceBytesPerRow:row_bytes
             sourceBytesPerImage:up_bytes
                      sourceSize:MTLSizeMake(w, h, 1)
                       toTexture:slot->tex
                destinationSlice:0
                destinationLevel:0
               destinationOrigin:MTLOriginMake(x0 - off_x, y0 - off_y, 0)];
            [blit endEncoding];
            slot->has_clear = false;
            slot->has_clear_stencil = false;
            slot->dirty_on_cpu = false;
            slot->dirty_on_gpu = true;
            metal_activate_gmem_slot(m, slot, off_x, off_y);
            m->resolves_gpu++;
            return true;
        }

        /* RESOLVE_STORE / RESOLVE_STORE_AND_CLEAR */
        if (slot->dirty_on_cpu) {
            /* CPU has latest tile data in g->gmem[] -> let CPU resolve directly */
            m->res_fb_dirty_cpu++;
            m->resolves_cpu++;
            return false;
        }
        if (!slot->dirty_on_gpu && !slot->has_clear && !slot->has_clear_stencil) {
            /* GMEM wasn't touched on GPU -> let CPU resolve copy from g->gmem[] */
            m->res_fb_clean++;
            m->resolves_cpu++;
            return false;
        }
        /* Materialize pending clear-only slot (e.g. clear then immediate store) */
        if ((slot->has_clear || slot->has_clear_stencil) && !slot->dirty_on_gpu) {
            metal_materialize_clear(m, slot);
        }

        uint32_t w = x1 - x0, h = y1 - y0;
        uint32_t sx = mem.tiles.shift_x, sy = mem.tiles.shift_y;
        uint32_t bw = 1u << sx, bh = 1u << sy;
        bool tiled_packed = mem.tiled &&
                            (mem.cpp == 1 || mem.cpp == 2 || mem.cpp == 4 ||
                             mem.cpp == 8 || mem.cpp == 16) &&
                            ((x0 & (bw - 1)) == 0) && ((y0 & (bh - 1)) == 0) &&
                            ((y1 & (bh - 1)) == 0) && (w >= bw);
        uint32_t nbx = tiled_packed ? (w >> sx) : 0;
        uint32_t w_blk = nbx << sx;
        uint32_t rem_off = tiled_packed ? (nbx * (h >> sy) * 256u) : 0;
        uint32_t rem_row = (tiled_packed && w > w_blk) ? ROUND_UP((w - w_blk) * mem.cpp, 16) : 0;
        uint32_t row_bytes = ROUND_UP(w * mem.cpp, 16);
        uint32_t wb_bytes = tiled_packed ? (rem_off + rem_row * h) : (row_bytes * h);
        if (m->num_wbs >= METAL_MAX_WRITEBACKS) {
            a6xx_metal_flush(g);
        }
        uint32_t wb_off = ring_alloc(&m->wb_off, METAL_WB_SIZE, wb_bytes, 256);
        if (wb_off == UINT32_MAX) {
            a6xx_metal_flush(g);
            wb_off = ring_alloc(&m->wb_off, METAL_WB_SIZE, wb_bytes, 256);
            if (wb_off == UINT32_MAX) {
                m->res_fb_ring++;
                m->resolves_cpu++;
                return false;
            }
        }

        bool mean = (samples > 1) && !(op & RESOLVE_SAMPLE_0) && !is_depth;
        struct {
            uint32_t x0, y0, w, h;
            uint32_t cpp, swap, fmt, row_bytes;
            uint32_t samples, mean, tiled_pack, nbx;
            uint32_t shift_x, shift_y, to_srgb, rem_off;
            uint32_t w_blk, rem_row, pad0, pad1;
        } sp = {
            (uint32_t)(x0 - off_x), (uint32_t)(y0 - off_y), w, h,
            mem.cpp, swap, fmt, row_bytes, samples, mean ? 1u : 0u,
            tiled_packed ? 1u : 0u, nbx, sx, sy, 0, rem_off,
            w_blk, rem_row, 0, 0
        };

        id<MTLComputeCommandEncoder> cenc = [metal_get_cmd(m) computeCommandEncoder];
        if (is_depth && fmt == A6XX_FMT_Z24S8) {
            [cenc setComputePipelineState:m->store_z24s8_pso];
            [cenc setTexture:slot->tex atIndex:0];
            [cenc setTexture:slot->stencil_view atIndex:1];
        } else if (samples > 1) {
            [cenc setComputePipelineState:m->store_msaa_pso];
            [cenc setTexture:slot->tex atIndex:0];
        } else {
            [cenc setComputePipelineState:m->store_color_pso];
            [cenc setTexture:slot->tex atIndex:0];
        }
        [cenc setBuffer:m->wb_buf offset:wb_off atIndex:0];
        [cenc setBytes:&sp length:sizeof(sp) atIndex:1];
        [cenc dispatchThreads:MTLSizeMake(w, h, 1)
        threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
        [cenc endEncoding];

        metal_invalidate_tex_range(m, mem.base, mem_end);
        m->wbs[m->num_wbs++] = (MetalWriteback){
            .mem = mem, .x0 = x0, .y0 = y0, .x1 = x1, .y1 = y1,
            .wb_off = wb_off, .row_bytes = row_bytes,
            .tiled_packed = tiled_packed,
            .w_blk = w_blk, .rem_off = rem_off, .rem_row = rem_row,
            .addr_start = mem.base, .addr_end = mem_end,
        };

        if (type == RESOLVE_STORE_AND_CLEAR) {
            if (is_depth && fmt == A6XX_FMT_Z24S8) {
                uint32_t v = ldl_le_p(color_bytes);
                bool clr_d = (cmask == 0xf) || (cmask & 1u);
                bool clr_s = (cmask == 0xf) || (cmask & 2u);
                if (clr_d) {
                    slot->clear_depth = (double)(v & 0xffffffu) / 16777215.0;
                    slot->has_clear = true;
                }
                if (clr_s) {
                    slot->clear_stencil = (v >> 24) & 0xffu;
                    slot->has_clear_stencil = true;
                }
                if (clr_d && clr_s) {
                    slot->dirty_on_gpu = false;
                }
            } else {
                A6xxSurface gs = { .fmt = fmt, .cpp = a6xx_formats[fmt].cpp };
                float cf[4] = { 0 };
                a6xx_unpack(&gs, color_bytes, false, cf);
                for (int c = 0; c < 4; c++) {
                    slot->clear_rgba[c] = cf[c];
                }
                slot->has_clear = true;
                slot->dirty_on_gpu = false;
            }
        }
        m->resolves_gpu++;
        return true;
    }
}

/* ---- CP_BLIT (A2D GMEM -> RAM tile store & MSAA resolve) ---- */

bool a6xx_metal_blit(MsmA6xxGfx *g)
{
    MsmA6xxMetal *m = g->metal;
    if (!m) {
        return false;
    }
    uint32_t cntl = g->regs[GRAS_A2D_BLT_CNTL];
    if ((cntl & A2D_SOLID_COLOR) || A2D_ROTATE(cntl) != 0 || A2D_MASK(cntl) != 0xf) {
        return false;
    }
    uint64_t from_base = a6xx_reg64(g->regs, TPL1_A2D_SRC_BASE);
    uint64_t to_base = a6xx_reg64(g->regs, RB_A2D_DEST_BASE);
    if (!a6xx_gmem_page(g, from_base) || a6xx_gmem_page(g, to_base)) {
        return false;
    }

    uint32_t from_info = g->regs[TPL1_A2D_SRC_INFO];
    uint32_t to_info = g->regs[RB_A2D_DEST_INFO];
    uint8_t from_fmt = extract32(from_info, 0, 8);
    uint8_t to_fmt = extract32(to_info, 0, 8);
    bool fmt_compat = (from_fmt == to_fmt) ||
                      ((from_fmt == A6XX_FMT_RGBA8 || from_fmt == A6XX_FMT_RGBX8) &&
                       (to_fmt == A6XX_FMT_RGBA8 || to_fmt == A6XX_FMT_RGBX8));
    if (!fmt_compat) {
        return false;
    }
    bool is_depth = (to_fmt == A6XX_FMT_Z24S8);
    if (!is_depth && a6xx_fmt_to_mtl_rt(to_fmt, false) == MTLPixelFormatInvalid) {
        return false;
    }

    uint32_t tl = g->regs[GRAS_A2D_DEST_TL];
    uint32_t br = g->regs[GRAS_A2D_DEST_BR];
    int dx0 = extract32(tl, 0, 14), dy0 = extract32(tl, 16, 14);
    int dx1 = extract32(br, 0, 14) + 1, dy1 = extract32(br, 16, 14) + 1;
    if (dx0 >= dx1 || dy0 >= dy1) {
        m->blits_gpu++;
        return true;
    }
    float sx0 = (int32_t)g->regs[GRAS_A2D_SRC_XMIN] / 256.0f;
    float sx1 = (int32_t)g->regs[GRAS_A2D_SRC_XMAX] / 256.0f + 1.0f;
    float sy0 = (int32_t)g->regs[GRAS_A2D_SRC_YMIN] / 256.0f;
    float sy1 = (int32_t)g->regs[GRAS_A2D_SRC_YMAX] / 256.0f + 1.0f;
    float scale_x = (sx1 - sx0) / (float)(dx1 - dx0);
    float scale_y = (sy1 - sy0) / (float)(dy1 - dy0);
    if (scale_x != 1.0f || scale_y != 1.0f) {
        return false;
    }

    int x0 = dx0, y0 = dy0, x1 = dx1, y1 = dy1;
    if (cntl & A2D_SCISSOR) {
        uint32_t stl = g->regs[GRAS_A2D_SCISSOR_TL];
        uint32_t sbr = g->regs[GRAS_A2D_SCISSOR_BR];
        x0 = MAX(x0, (int)extract32(stl, 0, 14));
        y0 = MAX(y0, (int)extract32(stl, 16, 14));
        x1 = MIN(x1, (int)extract32(sbr, 0, 14) + 1);
        y1 = MIN(y1, (int)extract32(sbr, 16, 14) + 1);
    }
    if (x0 >= x1 || y0 >= y1) {
        m->blits_gpu++;
        return true;
    }

    bool integer = A2D_IFMT(cntl) >= IFMT_INTEGER;
    bool from_srgb = extract32(from_info, 13, 1) != 0;
    bool to_srgb = extract32(to_info, 13, 1) != 0;
    uint8_t from_samples = A2D_SAMPLES(from_info);
    uint8_t to_swap = extract32(to_info, 10, 2);
    bool to_tiled = extract32(to_info, 8, 2) != 0;
    unsigned kind = a6xx_formats[to_fmt].kind;
    bool mean = (from_samples > 1) && !integer && (from_info & A2D_SRC_AVERAGE) &&
                !is_depth && kind != A6XX_UINT && kind != A6XX_SINT;
    if (from_srgb != to_srgb) {
        return false;
    }

    A6xxSurface to = {
        .base = to_base,
        .pitch = (g->regs[RB_A2D_DEST_PITCH] & 0xffff) << 6,
        .fmt = to_fmt,
        .tiled = to_tiled,
        .swap = to_swap,
        .srgb = to_srgb,
    };
    a6xx_surface_init(&to);
    if (!to.cpp) {
        return false;
    }

    uint32_t from_pitch = extract32(g->regs[TPL1_A2D_SRC_PITCH], 9, 15) << 6;
    uint32_t expected_bin_w = from_pitch / (to.cpp * from_samples);
    uint32_t gmem_base = (uint32_t)(from_base - a6xx_reg64(g->regs, UCHE_GMEM_RANGE_MIN));

    bool is_tile_drawn = (extract32(from_info, 8, 2) == TILE_DRAWN);
    int left = 0, top = 0;
    if (is_tile_drawn) {
        uint32_t offset = g->regs[SP_WINDOW_OFFSET];
        left = extract32(offset, 0, 14);
        top = extract32(offset, 16, 14);
    }
    uint32_t sz = g->regs[TPL1_A2D_SRC_SIZE];
    int src_w = MAX((int)extract32(sz, 0, 15), 1);
    int src_h = MAX((int)extract32(sz, 15, 15), 1);
    int u0 = (int)floorf(sx0 + (x0 + 0.5f - dx0));
    int v0 = (int)floorf(sy0 + (y0 + 0.5f - dy0));
    int u1 = u0 + (x1 - x0);
    int v1 = v0 + (y1 - y0);
    int src_x0 = u0 - left;
    int src_y0 = v0 - top;
    uint32_t w = (uint32_t)(x1 - x0);
    uint32_t h = (uint32_t)(y1 - y0);
    if (u0 < 0 || v0 < 0 || u1 > src_w || v1 > src_h ||
        src_x0 < 0 || src_y0 < 0) {
        return false;
    }

    /* Pick the MOST RECENTLY ACTIVATED matching GMEM slot */
    MetalGmemSlot *slot = NULL;
    for (int i = 0; i < METAL_MAX_GMEM_SLOTS; i++) {
        MetalGmemSlot *s = &m->gmem[i];
        if (!s->valid || s->gmem_base != gmem_base || s->samples != from_samples ||
            s->is_depth != is_depth || s->bin_w != expected_bin_w) {
            continue;
        }
        if (!(s->fmt == from_fmt ||
              ((s->fmt == A6XX_FMT_RGBA8 || s->fmt == A6XX_FMT_RGBX8) &&
               (from_fmt == A6XX_FMT_RGBA8 || from_fmt == A6XX_FMT_RGBX8)))) {
            continue;
        }
        if (src_x0 + (int)w > (int)s->bin_w || src_y0 + (int)h > (int)s->bin_h) {
            continue;
        }
        if (!s->dirty_on_gpu && !s->has_clear && !s->has_clear_stencil && !s->dirty_on_cpu) {
            continue;
        }
        if (!slot || s->use_seq > slot->use_seq) {
            slot = s;
        }
    }
    if (!slot || slot->dirty_on_cpu ||
        (!slot->dirty_on_gpu && !slot->has_clear && !slot->has_clear_stencil)) {
        return false;
    }
    if (is_tile_drawn && (!slot->has_last_off ||
                          slot->last_off_x != left || slot->last_off_y != top)) {
        return false;
    }
    if (is_depth && from_samples > 1) {
        return false;
    }

    @autoreleasepool {
        metal_end_encoder(m);
        if ((slot->has_clear || slot->has_clear_stencil) && !slot->dirty_on_gpu) {
            metal_materialize_clear(m, slot);
        }

        uint32_t sx = to.tiles.shift_x, sy = to.tiles.shift_y;
        uint32_t bw = 1u << sx, bh = 1u << sy;
        bool tiled_packed = to.tiled &&
                            (to.cpp == 1 || to.cpp == 2 || to.cpp == 4 ||
                             to.cpp == 8 || to.cpp == 16) &&
                            ((x0 & (bw - 1)) == 0) && ((y0 & (bh - 1)) == 0) &&
                            ((y1 & (bh - 1)) == 0) && (w >= bw);
        uint32_t nbx = tiled_packed ? (w >> sx) : 0;
        uint32_t w_blk = nbx << sx;
        uint32_t rem_off = tiled_packed ? (nbx * (h >> sy) * 256u) : 0;
        uint32_t rem_row = (tiled_packed && w > w_blk) ? ROUND_UP((w - w_blk) * to.cpp, 16) : 0;
        uint32_t row_bytes = ROUND_UP(w * to.cpp, 16);
        uint32_t wb_bytes = tiled_packed ? (rem_off + rem_row * h) : (row_bytes * h);

        if (m->num_wbs >= METAL_MAX_WRITEBACKS) {
            a6xx_metal_flush(g);
        }
        uint32_t wb_off = ring_alloc(&m->wb_off, METAL_WB_SIZE, wb_bytes, 256);
        if (wb_off == UINT32_MAX) {
            a6xx_metal_flush(g);
            wb_off = ring_alloc(&m->wb_off, METAL_WB_SIZE, wb_bytes, 256);
            if (wb_off == UINT32_MAX) {
                return false;
            }
        }

        bool use_srgb_avg = mean && from_srgb && slot->srgb_view != nil;
        struct {
            uint32_t x0, y0, w, h;
            uint32_t cpp, swap, fmt, row_bytes;
            uint32_t samples, mean, tiled_pack, nbx;
            uint32_t shift_x, shift_y, to_srgb, rem_off;
            uint32_t w_blk, rem_row, pad0, pad1;
        } sp = {
            (uint32_t)src_x0, (uint32_t)src_y0, w, h,
            to.cpp, to_swap, to_fmt, row_bytes,
            from_samples, mean ? 1u : 0u,
            tiled_packed ? 1u : 0u, nbx, sx, sy,
            use_srgb_avg ? 1u : 0u, rem_off,
            w_blk, rem_row, 0, 0
        };

        id<MTLComputeCommandEncoder> cenc = [metal_get_cmd(m) computeCommandEncoder];
        if (is_depth) {
            [cenc setComputePipelineState:m->store_z24s8_pso];
            [cenc setTexture:slot->tex atIndex:0];
            [cenc setTexture:slot->stencil_view atIndex:1];
        } else if (from_samples > 1) {
            [cenc setComputePipelineState:m->store_msaa_pso];
            [cenc setTexture:(use_srgb_avg ? slot->srgb_view : slot->tex) atIndex:0];
        } else {
            [cenc setComputePipelineState:m->store_color_pso];
            [cenc setTexture:slot->tex atIndex:0];
        }
        [cenc setBuffer:m->wb_buf offset:wb_off atIndex:0];
        [cenc setBytes:&sp length:sizeof(sp) atIndex:1];
        [cenc dispatchThreads:MTLSizeMake(w, h, 1)
        threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
        [cenc endEncoding];

        uint64_t to_end = to.base +
            (uint64_t)(to.tiled ? ROUND_UP(y1, to.cpp == 1 ? 32 : 16) : y1) * to.pitch;
        metal_invalidate_tex_range(m, to.base, to_end);
        m->wbs[m->num_wbs++] = (MetalWriteback){
            .mem = to, .x0 = x0, .y0 = y0, .x1 = x1, .y1 = y1,
            .wb_off = wb_off, .row_bytes = row_bytes,
            .tiled_packed = tiled_packed,
            .w_blk = w_blk, .rem_off = rem_off, .rem_row = rem_row,
            .addr_start = to.base, .addr_end = to_end,
        };
        m->blits_gpu++;
        return true;
    }
}

/* ---- Texture & Sampler Upload/Caching ---- */

static id<MTLSamplerState> metal_get_sampler(MsmA6xxGfx *g, MsmA6xxMetal *m,
                                             const uint32_t words[A6XX_SAMP_WORDS])
{
    int free_idx = -1;
    for (int i = 0; i < METAL_MAX_SAMPLERS; i++) {
        if (m->samp_cache[i].used &&
            memcmp(m->samp_cache[i].words, words, sizeof(m->samp_cache[i].words)) == 0) {
            return m->samp_cache[i].samp;
        }
        if (!m->samp_cache[i].used && free_idx < 0) {
            free_idx = i;
        }
    }
    if (free_idx < 0) {
        free_idx = 0;
        [m->samp_cache[0].samp release];
    }

    MTLSamplerDescriptor *sd = [[MTLSamplerDescriptor alloc] init];
    bool mip_lin = extract32(words[0], 0, 1);
    bool mag_lin = extract32(words[0], 1, 2) != 0;
    bool min_lin = extract32(words[0], 3, 2) != 0;
    sd.magFilter = mag_lin ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    sd.minFilter = min_lin ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    sd.mipFilter = mip_lin ? MTLSamplerMipFilterLinear : MTLSamplerMipFilterNearest;
    sd.sAddressMode = a6xx_wrap_to_mtl(extract32(words[0], 5, 3));
    sd.tAddressMode = a6xx_wrap_to_mtl(extract32(words[0], 8, 3));
    sd.rAddressMode = a6xx_wrap_to_mtl(extract32(words[0], 11, 3));
    sd.normalizedCoordinates = !extract32(words[1], 5, 1);
    if (sd.normalizedCoordinates) {
        sd.lodMinClamp = extract32(words[1], 20, 12) / 256.0f;
        sd.lodMaxClamp = MAX(extract32(words[1], 8, 12) / 256.0f, sd.lodMinClamp);
    }
    if (sd.sAddressMode == MTLSamplerAddressModeClampToBorderColor ||
        sd.tAddressMode == MTLSamplerAddressModeClampToBorderColor) {
        unsigned col = (words[2] & BIT(4)) ? extract32(words[2], 2, 2) : 0;
        sd.borderColor = col == 0 ? MTLSamplerBorderColorTransparentBlack :
                         col == 1 ? MTLSamplerBorderColorOpaqueBlack :
                                    MTLSamplerBorderColorOpaqueWhite;
    }
    id<MTLSamplerState> st = [m->dev newSamplerStateWithDescriptor:sd];
    [sd release];

    m->samp_cache[free_idx].used = true;
    memcpy(m->samp_cache[free_idx].words, words, sizeof(m->samp_cache[free_idx].words));
    m->samp_cache[free_idx].samp = st;
    return st;
}

static id<MTLTexture> metal_get_texture(MsmA6xxGfx *g, MsmA6xxMetal *m,
                                        const uint32_t c[A6XX_TEX_WORDS])
{
    uint32_t base_h = ((c[4] / 4096u) ^ (c[1] * 2654435761u) ^ (c[0] >> 16)) % METAL_MAX_TEXTURES;
    MetalTexEntry *e = NULL;
    for (uint32_t step = 0; step < 4; step++) {
        MetalTexEntry *cand = &m->tex_cache[(base_h + step) % METAL_MAX_TEXTURES];
        if (cand->used && memcmp(cand->desc, c, sizeof(cand->desc)) == 0) {
            m->tex_hits++;
            return [[cand->tex retain] autorelease];
        }
        if (!cand->used && !e) {
            e = cand;
        }
    }
    if (!e) {
        e = &m->tex_cache[base_h];
    }
    m->tex_misses++;
    int64_t t_up0 = metal_now_ns();

    uint8_t type = extract32(c[2], 29, 3);
    if (type != TEX_2D && type != TEX_1D) {
        if (m->log_tex_fail < 20) {
            m->log_tex_fail++;
            MLOG("tex_fail: type=%u fmt=0x%02x", type, extract32(c[0], 22, 8));
        }
        return nil;
    }
    uint8_t fmt = extract32(c[0], 22, 8);
    uint8_t swap = extract32(c[0], 30, 2);
    bool srgb = extract32(c[0], 2, 1) != 0;
    uint32_t width = MAX(extract32(c[1], 0, 15), 1u);
    uint32_t height = (type == TEX_1D) ? 1u : MAX(extract32(c[1], 15, 15), 1u);
    uint32_t pitch = extract32(c[2], 7, 22);
    uint32_t align = 64u << extract32(c[2], 0, 4);
    uint64_t addr0 = ((uint64_t)extract32(c[5], 0, 17) << 32) | (c[4] & ~31u);
    bool tile_all = (c[3] & BIT(27)) != 0;

    /* Sampling live GMEM directly: not cached via RAM */
    if (a6xx_gmem_page(g, addr0)) {
        if (m->log_tex_fail < 20) {
            m->log_tex_fail++;
            MLOG("tex_fail: live GMEM sample fmt=0x%02x %ux%u", fmt, width, height);
        }
        return nil;
    }

    uint8_t planes = (fmt == A6XX_FMT_NV12 || fmt == A6XX_FMT_NV12_4R) ? 2 :
                     (fmt == A6XX_FMT_YV12) ? 3 : 0;

    if (planes) {
        /* Video texture (NV12 / NV12_4R / YV12) -> RGBA8 (Y, U, V, 1) via GPU compute */
        bool tiled = extract32(c[0], 0, 2) != 0;
        A6xxSurface ys = { .fmt = A6XX_FMT_R8, .base = addr0, .pitch = pitch, .tiled = tiled };
        a6xx_surface_init(&ys);
        uint32_t y_rows = tiled ? ROUND_UP(height, 32) : height;
        uint32_t y_bytes = y_rows * pitch;

        uint32_t ch = DIV_ROUND_UP(height, 2);
        uint32_t c_pitch = extract32(c[6], 8, 24);
        uint8_t c_cpp = (planes == 2) ? 2 : 1;
        A6xxSurface cs = { .fmt = (planes == 2) ? A6XX_FMT_RG8 : A6XX_FMT_R8,
                           .pitch = c_pitch, .tiled = tiled };
        a6xx_surface_init(&cs);
        uint32_t c_rows = tiled ? ROUND_UP(ch, c_cpp == 1 ? 32 : 16) : ch;
        uint32_t c_bytes = c_rows * c_pitch;
        uint64_t u_addr = ((uint64_t)extract32(c[8], 0, 17) << 32) | (c[7] & ~31u);
        uint64_t v_addr = (planes == 3)
                          ? (((uint64_t)extract32(c[10], 0, 17) << 32) | (c[9] & ~31u)) : 0;
        metal_flush_if_overlapping(g, addr0, addr0 + y_bytes);
        metal_flush_if_overlapping(g, u_addr, u_addr + c_bytes);
        if (planes == 3) {
            metal_flush_if_overlapping(g, v_addr, v_addr + c_bytes);
        }
        uint64_t est_end = MAX(addr0 + y_bytes, u_addr + c_bytes);
        if (planes == 3) {
            est_end = MAX(est_end, v_addr + c_bytes);
        }
        uint32_t raw_total = ROUND_UP(y_bytes, 64) + ROUND_UP(c_bytes, 64) * (planes - 1);
        uint32_t lin_row = ROUND_UP(width * 4u, 16);
        uint32_t lin_total = lin_row * height;

        uint32_t raw_off = ring_alloc(&m->up_off, METAL_UPLOAD_SIZE, raw_total, 256);
        uint32_t lin_off = (raw_off != UINT32_MAX)
                           ? ring_alloc(&m->up_off, METAL_UPLOAD_SIZE, lin_total, 256)
                           : UINT32_MAX;
        if (lin_off == UINT32_MAX) {
            a6xx_metal_flush(g);
            raw_off = ring_alloc(&m->up_off, METAL_UPLOAD_SIZE, raw_total, 256);
            lin_off = ring_alloc(&m->up_off, METAL_UPLOAD_SIZE, lin_total, 256);
            if (raw_off == UINT32_MAX || lin_off == UINT32_MAX) {
                if (m->log_tex_fail < 20) {
                    m->log_tex_fail++;
                    MLOG("tex_fail: yuv ring %ux%u raw=%u lin=%u", width, height, raw_total, lin_total);
                }
                return nil;
            }
        }
        uint8_t *ubase = (uint8_t *)[m->up_buf contents];
        a6xx_read_bytes(g, addr0, ubase + raw_off, y_bytes);
        uint32_t u_rel = ROUND_UP(y_bytes, 64);
        uint32_t v_rel = u_rel + ROUND_UP(c_bytes, 64);
        a6xx_read_bytes(g, u_addr, ubase + raw_off + u_rel, c_bytes);
        if (planes == 3) {
            a6xx_read_bytes(g, v_addr, ubase + raw_off + v_rel, c_bytes);
        }

        MTLTextureDescriptor *td = [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                         width:width height:height mipmapped:NO];
        td.storageMode = MTLStorageModePrivate;
        td.usage = MTLTextureUsageShaderRead;
        td.swizzle = MTLTextureSwizzleChannelsMake(
            a6xx_swiz_to_mtl(extract32(c[0], 4, 3)),
            a6xx_swiz_to_mtl(extract32(c[0], 7, 3)),
            a6xx_swiz_to_mtl(extract32(c[0], 10, 3)),
            a6xx_swiz_to_mtl(extract32(c[0], 13, 3)));
        id<MTLTexture> tex = [m->dev newTextureWithDescriptor:td];
        if (!tex) {
            return nil;
        }

        metal_end_encoder(m);
        struct {
            uint32_t width, height, planes, tiled;
            uint32_t y_pitch, y_sx, y_sy, y_banks;
            uint32_t c_pitch, c_sx, c_sy, c_banks;
            uint32_t c_cpp, u_off, v_off, dst_row_bytes;
        } yp = {
            width, height, planes, tiled ? 1u : 0u,
            pitch, ys.tiles.shift_x, ys.tiles.shift_y, ys.tiles.banks,
            c_pitch, cs.tiles.shift_x, cs.tiles.shift_y, cs.tiles.banks,
            c_cpp, u_rel, v_rel, lin_row
        };
        id<MTLComputeCommandEncoder> cenc = [metal_get_cmd(m) computeCommandEncoder];
        [cenc setComputePipelineState:m->yuv_pso];
        [cenc setBuffer:m->up_buf offset:raw_off atIndex:0];
        [cenc setBuffer:m->up_buf offset:lin_off atIndex:1];
        [cenc setBytes:&yp length:sizeof(yp) atIndex:2];
        [cenc dispatchThreads:MTLSizeMake(width, height, 1)
        threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
        [cenc endEncoding];

        id<MTLBlitCommandEncoder> blit = [metal_get_cmd(m) blitCommandEncoder];
        [blit copyFromBuffer:m->up_buf sourceOffset:lin_off
           sourceBytesPerRow:lin_row sourceBytesPerImage:lin_total
                  sourceSize:MTLSizeMake(width, height, 1)
                   toTexture:tex destinationSlice:0 destinationLevel:0
           destinationOrigin:MTLOriginMake(0, 0, 0)];
        [blit endEncoding];

        if (e->used) {
            [e->tex release];
        }
        e->used = true;
        memcpy(e->desc, c, sizeof(e->desc));
        e->tex = tex;
        e->addr_start = addr0;
        e->addr_end = est_end;
        if (t_up0) m->ns_tex_upload += (uint64_t)(metal_now_ns() - t_up0);
        return [[tex retain] autorelease];
    }

    bool need_conv = false;
    MTLPixelFormat pf = a6xx_fmt_to_mtl_tex(fmt, srgb, &need_conv);
    if (pf == MTLPixelFormatInvalid) {
        if (m->log_tex_fail < 20) {
            m->log_tex_fail++;
            MLOG("tex_fail: unsupported fmt=0x%02x %ux%u", fmt, width, height);
        }
        return nil;
    }
    uint32_t levels = MIN(extract32(c[0], 16, 4) + 1u, (uint32_t)A6XX_MAX_LEVELS);
    /* Clamp mip levels to valid Metal max for width/height */
    uint32_t max_dim = MAX(width, height), max_lev = 1;
    while (max_dim > 1) { max_dim >>= 1; max_lev++; }
    if (levels > max_lev) levels = max_lev;

    /* Compute exact guest RAM byte range for overlap/invalidation tracking */
    uint64_t exact_size = 0;
    uint8_t fmt_cpp = a6xx_formats[fmt].cpp;
    for (uint32_t l = 0; l < levels; l++) {
        uint32_t lw = MAX(width >> l, 1u);
        uint32_t lh = MAX(height >> l, 1u);
        uint32_t lp = l ? ROUND_UP(pitch >> l, align) : pitch;
        bool lt = extract32(c[0], 0, 2) && (tile_all || lw >= 16u);
        uint32_t lrows = lt ? ROUND_UP(lh, fmt_cpp == 1 ? 32u : 16u) : lh;
        exact_size += (uint64_t)lrows * lp;
    }
    uint64_t exact_end = addr0 + MAX(exact_size, 64ULL);
    metal_flush_if_overlapping(g, addr0, exact_end);

    MTLTextureDescriptor *td = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:pf width:width height:height
                                 mipmapped:(levels > 1)];
    td.mipmapLevelCount = levels;
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageShaderRead;

    /* Apply Adreno format-inherent channel rules + descriptor swizzle */
    MTLTextureSwizzle base_sw[4] = {
        MTLTextureSwizzleRed, MTLTextureSwizzleGreen,
        MTLTextureSwizzleBlue, MTLTextureSwizzleAlpha,
    };
    if (fmt == A6XX_FMT_RGBX8) {
        base_sw[3] = MTLTextureSwizzleOne;
    } else if (fmt == A6XX_FMT_A8) {
        base_sw[0] = MTLTextureSwizzleZero;
        base_sw[1] = MTLTextureSwizzleZero;
        base_sw[2] = MTLTextureSwizzleZero;
        base_sw[3] = MTLTextureSwizzleRed;
    } else if (fmt == A6XX_FMT_L8A8) {
        base_sw[0] = MTLTextureSwizzleRed;
        base_sw[1] = MTLTextureSwizzleRed;
        base_sw[2] = MTLTextureSwizzleRed;
        base_sw[3] = MTLTextureSwizzleGreen;
    }
    MTLTextureSwizzle final_sw[4];
    for (int i = 0; i < 4; i++) {
        unsigned sw = extract32(c[0], 4 + i * 3, 3);
        final_sw[i] = (sw < 4) ? base_sw[sw] : a6xx_swiz_to_mtl(sw);
    }
    td.swizzle = MTLTextureSwizzleChannelsMake(final_sw[0], final_sw[1],
                                               final_sw[2], final_sw[3]);
    id<MTLTexture> tex = [m->dev newTextureWithDescriptor:td];
    if (!tex) {
        if (m->log_tex_fail < 20) {
            m->log_tex_fail++;
            MLOG("tex_fail: newTexture failed fmt=0x%02x %ux%u lev=%u", fmt, width, height, levels);
        }
        return nil;
    }

    uint64_t addr = addr0;
    A6xxSurface s = { .fmt = fmt, .swap = swap, .srgb = srgb };
    for (uint32_t l = 0; l < levels; l++) {
        uint32_t lw = MAX(width >> l, 1u);
        uint32_t lh = MAX(height >> l, 1u);
        s.base = addr;
        s.pitch = l ? ROUND_UP(pitch >> l, align) : pitch;
        s.tiled = extract32(c[0], 0, 2) && (tile_all || lw >= 16u);
        a6xx_surface_init(&s);
        uint32_t rows = s.tiled ? ROUND_UP(lh, s.cpp == 1 ? 32u : 16u) : lh;
        uint32_t raw_size = rows * s.pitch;

        if (need_conv || (swap && s.cpp != 4)) {
            /* CPU unpack to RGBA8 for packed 16-bit/RGB8/9995 textures */
            uint32_t lin_row = ROUND_UP(lw * 4u, 16);
            uint32_t lin_size = lin_row * lh;
            uint32_t lin_off = ring_alloc(&m->up_off, METAL_UPLOAD_SIZE, lin_size, 256);
            if (lin_off == UINT32_MAX) {
                a6xx_metal_flush(g);
                lin_off = ring_alloc(&m->up_off, METAL_UPLOAD_SIZE, lin_size, 256);
                if (lin_off == UINT32_MAX) { [tex release]; return nil; }
            }
            uint8_t *dst = (uint8_t *)[m->up_buf contents] + lin_off;
            A6xxSurface s_lin = s;
            s_lin.srgb = false; /* Hardware sRGB view decodes sRGB */
            for (uint32_t y = 0; y < lh; y++) {
                uint8_t *drow = dst + (size_t)y * lin_row;
                for (uint32_t x = 0; x < lw; x++) {
                    uint8_t px[16];
                    float cf[4];
                    a6xx_read_bytes(g, s.base + a6xx_offset(&s, x, y), px, s.cpp);
                    a6xx_unpack(&s_lin, px, false, cf);
                    for (int k = 0; k < 4; k++) {
                        drow[x * 4 + k] = cf[k] > 0 ? (uint8_t)(MIN(cf[k], 1.0f) * 255.0f + 0.5f) : 0;
                    }
                }
            }
            metal_end_encoder(m);
            id<MTLBlitCommandEncoder> blit = [metal_get_cmd(m) blitCommandEncoder];
            [blit copyFromBuffer:m->up_buf sourceOffset:lin_off
               sourceBytesPerRow:lin_row sourceBytesPerImage:lin_size
                      sourceSize:MTLSizeMake(lw, lh, 1)
                       toTexture:tex destinationSlice:0 destinationLevel:l
               destinationOrigin:MTLOriginMake(0, 0, 0)];
            [blit endEncoding];
        } else if (!s.tiled && !swap) {
            /* Fast path: linear, no swap -> direct copy into staging buffer + blit */
            uint32_t row_bytes = ROUND_UP(lw * s.cpp, 16);
            uint32_t img_bytes = row_bytes * lh;
            uint32_t off = ring_alloc(&m->up_off, METAL_UPLOAD_SIZE, img_bytes, 256);
            if (off == UINT32_MAX) {
                a6xx_metal_flush(g);
                off = ring_alloc(&m->up_off, METAL_UPLOAD_SIZE, img_bytes, 256);
                if (off == UINT32_MAX) { [tex release]; return nil; }
            }
            uint8_t *dst = (uint8_t *)[m->up_buf contents] + off;
            for (uint32_t y = 0; y < lh; y++) {
                a6xx_read_bytes(g, s.base + (uint64_t)y * s.pitch,
                                dst + (size_t)y * row_bytes, lw * s.cpp);
            }
            metal_end_encoder(m);
            id<MTLBlitCommandEncoder> blit = [metal_get_cmd(m) blitCommandEncoder];
            [blit copyFromBuffer:m->up_buf sourceOffset:off
               sourceBytesPerRow:row_bytes sourceBytesPerImage:img_bytes
                      sourceSize:MTLSizeMake(lw, lh, 1)
                       toTexture:tex destinationSlice:0 destinationLevel:l
               destinationOrigin:MTLOriginMake(0, 0, 0)];
            [blit endEncoding];
        } else {
            /* GPU untile + channel swap compute shader! */
            uint32_t lin_row = ROUND_UP(lw * s.cpp, 16);
            uint32_t lin_size = lin_row * lh;
            uint32_t raw_off = ring_alloc(&m->up_off, METAL_UPLOAD_SIZE, raw_size, 256);
            uint32_t lin_off = (raw_off != UINT32_MAX)
                               ? ring_alloc(&m->up_off, METAL_UPLOAD_SIZE, lin_size, 256)
                               : UINT32_MAX;
            if (lin_off == UINT32_MAX) {
                a6xx_metal_flush(g);
                raw_off = ring_alloc(&m->up_off, METAL_UPLOAD_SIZE, raw_size, 256);
                lin_off = ring_alloc(&m->up_off, METAL_UPLOAD_SIZE, lin_size, 256);
                if (raw_off == UINT32_MAX || lin_off == UINT32_MAX) {
                    if (m->log_tex_fail < 20) {
                        m->log_tex_fail++;
                        MLOG("tex_fail: tiled ring fmt=0x%02x %ux%u raw=%u lin=%u", fmt, lw, lh, raw_size, lin_size);
                    }
                    [tex release];
                    return nil;
                }
            }
            uint8_t *ubase = (uint8_t *)[m->up_buf contents];
            a6xx_read_bytes(g, s.base, ubase + raw_off, raw_size);

            metal_end_encoder(m);
            struct {
                uint32_t width, height, pitch, cpp;
                uint32_t shift_x, shift_y, banks, tiled;
                uint32_t swap, fmt, dst_row_bytes, pad;
            } up = {
                lw, lh, s.pitch, s.cpp,
                s.tiles.shift_x, s.tiles.shift_y, s.tiles.banks, s.tiled ? 1u : 0u,
                swap, fmt, lin_row, 0
            };
            id<MTLComputeCommandEncoder> cenc = [metal_get_cmd(m) computeCommandEncoder];
            [cenc setComputePipelineState:m->untile_pso];
            [cenc setBuffer:m->up_buf offset:raw_off atIndex:0];
            [cenc setBuffer:m->up_buf offset:lin_off atIndex:1];
            [cenc setBytes:&up length:sizeof(up) atIndex:2];
            [cenc dispatchThreads:MTLSizeMake(lw, lh, 1)
            threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
            [cenc endEncoding];

            id<MTLBlitCommandEncoder> blit = [metal_get_cmd(m) blitCommandEncoder];
            [blit copyFromBuffer:m->up_buf sourceOffset:lin_off
               sourceBytesPerRow:lin_row sourceBytesPerImage:lin_size
                      sourceSize:MTLSizeMake(lw, lh, 1)
                       toTexture:tex destinationSlice:0 destinationLevel:l
               destinationOrigin:MTLOriginMake(0, 0, 0)];
            [blit endEncoding];
        }
        addr += raw_size;
    }

    if (e->used) {
        [e->tex release];
    }
    e->used = true;
    memcpy(e->desc, c, sizeof(e->desc));
    e->tex = tex;
    e->addr_start = addr0;
    e->addr_end = MAX(addr, exact_end);
    if (t_up0) m->ns_tex_upload += (uint64_t)(metal_now_ns() - t_up0);
    return [[tex retain] autorelease];
}

/* ---- ir3 -> MSL Fragment Shader Compiler ---- */

typedef struct MslEmit {
    GString *s;
    const A6xxShader *sh;
    const MetalPipeKey *key;
    uint8_t num_tex;
    MetalTexBind tex[METAL_MAX_TEX_BINDINGS];
    uint8_t num_ubo;
    MetalUboBind ubo[METAL_MAX_UBO_BINDINGS];
    bool ok;
    bool has_cf;
    bool has_rel_reg;
    bool used_r[256];
    bool used_hr[128];
    uint32_t shps_end;  /* PC after SHPE, if preamble exists */
    const char *fail_reason;
    uint32_t fail_cat, fail_opc, fail_extra;
} MslEmit;

static void msl_append_r(MslEmit *e, GString *s, uint32_t idx)
{
    idx &= 0xffu;
    if (!e->has_rel_reg) {
        e->used_r[idx] = true;
        g_string_append_printf(s, "r%u", idx);
    } else {
        g_string_append_printf(s, "r[%u]", idx);
    }
}

static void msl_append_h_get(MslEmit *e, GString *s, uint32_t idx, bool is_f)
{
    idx &= 0xffu;
    if (!e->has_rel_reg) {
        if (e->sh->merged) {
            uint32_t ridx = idx >> 1;
            e->used_r[ridx] = true;
            g_string_append_printf(s, "rget_mh(r%u, %uu, %d)",
                                   ridx, idx & 1u, is_f ? 1 : 0);
        } else {
            uint32_t hidx = idx & 127u;
            e->used_hr[hidx] = true;
            g_string_append_printf(s, "rget_sh(h%u, %d)", hidx, is_f ? 1 : 0);
        }
    } else {
        g_string_append_printf(s, "rget_h(r, hr, %u, %d, %d)",
                               idx, e->sh->merged ? 1 : 0, is_f ? 1 : 0);
    }
}

static void msl_append_h_set(MslEmit *e, GString *s, uint32_t idx,
                             const char *val_expr, bool is_f)
{
    idx &= 0xffu;
    if (!e->has_rel_reg) {
        if (e->sh->merged) {
            uint32_t ridx = idx >> 1;
            e->used_r[ridx] = true;
            g_string_append_printf(s, "r%u = rset_mh(r%u, %uu, %s, %d);",
                                   ridx, ridx, idx & 1u, val_expr, is_f ? 1 : 0);
        } else {
            uint32_t hidx = idx & 127u;
            e->used_hr[hidx] = true;
            g_string_append_printf(s, "h%u = rset_sh(%s, %d);",
                                   hidx, val_expr, is_f ? 1 : 0);
        }
    } else {
        g_string_append_printf(s, "rset_h(r, hr, %u, %s, %d, %d);",
                               idx, val_expr, e->sh->merged ? 1 : 0, is_f ? 1 : 0);
    }
}

static int msl_add_tex(MslEmit *e, bool bindless, uint8_t base,
                       uint8_t tnum, uint8_t snum, bool need_samp)
{
    for (int i = 0; i < e->num_tex; i++) {
        if (e->tex[i].bindless == bindless && e->tex[i].desc_base == base &&
            e->tex[i].tex_num == tnum &&
            (!need_samp || e->tex[i].samp_num == snum)) {
            if (need_samp) {
                e->tex[i].need_samp = true;
                e->tex[i].samp_num = snum;
            }
            return i;
        }
    }
    if (e->num_tex >= METAL_MAX_TEX_BINDINGS) {
        e->ok = false;
        return 0;
    }
    int idx = e->num_tex++;
    e->tex[idx] = (MetalTexBind){
        .bindless = bindless, .desc_base = base,
        .tex_num = tnum, .samp_num = snum, .need_samp = need_samp,
    };
    return idx;
}

static int msl_add_ubo(MslEmit *e, bool bindless, uint8_t base, uint8_t num)
{
    for (int i = 0; i < e->num_ubo; i++) {
        if (e->ubo[i].bindless == bindless && e->ubo[i].desc_base == base &&
            e->ubo[i].ubo_num == num) {
            return i;
        }
    }
    if (e->num_ubo >= METAL_MAX_UBO_BINDINGS) {
        e->ok = false;
        return 0;
    }
    int idx = e->num_ubo++;
    e->ubo[idx] = (MetalUboBind){
        .bindless = bindless, .desc_base = base, .ubo_num = num,
    };
    return idx;
}

static void msl_emit_src(MslEmit *e, const A6xxSrc *src, unsigned rpt,
                         int interp /* 0=float, 1=int, 2=bits */,
                         const char *var)
{
    int32_t num = src->num + (src->repeat ? (int32_t)rpt : 0);
    GString *s = e->s;

    g_string_append_printf(s, "  uint %s = ", var);
    switch (src->kind) {
    case A6XX_SRC_REG:
        if (src->half) {
            msl_append_h_get(e, s, (uint32_t)num, interp == 0);
        } else {
            msl_append_r(e, s, (uint32_t)num);
        }
        break;
    case A6XX_SRC_CONST:
        if (src->half && interp == 0) {
            g_string_append_printf(s, "as_type<uint>(float(half(as_type<float>(c[%u]))))",
                                   (uint32_t)num % A6XX_NUM_CONSTS);
        } else {
            g_string_append_printf(s, "c[%u]", (uint32_t)num % A6XX_NUM_CONSTS);
        }
        break;
    case A6XX_SRC_IMMEDIATE:
        g_string_append_printf(s, "0x%08xu", (uint32_t)src->num);
        break;
    case A6XX_SRC_REL_CONST:
        g_string_append_printf(s, "c[(uint(%d + int(short(", num);
        msl_append_r(e, s, A6XX_REG_A0);
        g_string_append_printf(s, ")))) %% %u]", A6XX_NUM_CONSTS);
        break;
    default: /* A6XX_SRC_REL_REG */
        if (src->half) {
            g_string_append_printf(s, "rget_h(r, hr, uint(%d + int(short(r[%u]))) & 0xffu, %d, %d)",
                                   num, A6XX_REG_A0, e->sh->merged ? 1 : 0,
                                   interp == 0 ? 1 : 0);
        } else {
            g_string_append_printf(s, "r[uint(%d + int(short(r[%u]))) & 0xffu]",
                                   num, A6XX_REG_A0);
        }
        break;
    }
    g_string_append(s, ";\n");

    if (src->abs || src->neg) {
        if (interp == 0) {
            uint32_t keep = src->abs ? 0x7fffffffu : 0xffffffffu;
            uint32_t flip = src->neg ? 0x80000000u : 0u;
            g_string_append_printf(s, "  %s = (%s & 0x%08xu) ^ 0x%08xu;\n",
                                   var, var, keep, flip);
        } else if (interp == 1) {
            if (src->half) {
                g_string_append_printf(s, "  { int _n = int(short(%s)); ", var);
            } else {
                g_string_append_printf(s, "  { int _n = int(%s); ", var);
            }
            if (src->abs) g_string_append(s, "if (_n < 0) _n = -_n; ");
            if (src->neg) g_string_append(s, "_n = -_n; ");
            g_string_append_printf(s, "%s = uint(_n); }\n", var);
        } else {
            g_string_append_printf(s, "  %s = ~%s;\n", var, var);
        }
    }
}

static void msl_emit_dst(MslEmit *e, const A6xxInstr *in, unsigned rpt,
                         const char *val_expr, bool is_float)
{
    GString *s = e->s;
    if (!in->dst_rel) {
        uint32_t d = (in->dst + rpt) & 0xff;
        if (d >= A6XX_REG_NONE && !in->dst_half) {
            return;
        }
        if (in->dst_half) {
            g_string_append(s, "  ");
            msl_append_h_set(e, s, d, val_expr, is_float);
            g_string_append(s, "\n");
        } else {
            g_string_append(s, "  ");
            msl_append_r(e, s, d);
            g_string_append_printf(s, " = %s;\n", val_expr);
        }
    } else {
        int32_t off = sextract32(in->dst, 0, 8) + (int32_t)rpt;
        if (in->dst_half) {
            g_string_append_printf(s,
                "  rset_h(r, hr, uint(%d + int(short(r[%u]))) & 0xffu, %s, %d, %d);\n",
                off, A6XX_REG_A0, val_expr, e->sh->merged ? 1 : 0,
                is_float ? 1 : 0);
        } else {
            g_string_append_printf(s,
                "  r[uint(%d + int(short(r[%u]))) & 0xffu] = %s;\n",
                off, A6XX_REG_A0, val_expr);
        }
    }
}

static void msl_emit_pred(MslEmit *e, const A6xxInstr *in, const char *pvar)
{
    GString *s = e->s;
    g_string_append(s, "  bool _pa = (");
    msl_append_r(e, s, A6XX_REG_P0 + (in->comp[0] & 3));
    g_string_append_printf(s, " != 0u) ^ %s;\n", in->inv[0] ? "true" : "false");
    if (in->opc == OPC_BR && (in->cond == BR_OR || in->cond == BR_AND)) {
        g_string_append(s, "  bool _pb = (");
        msl_append_r(e, s, A6XX_REG_P0 + (in->comp[1] & 3));
        g_string_append_printf(s, " != 0u) ^ %s;\n", in->inv[1] ? "true" : "false");
        g_string_append_printf(s, "  bool %s = _pa %s _pb;\n",
                               pvar, in->cond == BR_OR ? "||" : "&&");
    } else {
        g_string_append_printf(s, "  bool %s = _pa;\n", pvar);
    }
}

static void msl_emit_instr(MslEmit *e, uint32_t pc, const A6xxInstr *in)
{
    GString *s = e->s;

    switch (in->cat) {
    case 0:
        switch (in->opc) {
        case OPC_NOP:
        case OPC_CHMASK:
        case OPC_CHSH:
        case OPC_PREDE:
        case OPC_SHPE:
            break;
        case OPC_SHPS:
            /* Preamble already ran on CPU -> jump past SHPE */
            if (e->has_cf) {
                g_string_append_printf(s, "  pc = %u; break;\n", pc + in->target);
            }
            break;
        case OPC_END:
            if (e->has_cf) {
                g_string_append(s, "  _done = true; break;\n");
            }
            break;
        case OPC_KILL:
            g_string_append(s, "  {\n");
            msl_emit_pred(e, in, "_kill");
            g_string_append(s, "  if (_kill) discard_fragment();\n  }\n");
            break;
        case OPC_JUMP:
            g_string_append_printf(s, "  pc = %u; break;\n", pc + in->target);
            break;
        case OPC_BR:
            if (in->cond == BR_CONST) {
                bool taken = (e->key->branch_consts >> extract32(in->hi, 0, 5)) & 1;
                g_string_append_printf(s, "  pc = %u; break;\n",
                                       taken ? pc + in->target : pc + 1);
            } else if (in->cond <= BR_AND || in->cond == BR_ANY || in->cond == BR_ALL) {
                msl_emit_pred(e, in, "_br");
                g_string_append_printf(s, "  pc = _br ? %uu : %uu; break;\n",
                                       pc + in->target, pc + 1);
            } else {
                e->ok = false;
            }
            break;
        case OPC_PREDT:
            g_string_append(s, "  pc = (");
            msl_append_r(e, s, A6XX_REG_P0);
            g_string_append_printf(s, " == 0u) ? %uu : %uu; break;\n",
                                   pc + in->target, pc + 1);
            break;
        case OPC_PREDF:
            g_string_append(s, "  pc = (");
            msl_append_r(e, s, A6XX_REG_P0);
            g_string_append_printf(s, " != 0u) ? %uu : %uu; break;\n",
                                   pc + in->target, pc + 1);
            break;
        case OPC_BKT:
            g_string_append_printf(s, "  pc = %uu; break;\n", pc + in->target);
            break;
        case OPC_GETONE:
        case OPC_GETLAST:
            /* In fragment shaders GETONE/GETLAST only runs once per subgroup; fallback if outside preamble */
            e->ok = false;
            break;
        default:
            e->ok = false;
            break;
        }
        break;

    case 1: {
        if (in->opc) {
            /* run_cat1_multi (swz/gat/sct) */
            unsigned kind = extract32(in->hi, 8, 2);
            if (in->opc != 2 || in->src_type != in->type) {
                e->ok = false;
                return;
            }
            unsigned from[4], to[4], n = 4;
            for (int i = 0; i < 4; i++) {
                from[i] = extract32(in->lo, i * 8, 8);
                to[i] = (in->dst + i) & 0xff;
            }
            if (kind == 0) { n = 2; to[1] = from[2]; }
            else if (kind == 2) {
                for (int i = 1; i < 4; i++) { to[i] = from[i]; from[i] = (from[0] + i) & 0xff; }
            }
            g_string_append(s, "  { uint _m[4];\n");
            for (unsigned i = 0; i < n; i++) {
                g_string_append_printf(s, "    _m[%u] = ", i);
                if (in->src[0].half) {
                    msl_append_h_get(e, s, from[i], false);
                } else {
                    msl_append_r(e, s, from[i]);
                }
                g_string_append(s, ";\n");
            }
            for (unsigned i = 0; i < n; i++) {
                char vbuf[16];
                snprintf(vbuf, sizeof(vbuf), "_m[%u]", i);
                g_string_append(s, "    ");
                if (in->dst_half) {
                    msl_append_h_set(e, s, to[i], vbuf, false);
                    g_string_append(s, "\n");
                } else {
                    msl_append_r(e, s, to[i]);
                    g_string_append_printf(s, " = %s;\n", vbuf);
                }
            }
            g_string_append(s, "  }\n");
            break;
        }
        bool from_f = in->src_type == A6XX_F16 || in->src_type == A6XX_F32;
        bool to_f = in->type == A6XX_F16 || in->type == A6XX_F32;
        bool copy = in->src_type == in->type ||
                    (!from_f && !to_f && in->src[0].half == in->dst_half &&
                     in->src_type != A6XX_U8 && in->src_type != A6XX_S8 &&
                     in->type != A6XX_U8 && in->type != A6XX_S8);

        g_string_append(s, "  { uint _t[4];\n");
        for (unsigned r = 0; r <= in->repeat; r++) {
            g_string_append(s, "    {\n");
            msl_emit_src(e, &in->src[0], r, from_f ? 0 : 2, "_a");
            if (copy || (from_f && to_f)) {
                g_string_append_printf(s, "    _t[%u] = _a;\n", r);
            } else if (from_f && !to_f) {
                const char *clamp_expr =
                    in->type == A6XX_U16 ? "clamp(as_type<float>(_a), 0.0f, 65535.0f)" :
                    in->type == A6XX_S16 ? "clamp(as_type<float>(_a), -32768.0f, 32767.0f)" :
                    in->type == A6XX_U8  ? "clamp(as_type<float>(_a), 0.0f, 255.0f)" :
                    in->type == A6XX_S8  ? "clamp(as_type<float>(_a), -128.0f, 127.0f)" :
                    in->type == A6XX_U32 ? "clamp(as_type<float>(_a), 0.0f, 4294967040.0f)" :
                                           "clamp(as_type<float>(_a), -2147483648.0f, 2147483520.0f)";
                const char *cast = (in->type == A6XX_U16 || in->type == A6XX_U8 || in->type == A6XX_U32)
                                   ? "uint" : "int";
                g_string_append_printf(s,
                    "    { float _f = as_type<float>(_a); _t[%u] = isnan(_f) ? 0u : uint(%s(%s)); }\n",
                    r, cast, clamp_expr);
            } else if (!from_f && to_f) {
                const char *conv =
                    in->src_type == A6XX_U16 ? "float(_a & 0xffffu)" :
                    in->src_type == A6XX_S16 ? "float(short(_a & 0xffffu))" :
                    in->src_type == A6XX_U8  ? "float(_a & 0xffu)" :
                    in->src_type == A6XX_S8  ? "float(char(_a & 0xffu))" :
                    in->src_type == A6XX_S32 ? "float(int(_a))" :
                                               "float(_a)";
                g_string_append_printf(s, "    _t[%u] = as_type<uint>(%s);\n", r, conv);
            } else {
                const char *conv =
                    in->src_type == A6XX_U16 ? "(_a & 0xffffu)" :
                    in->src_type == A6XX_S16 ? "uint(int(short(_a & 0xffffu)))" :
                    in->src_type == A6XX_U8  ? "(_a & 0xffu)" :
                    in->src_type == A6XX_S8  ? "uint(int(char(_a & 0xffu)))" : "_a";
                if (in->type == A6XX_U8) {
                    g_string_append_printf(s, "    _t[%u] = (%s) & 0xffu;\n", r, conv);
                } else {
                    g_string_append_printf(s, "    _t[%u] = %s;\n", r, conv);
                }
            }
            g_string_append(s, "    }\n");
        }
        for (unsigned r = 0; r <= in->repeat; r++) {
            char buf[16];
            snprintf(buf, sizeof(buf), "_t[%u]", r);
            msl_emit_dst(e, in, r, buf, to_f);
        }
        g_string_append(s, "  }\n");
        break;
    }

    case 2: {
        int interp = (in->opc < ADD_U || in->opc == BARY_F ||
                      (in->opc >= MUL_F_MUL2 && in->opc <= ADD_F_DIV2)) ? 0 :
                     (in->opc >= AND_B && in->opc <= XOR_B) ? 2 : 1;
        bool is_f = (interp == 0 && in->opc != CMPS_F && in->opc != CMPV_F);
        bool is_signed = in->opc == CMPS_S || in->opc == MIN_S || in->opc == MAX_S ||
                         in->opc == CMPV_S || in->opc == MUL_S || in->opc == ASHR_B ||
                         in->opc == CLZ_S || in->opc == ADD_S || in->opc == SUB_S ||
                         in->opc == ABSNEG_S;

        g_string_append(s, "  { uint _t[4];\n");
        for (unsigned r = 0; r <= in->repeat; r++) {
            g_string_append(s, "    {\n");
            msl_emit_src(e, &in->src[0], r, in->opc == BARY_F ? 1 : interp, "_a");
            msl_emit_src(e, &in->src[1], r, interp, "_b");
            if (interp == 1) {
                if (in->src[0].half) {
                    g_string_append_printf(s, "    _a = %s;\n",
                        is_signed ? "uint(int(short(_a)))" : "(_a & 0xffffu)");
                }
                if (in->src[1].half) {
                    g_string_append_printf(s, "    _b = %s;\n",
                        is_signed ? "uint(int(short(_b)))" : "(_b & 0xffffu)");
                }
            }
            const char *cmp_op =
                in->cond == 0 ? "<" : in->cond == 1 ? "<=" :
                in->cond == 2 ? ">" : in->cond == 3 ? ">=" :
                in->cond == 4 ? "==" : "!=";

            switch (in->opc) {
            case ADD_F:
                g_string_append_printf(s, "    _t[%u] = as_type<uint>(as_type<float>(_a) + as_type<float>(_b));\n", r);
                break;
            case MUL_F:
                g_string_append_printf(s, "    _t[%u] = as_type<uint>(as_type<float>(_a) * as_type<float>(_b));\n", r);
                break;
            case MUL_F_MUL2:
            case MUL_F_DIV2:
                g_string_append_printf(s, "    _t[%u] = as_type<uint>(as_type<float>(_a) * as_type<float>(_b) * %s);\n",
                                       r, in->opc == MUL_F_MUL2 ? "2.0f" : "0.5f");
                break;
            case ADD_F_MUL2:
            case ADD_F_DIV2:
                g_string_append_printf(s, "    _t[%u] = as_type<uint>((as_type<float>(_a) + as_type<float>(_b)) * %s);\n",
                                       r, in->opc == ADD_F_MUL2 ? "2.0f" : "0.5f");
                break;
            case MIN_F:
                g_string_append_printf(s,
                    "    { float _fa = as_type<float>(_a), _fb = as_type<float>(_b); _t[%u] = (isnan(_fb) || _fa < _fb) ? _a : _b; }\n", r);
                break;
            case MAX_F:
                g_string_append_printf(s,
                    "    { float _fa = as_type<float>(_a), _fb = as_type<float>(_b); _t[%u] = (isnan(_fb) || _fa > _fb) ? _a : _b; }\n", r);
                break;
            case SIGN_F:
                g_string_append_printf(s,
                    "    { float _fa = as_type<float>(_a); _t[%u] = as_type<uint>(float((_fa > 0.0f) - (_fa < 0.0f))); }\n", r);
                break;
            case CMPS_F:
                g_string_append_printf(s, "    _t[%u] = (as_type<float>(_a) %s as_type<float>(_b)) ? 1u : 0u;\n", r, cmp_op);
                break;
            case CMPV_F:
                g_string_append_printf(s, "    _t[%u] = (as_type<float>(_a) %s as_type<float>(_b)) ? 0xffffffffu : 0u;\n", r, cmp_op);
                break;
            case CMPS_U:
                g_string_append_printf(s, "    _t[%u] = (_a %s _b) ? 1u : 0u;\n", r, cmp_op);
                break;
            case CMPV_U:
                g_string_append_printf(s, "    _t[%u] = (_a %s _b) ? 0xffffffffu : 0u;\n", r, cmp_op);
                break;
            case CMPS_S:
                g_string_append_printf(s, "    _t[%u] = (int(_a) %s int(_b)) ? 1u : 0u;\n", r, cmp_op);
                break;
            case CMPV_S:
                g_string_append_printf(s, "    _t[%u] = (int(_a) %s int(_b)) ? 0xffffffffu : 0u;\n", r, cmp_op);
                break;
            case ABSNEG_F:
            case ABSNEG_S:
            case SETRM:
                g_string_append_printf(s, "    _t[%u] = _a;\n", r);
                break;
            case FLOOR_F:
                g_string_append_printf(s, "    _t[%u] = as_type<uint>(floor(as_type<float>(_a)));\n", r);
                break;
            case CEIL_F:
                g_string_append_printf(s, "    _t[%u] = as_type<uint>(ceil(as_type<float>(_a)));\n", r);
                break;
            case RNDNE_F:
                g_string_append_printf(s, "    _t[%u] = as_type<uint>(rint(as_type<float>(_a)));\n", r);
                break;
            case RNDAZ_F:
                g_string_append_printf(s, "    _t[%u] = as_type<uint>(round(as_type<float>(_a)));\n", r);
                break;
            case TRUNC_F:
                g_string_append_printf(s, "    _t[%u] = as_type<uint>(trunc(as_type<float>(_a)));\n", r);
                break;
            case ADD_U:
            case ADD_S:
                if (in->sat) {
                    if (in->opc == ADD_S) {
                        g_string_append_printf(s, "    _t[%u] = uint(clamp(long(int(_a)) + long(int(_b)), %s));\n",
                            r, in->dst_half ? "-32768L, 32767L" : "-2147483648L, 2147483647L");
                    } else {
                        g_string_append_printf(s, "    _t[%u] = uint(min(ulong(_a) + ulong(_b), %s));\n",
                            r, in->dst_half ? "65535UL" : "4294967295UL");
                    }
                } else {
                    g_string_append_printf(s, "    _t[%u] = _a + _b;\n", r);
                }
                break;
            case SUB_U:
            case SUB_S:
                if (in->sat) {
                    if (in->opc == SUB_S) {
                        g_string_append_printf(s, "    _t[%u] = uint(clamp(long(int(_a)) - long(int(_b)), %s));\n",
                            r, in->dst_half ? "-32768L, 32767L" : "-2147483648L, 2147483647L");
                    } else {
                        g_string_append_printf(s, "    _t[%u] = (_a > _b) ? (_a - _b) : 0u;\n", r);
                    }
                } else {
                    g_string_append_printf(s, "    _t[%u] = _a - _b;\n", r);
                }
                break;
            case MIN_U:
                g_string_append_printf(s, "    _t[%u] = min(_a, _b);\n", r);
                break;
            case MAX_U:
                g_string_append_printf(s, "    _t[%u] = max(_a, _b);\n", r);
                break;
            case MIN_S:
                g_string_append_printf(s, "    _t[%u] = uint(min(int(_a), int(_b)));\n", r);
                break;
            case MAX_S:
                g_string_append_printf(s, "    _t[%u] = uint(max(int(_a), int(_b)));\n", r);
                break;
            case AND_B:
                g_string_append_printf(s, "    _t[%u] = _a & _b;\n", r);
                break;
            case OR_B:
                g_string_append_printf(s, "    _t[%u] = _a | _b;\n", r);
                break;
            case NOT_B:
                g_string_append_printf(s, "    _t[%u] = ~_a;\n", r);
                break;
            case XOR_B:
                g_string_append_printf(s, "    _t[%u] = _a ^ _b;\n", r);
                break;
            case MUL_U:
                g_string_append_printf(s, "    _t[%u] = (_a & 0xffffffu) * (_b & 0xffffffu);\n", r);
                break;
            case MUL_S:
                g_string_append_printf(s, "    _t[%u] = uint((int(_a << 8) >> 8) * (int(_b << 8) >> 8));\n", r);
                break;
            case MULL_U:
                g_string_append_printf(s, "    _t[%u] = (_a & 0xffffu) * (_b & 0xffffu);\n", r);
                break;
            case BFREV_B:
                g_string_append_printf(s, "    _t[%u] = reverse_bits(_a) >> %u;\n",
                                       r, in->src[0].half ? 16u : 0u);
                break;
            case CLZ_B:
                g_string_append_printf(s, "    _t[%u] = _a ? (clz(_a) - %uu) : 0xffffffffu;\n",
                                       r, in->src[0].half ? 16u : 0u);
                break;
            case CLZ_S:
                g_string_append_printf(s,
                    "    { uint _v = int(_a) < 0 ? ~_a : _a; _t[%u] = _v ? (clz(_v) - %uu) : 0xffffffffu; }\n",
                    r, in->src[0].half ? 16u : 0u);
                break;
            case SHL_B:
                g_string_append_printf(s, "    _t[%u] = _a << (_b & 31u);\n", r);
                break;
            case SHR_B:
                g_string_append_printf(s, "    _t[%u] = _a >> (_b & 31u);\n", r);
                break;
            case ASHR_B:
                g_string_append_printf(s, "    _t[%u] = uint(int(_a) >> (_b & 31u));\n", r);
                break;
            case BARY_F: {
                A6xxSrc js = { .kind = A6XX_SRC_REG, .half = in->src[1].half,
                               .num = in->src[1].num + 1 };
                if (in->cond & 4) {
                    /* flat.b */
                    is_f = false;
                    if (in->src[0].kind == A6XX_SRC_IMMEDIATE) {
                        unsigned vi = (in->src[0].num + (in->src[0].repeat ? r : 0)) % A6XX_NUM_VARYINGS;
                        g_string_append_printf(s,
                            "    { uint _fv = as_type<uint>(tri_var(tv, tmeta, u.num_var, %uu, 0u));\n"
                            "      _t[%u] = %s; }\n",
                            vi, r,
                            in->dst_half ? "uint(as_type<ushort>(half(as_type<float>(_fv))))" : "_fv");
                    } else {
                        g_string_append_printf(s,
                            "    { uint _vi = _a %% %uu; uint _fv = as_type<uint>(tri_var(tv, tmeta, u.num_var, _vi, 0u));\n"
                            "      _t[%u] = %s; }\n",
                            A6XX_NUM_VARYINGS, r,
                            in->dst_half ? "uint(as_type<ushort>(half(as_type<float>(_fv))))" : "_fv");
                    }
                } else {
                    msl_emit_src(e, &js, 0, 0, "_j");
                    if (in->src[0].kind == A6XX_SRC_IMMEDIATE) {
                        unsigned vi = (in->src[0].num + (in->src[0].repeat ? r : 0)) % A6XX_NUM_VARYINGS;
                        g_string_append_printf(s,
                            "    { float _v = tri_var(tv, tmeta, u.num_var, %uu, 0u) + as_type<float>(_b) * tri_var(tv, tmeta, u.num_var, %uu, 1u) + as_type<float>(_j) * tri_var(tv, tmeta, u.num_var, %uu, 2u);\n"
                            "      _t[%u] = as_type<uint>(_v); }\n",
                            vi, vi, vi, r);
                    } else {
                        g_string_append_printf(s,
                            "    { uint _vi = _a %% %uu;\n"
                            "      float _v = tri_var(tv, tmeta, u.num_var, _vi, 0u) + as_type<float>(_b) * tri_var(tv, tmeta, u.num_var, _vi, 1u) + as_type<float>(_j) * tri_var(tv, tmeta, u.num_var, _vi, 2u);\n"
                            "      _t[%u] = as_type<uint>(_v); }\n",
                            A6XX_NUM_VARYINGS, r);
                    }
                }
                break;
            }
            case MGEN_B:
                g_string_append_printf(s, "    _t[%u] = ((1u << (_a & 31u)) - 1u) << (_b & 31u);\n", r);
                break;
            case GETBIT_B:
                g_string_append_printf(s, "    _t[%u] = (_a >> (_b & 31u)) & 1u;\n", r);
                break;
            case CBITS_B:
                g_string_append_printf(s, "    _t[%u] = popcount(_a);\n", r);
                break;
            default:
                e->ok = false;
                return;
            }
            if (is_f && in->sat) {
                g_string_append_printf(s, "    _t[%u] = sat_f(_t[%u]);\n", r, r);
            }
            g_string_append(s, "    }\n");
        }
        for (unsigned r = 0; r <= in->repeat; r++) {
            char buf[16];
            snprintf(buf, sizeof(buf), "_t[%u]", r);
            msl_emit_dst(e, in, r, buf, is_f);
        }
        g_string_append(s, "  }\n");
        break;
    }

    case 3: {
        bool is_f = in->opc == MAD_F16 || in->opc == MAD_F32 ||
                    in->opc == SEL_F16 || in->opc == SEL_F32 ||
                    (in->opc >= MAD_F16_MUL2 && in->opc <= MAD_F32_DIV2);
        bool is_bits = in->opc == SEL_B16 || in->opc == SEL_B32;
        int interp = is_f ? 0 : is_bits ? 2 : 1;

        g_string_append(s, "  { uint _t[4];\n");
        for (unsigned r = 0; r <= in->repeat; r++) {
            g_string_append(s, "    {\n");
            msl_emit_src(e, &in->src[0], r, interp, "_a");
            msl_emit_src(e, &in->src[1], r, interp, "_b");
            msl_emit_src(e, &in->src[2], r, interp, "_c");
            switch (in->opc) {
            case MAD_F16:
            case MAD_F32:
                g_string_append_printf(s,
                    "    _t[%u] = as_type<uint>(as_type<float>(_a) * as_type<float>(_b) + as_type<float>(_c));\n", r);
                break;
            case MAD_F16_MUL2:
            case MAD_F32_MUL2:
            case MAD_F16_DIV2:
            case MAD_F32_DIV2:
                g_string_append_printf(s,
                    "    _t[%u] = as_type<uint>((as_type<float>(_a) * as_type<float>(_b) + as_type<float>(_c)) * %s);\n",
                    r, in->opc <= MAD_F32_MUL2 ? "2.0f" : "0.5f");
                break;
            case SHRM:
            case SHRG:
            case SHLM:
            case SHLG:
            case ANDG: {
                const char *op1 = in->opc == ANDG ? "(_b & _a)" :
                                  (in->opc == SHRM || in->opc == SHRG) ? "(_b >> (_a & 31u))" :
                                                                         "(_b << (_a & 31u))";
                const char *op2 = (in->opc == SHRM || in->opc == SHLM) ? "&" : "|";
                g_string_append_printf(s, "    _t[%u] = %s %s _c;\n", r, op1, op2);
                break;
            }
            case MAD_U16:
            case MAD_S16:
                g_string_append_printf(s, "    _t[%u] = ((_a & 0xffffu) * (_b & 0xffffu) + _c)%s;\n",
                                       r, in->dst_half ? " & 0xffffu" : "");
                break;
            case MADSH_U16:
            case MADSH_M16:
                g_string_append_printf(s, "    _t[%u] = (((_a >> 16) * (_b & 0xffffu)) << 16) + _c;\n", r);
                break;
            case MAD_U24:
                g_string_append_printf(s, "    _t[%u] = (_a & 0xffffffu) * (_b & 0xffffffu) + _c;\n", r);
                break;
            case MAD_S24:
                g_string_append_printf(s, "    _t[%u] = uint((int(_a << 8) >> 8) * (int(_b << 8) >> 8)) + _c;\n", r);
                break;
            case SEL_B16:
            case SEL_B32:
                g_string_append_printf(s, "    _t[%u] = (_b != 0u) ? _a : _c;\n", r);
                break;
            case SEL_S16:
            case SEL_S32:
                g_string_append_printf(s, "    _t[%u] = (%s >= 0) ? _a : _c;\n",
                                       r, in->src[1].half ? "int(short(_b))" : "int(_b)");
                break;
            case SEL_F16:
            case SEL_F32:
                g_string_append_printf(s, "    _t[%u] = (as_type<float>(_b) >= 0.0f) ? _a : _c;\n", r);
                break;
            case SAD_S16:
            case SAD_S32:
                g_string_append_printf(s, "    _t[%u] = uint(abs(int(_a) - int(_b)) + int(_c));\n", r);
                break;
            default:
                e->ok = false;
                return;
            }
            if (is_f && in->sat) {
                g_string_append_printf(s, "    _t[%u] = sat_f(_t[%u]);\n", r, r);
            }
            g_string_append(s, "    }\n");
        }
        for (unsigned r = 0; r <= in->repeat; r++) {
            char buf[16];
            snprintf(buf, sizeof(buf), "_t[%u]", r);
            msl_emit_dst(e, in, r, buf, is_f);
        }
        g_string_append(s, "  }\n");
        break;
    }

    case 4: {
        g_string_append(s, "  { uint _t[4];\n");
        for (unsigned r = 0; r <= in->repeat; r++) {
            g_string_append(s, "    {\n");
            msl_emit_src(e, &in->src[0], r, 0, "_a");
            const char *fn = NULL;
            switch (in->opc) {
            case RCP:   fn = "1.0f / as_type<float>(_a)"; break;
            case RSQ:
            case HRSQ:  fn = "rsqrt(as_type<float>(_a))"; break;
            case LOG2:
            case HLOG2: fn = "log2(as_type<float>(_a))"; break;
            case EXP2:
            case HEXP2: fn = "exp2(as_type<float>(_a))"; break;
            case SIN:   fn = "sin(as_type<float>(_a))"; break;
            case COS:   fn = "cos(as_type<float>(_a))"; break;
            case SQRT:  fn = "sqrt(as_type<float>(_a))"; break;
            default:    e->ok = false; return;
            }
            g_string_append_printf(s, "    _t[%u] = as_type<uint>(%s);\n", r, fn);
            if (in->sat) {
                g_string_append_printf(s, "    _t[%u] = sat_f(_t[%u]);\n", r, r);
            }
            g_string_append(s, "    }\n");
        }
        for (unsigned r = 0; r <= in->repeat; r++) {
            char buf[16];
            snprintf(buf, sizeof(buf), "_t[%u]", r);
            msl_emit_dst(e, in, r, buf, true);
        }
        g_string_append(s, "  }\n");
        break;
    }

    case 5: {
        if (in->opc >= A6XX_TCINV) {
            break;
        }
        if (in->opc == A6XX_DSX || in->opc == A6XX_DSY ||
            in->opc == A6XX_DSXPP || in->opc == A6XX_DSYPP) {
            bool is_y = (in->opc == A6XX_DSY || in->opc == A6XX_DSYPP);
            g_string_append(s, "  { uint _t[4];\n");
            for (unsigned c = 0; c < 4; c++) {
                if (!(in->wrmask & BIT(c))) continue;
                A6xxSrc cs = in->src[0];
                cs.num += c;
                g_string_append(s, "    {\n");
                msl_emit_src(e, &cs, 0, 0, "_a");
                g_string_append_printf(s, "    _t[%u] = as_type<uint>(%s(as_type<float>(_a)));\n    }\n",
                                       c, is_y ? "dfdy" : "dfdx");
            }
            for (unsigned c = 0; c < 4; c++) {
                if (in->wrmask & BIT(c)) {
                    char buf[16];
                    snprintf(buf, sizeof(buf), "_t[%u]", c);
                    msl_emit_dst(e, in, c, buf, in->type == A6XX_F16 || in->type == A6XX_F32);
                }
            }
            g_string_append(s, "  }\n");
            break;
        }

        if (in->flags & (A6XX_TEX_3D | A6XX_TEX_ARRAY | A6XX_TEX_SHADOW | A6XX_TEX_OFFSET)) {
            e->ok = false;
            return;
        }
        bool bindless = false;
        uint8_t base = in->desc_base, tnum = in->tex, snum = in->samp;
        if (in->flags & A6XX_TEX_INDIRECT) {
            if (in->desc_mode == DESC_BINDLESS_IMM) {
                bindless = true;
                snum = extract32(in->samp, 0, 4);
                tnum = extract32(in->samp, 4, 4);
            } else {
                e->ok = false;
                return;
            }
        }
        bool need_samp = (in->opc == A6XX_SAM || in->opc == A6XX_SAMB ||
                          in->opc == A6XX_SAML ||
                          (in->opc >= A6XX_GATHER4R && in->opc <= A6XX_GATHER4A));
        int tid = msl_add_tex(e, bindless, base, tnum, snum, need_samp);
        bool whole = (in->opc <= A6XX_ISAMM || in->opc == A6XX_GETSIZE);
        bool out_f = (in->type == A6XX_F16 || in->type == A6XX_F32);

        g_string_append(s, "  {\n");
        A6xxSrc s0 = in->src[0], s1 = in->src[0];
        s1.num += 1;
        msl_emit_src(e, &s0, 0, whole ? 1 : 0, "_u");
        msl_emit_src(e, &s1, 0, whole ? 1 : 0, "_v");
        if (in->flags & A6XX_TEX_PROJ) {
            A6xxSrc sp = in->src[0];
            sp.num += 2;
            msl_emit_src(e, &sp, 0, 0, "_pw");
            g_string_append(s,
                "    float _invw = 1.0f / as_type<float>(_pw);\n"
                "    float2 _uv = float2(as_type<float>(_u) * _invw, as_type<float>(_v) * _invw);\n");
        } else if (!whole) {
            g_string_append(s, "    float2 _uv = float2(as_type<float>(_u), as_type<float>(_v));\n");
        }

        if (in->opc == A6XX_SAM) {
            g_string_append_printf(s, "    float4 _res = tex[%d].sample(samp[%d], _uv);\n", tid, tid);
        } else if (in->opc == A6XX_SAML) {
            msl_emit_src(e, &in->src[1], 0, 0, "_lod");
            g_string_append_printf(s, "    float4 _res = tex[%d].sample(samp[%d], _uv, level(as_type<float>(_lod)));\n", tid, tid);
        } else if (in->opc == A6XX_SAMB) {
            msl_emit_src(e, &in->src[1], 0, 0, "_bias");
            g_string_append_printf(s, "    float4 _res = tex[%d].sample(samp[%d], _uv, bias(as_type<float>(_bias)));\n", tid, tid);
        } else if (in->opc >= A6XX_GATHER4R && in->opc <= A6XX_GATHER4A) {
            const char *comp = in->opc == A6XX_GATHER4R ? "component::x" :
                               in->opc == A6XX_GATHER4G ? "component::y" :
                               in->opc == A6XX_GATHER4B ? "component::z" : "component::w";
            g_string_append_printf(s, "    float4 _res = tex[%d].gather(samp[%d], _uv, int2(0), %s);\n", tid, tid, comp);
        } else if (in->opc == A6XX_ISAM || in->opc == A6XX_ISAML || in->opc == A6XX_ISAMM) {
            if (in->opc == A6XX_ISAML) {
                msl_emit_src(e, &in->src[1], 0, 1, "_lod");
                g_string_append_printf(s,
                    "    uint _lv = min(_lod, tex[%d].get_num_mip_levels() - 1u);\n"
                    "    uint2 _ic = uint2(min(_u, max(tex[%d].get_width(_lv), 1u) - 1u), min(_v, max(tex[%d].get_height(_lv), 1u) - 1u));\n"
                    "    float4 _res = tex[%d].read(_ic, _lv);\n", tid, tid, tid, tid);
            } else {
                g_string_append_printf(s,
                    "    uint2 _ic = uint2(min(_u, max(tex[%d].get_width(), 1u) - 1u), min(_v, max(tex[%d].get_height(), 1u) - 1u));\n"
                    "    float4 _res = tex[%d].read(_ic, 0u);\n", tid, tid, tid);
            }
        } else if (in->opc == A6XX_GETSIZE || in->opc == A6XX_GETINFO) {
            g_string_append_printf(s,
                "    uint _lv = %s;\n"
                "    uint4 _ires = uint4(max(tex[%d].get_width(_lv), 1u), max(tex[%d].get_height(_lv), 1u), 1u, tex[%d].get_num_mip_levels());\n",
                in->opc == A6XX_GETSIZE ? "min(_u, tex[0].get_num_mip_levels() - 1u)" : "0u",
                tid, tid, tid);
            for (unsigned c = 0; c < 4; c++) {
                if (in->wrmask & BIT(c)) {
                    char buf[24];
                    snprintf(buf, sizeof(buf), "_ires[%u]", c);
                    msl_emit_dst(e, in, c, buf, false);
                }
            }
            g_string_append(s, "  }\n");
            break;
        } else {
            e->ok = false;
            return;
        }

        for (unsigned c = 0; c < 4; c++) {
            if (in->wrmask & BIT(c)) {
                char buf[32];
                if (out_f) {
                    snprintf(buf, sizeof(buf), "as_type<uint>(_res[%u])", c);
                } else {
                    snprintf(buf, sizeof(buf), "uint(_res[%u])", c);
                }
                msl_emit_dst(e, in, c, buf, in->type == A6XX_F16);
            }
        }
        g_string_append(s, "  }\n");
        break;
    }

    case 6: {
        if (in->opc == LDLV) {
            unsigned n = MIN(extract32(in->lo, 24, 8), 4u);
            unsigned base_v = extract32(in->lo, 1, 13);
            for (unsigned c = 0; c < n; c++) {
                char buf[80];
                snprintf(buf, sizeof(buf), "as_type<uint>(tri_var(tv, tmeta, u.num_var, %uu, 0u))",
                         (base_v + c) % A6XX_NUM_VARYINGS);
                msl_emit_dst(e, in, c, buf, false);
            }
        } else if (in->opc == LDC) {
            /* ldc.k only happens in preamble; regular ldc reads UBO */
            if (extract32(in->hi, 20, 2) == 3) {
                /* ldc.k outside preamble -> fallback */
                e->ok = false;
                return;
            }
            bool offset_imm = (in->lo & BIT(23)) != 0;
            bool num_imm = !extract32(in->lo, 6, 2);
            if (!num_imm) {
                e->ok = false;
                return;
            }
            bool bindless = (in->lo & BIT(8)) != 0;
            uint8_t base = bindless ? (extract32(in->lo, 1, 3) % A6XX_NUM_BINDLESS) : 0;
            uint8_t num = extract32(in->hi, 9, 8);
            unsigned offset = extract32(in->lo, 24, 8);
            unsigned comps = extract32(in->lo, 12, 2) + 1;
            unsigned first = extract32(in->lo, 9, 2);
            int uid = msl_add_ubo(e, bindless, base, num);

            g_string_append(s, "  { uint _off = ");
            if (offset_imm) {
                g_string_append_printf(s, "%uu;\n", offset * 4u + first);
            } else {
                msl_append_r(e, s, offset & 0xffu);
                g_string_append_printf(s, " * 4u + %uu;\n", first);
            }
            for (unsigned c = 0; c < comps; c++) {
                char buf[64];
                snprintf(buf, sizeof(buf), "ubo_read(ubos, ubo_info[%d], _off + %uu)", uid, c);
                msl_emit_dst(e, in, c, buf, false);
            }
            g_string_append(s, "  }\n");
        } else if (in->opc == GETSPID || in->opc == GETWID || in->opc == GETFIBERID) {
            msl_emit_dst(e, in, 0, "0u", false);
        } else {
            /* LDG / STG / unknown cat6 -> CPU fallback */
            e->ok = false;
        }
        break;
    }

    default:
        break; /* Barriers */
    }
}

static NSString *msl_compile_fs(MslEmit *e)
{
    const A6xxShader *sh = e->sh;
    const MetalPipeKey *k = e->key;
    GString *body = g_string_new(NULL);
    GString *hdr = g_string_new(NULL);

    e->s = body;
    e->ok = true;
    e->has_cf = false;
    e->has_rel_reg = false;
    memset(e->used_r, 0, sizeof(e->used_r));
    memset(e->used_hr, 0, sizeof(e->used_hr));
    e->shps_end = 0;

    /* First pass: detect preamble (SHPS..SHPE), control flow, and relative reg indexing */
    for (uint32_t i = 0; i < sh->count; i++) {
        const A6xxInstr *in = &sh->instr[i];
        if (in->cat == 0 && in->opc == OPC_SHPS && i == 0 && in->target > 0) {
            e->shps_end = (uint32_t)in->target;
            continue;
        }
        if (i < e->shps_end) {
            continue; /* Preamble runs on CPU */
        }
        if (in->cat == 0) {
            if (in->opc == OPC_JUMP || in->opc == OPC_BR || in->opc == OPC_BKT ||
                in->opc == OPC_PREDT || in->opc == OPC_PREDF ||
                in->opc == OPC_GETONE || in->opc == OPC_GETLAST) {
                e->has_cf = true;
            }
        }
        if (in->dst_rel) {
            e->has_rel_reg = true;
        }
        for (int s = 0; s < 3; s++) {
            if (in->src[s].kind == A6XX_SRC_REL_REG) {
                e->has_rel_reg = true;
            }
        }
    }

    /* Emit fragment shader prologue: setup inputs & SP_PS_INITIAL_TEX_LOAD */
    uint32_t id0 = k->prog_id0, id1 = k->prog_id1, id2 = k->prog_id2;
    const uint8_t persp[3] = {
        extract32(id1, 0, 8), extract32(id1, 16, 8), extract32(id2, 0, 8),
    };
    const uint8_t linear[3] = {
        extract32(id1, 8, 8), extract32(id1, 24, 8), extract32(id2, 8, 8),
    };
    for (int i = 0; i < 3; i++) {
        if (persp[i] < A6XX_REG_NONE) {
            g_string_append(body, "  ");
            msl_append_r(e, body, persp[i]);
            g_string_append(body, " = as_type<uint>(bc.y); ");
            msl_append_r(e, body, persp[i] + 1);
            g_string_append(body, " = as_type<uint>(bc.z);\n");
        }
        if (linear[i] < A6XX_REG_NONE) {
            g_string_append(body, "  ");
            msl_append_r(e, body, linear[i]);
            g_string_append(body, " = as_type<uint>(bcn.y); ");
            msl_append_r(e, body, linear[i] + 1);
            g_string_append(body, " = as_type<uint>(bcn.z);\n");
        }
    }

    /* SP_PS_INITIAL_TEX_LOAD prefetches */
    unsigned init_cnt = MIN(extract32(k->init_tex_cntl, 0, 3), 4u);
    for (unsigned i = 0; i < init_cnt; i++) {
        uint32_t cmd = k->init_tex_load[i];
        uint32_t idx = k->init_tex_idx[i];
        unsigned kind = extract32(cmd, 29, 3), loc = extract32(cmd, 0, 7);
        bool bindless = (cmd & BIT(28)) != 0;
        uint8_t tnum = bindless ? extract32(idx, 16, 4) : extract32(cmd, 11, 5);
        uint8_t snum = bindless ? extract32(idx, 0, 4) : extract32(cmd, 7, 4);
        uint8_t base = bindless ? extract32(cmd, 11, 5) : 0;
        int tid = msl_add_tex(e, bindless, base, tnum, snum, true);
        bool is_half = (cmd & BIT(26)) != 0;
        unsigned dst_reg = extract32(cmd, 16, 6);
        unsigned wmask = extract32(cmd, 22, 4);

        g_string_append_printf(body,
            "  {\n"
            "    float _pu = tri_var(tv, tmeta, u.num_var, %uu, 0u) + bc.y * tri_var(tv, tmeta, u.num_var, %uu, 1u) + bc.z * tri_var(tv, tmeta, u.num_var, %uu, 2u);\n"
            "    float _pv = tri_var(tv, tmeta, u.num_var, %uu, 0u) + bc.y * tri_var(tv, tmeta, u.num_var, %uu, 1u) + bc.z * tri_var(tv, tmeta, u.num_var, %uu, 2u);\n",
            loc % A6XX_NUM_VARYINGS, loc % A6XX_NUM_VARYINGS, loc % A6XX_NUM_VARYINGS,
            (loc + 1) % A6XX_NUM_VARYINGS, (loc + 1) % A6XX_NUM_VARYINGS, (loc + 1) % A6XX_NUM_VARYINGS);
        if (kind >= 2 && kind <= 5) {
            const char *comp = kind == 2 ? "component::x" : kind == 3 ? "component::y" :
                               kind == 4 ? "component::z" : "component::w";
            g_string_append_printf(body, "    float4 _pr = tex[%d].gather(samp[%d], float2(_pu, _pv), int2(0), %s);\n", tid, tid, comp);
        } else {
            g_string_append_printf(body, "    float4 _pr = tex[%d].sample(samp[%d], float2(_pu, _pv));\n", tid, tid);
        }
        for (unsigned c = 0; c < 4; c++) {
            if (wmask & BIT(c)) {
                char vbuf[32];
                snprintf(vbuf, sizeof(vbuf), "as_type<uint>(_pr[%u])", c);
                g_string_append(body, "    ");
                if (is_half) {
                    msl_append_h_set(e, body, dst_reg + c, vbuf, true);
                    g_string_append(body, "\n");
                } else {
                    msl_append_r(e, body, dst_reg + c);
                    g_string_append_printf(body, " = %s;\n", vbuf);
                }
            }
        }
        g_string_append(body, "  }\n");
    }

    if (extract32(id2, 16, 8) < A6XX_REG_NONE) {
        /* The place on the screen is an integer, in sixteenths of a pixel */
        unsigned rg = extract32(id2, 16, 8);
        g_string_append(body, "  ");
        msl_append_r(e, body, rg);
        g_string_append(body, " = uint(int(pos.x) + int(u.off_x)) * 16u + 8u;\n  ");
        msl_append_r(e, body, rg + 1);
        g_string_append(body, " = uint(int(pos.y) + int(u.off_y)) * 16u + 8u;\n");
    }
    if (extract32(id2, 24, 8) < A6XX_REG_NONE) {
        unsigned rg = extract32(id2, 24, 8);
        g_string_append(body, "  ");
        msl_append_r(e, body, rg);
        g_string_append(body, " = as_type<uint>(pos.z); ");
        msl_append_r(e, body, rg + 1);
        g_string_append(body, " = as_type<uint>(pos.w);\n");
    }
    if (extract32(id0, 24, 8) < A6XX_REG_NONE) {
        g_string_append(body, "  ");
        msl_append_r(e, body, extract32(id0, 24, 8));
        g_string_append(body, " = as_type<uint>(pos.w);\n");
    }
    if (extract32(id0, 0, 8) < A6XX_REG_NONE) {
        g_string_append(body, "  ");
        msl_append_h_set(e, body, extract32(id0, 0, 8), "tmeta.back ? 0xffffffffu : 0u", false);
        g_string_append(body, "\n");
    }
    if (extract32(id0, 8, 8) < A6XX_REG_NONE) {
        g_string_append(body, "  ");
        msl_append_h_set(e, body, extract32(id0, 8, 8), "0u", false);
        g_string_append(body, "\n");
    }
    if (extract32(id0, 16, 8) < A6XX_REG_NONE) {
        g_string_append(body, "  ");
        msl_append_r(e, body, extract32(id0, 16, 8));
        g_string_append(body, " = 1u;\n");
    }

    /* Emit instructions (skipping CPU-executed preamble 0..shps_end-1) */
    if (e->has_cf) {
        g_string_append_printf(body, "  uint pc = %uu; bool _done = false;\n", e->shps_end);
        g_string_append(body, "  for (uint _step = 0u; !_done && _step < 4096u; _step++) {\n");
        g_string_append(body, "    switch (pc) {\n");
        for (uint32_t i = e->shps_end; i < sh->count && e->ok; i++) {
            g_string_append_printf(body, "    case %uu: {\n", i);
            msl_emit_instr(e, i, &sh->instr[i]);
            if (!e->ok && !e->fail_reason) {
                e->fail_reason = "instr";
                e->fail_cat = sh->instr[i].cat;
                e->fail_opc = sh->instr[i].opc;
                e->fail_extra = (sh->instr[i].flags << 8) | sh->instr[i].desc_mode;
            }
            const A6xxInstr *in = &sh->instr[i];
            bool is_term = (in->cat == 0 && (in->opc == OPC_END || in->opc == OPC_JUMP ||
                            in->opc == OPC_BR || in->opc == OPC_BKT ||
                            in->opc == OPC_PREDT || in->opc == OPC_PREDF ||
                            in->opc == OPC_SHPS));
            if (!is_term) {
                g_string_append_printf(body, "      pc = %uu; break;\n", i + 1);
            }
            g_string_append(body, "    }\n");
        }
        g_string_append(body, "    default: _done = true; break;\n    }\n  }\n");
    } else {
        for (uint32_t i = e->shps_end; i < sh->count && e->ok; i++) {
            if (sh->instr[i].cat == 0 && sh->instr[i].opc == OPC_END) {
                break;
            }
            msl_emit_instr(e, i, &sh->instr[i]);
            if (!e->ok && !e->fail_reason) {
                e->fail_reason = "instr";
                e->fail_cat = sh->instr[i].cat;
                e->fail_opc = sh->instr[i].opc;
                e->fail_extra = (sh->instr[i].flags << 8) | sh->instr[i].desc_mode;
            }
        }
    }

    if (!e->ok) {
        g_string_free(body, TRUE);
        g_string_free(hdr, TRUE);
        return nil;
    }

    /* Emit fragment outputs */
    g_string_append(body, "  FragOut out;\n");
    unsigned out_cnt = k->dual_color ? 1u : k->num_targets;
    for (unsigned t = 0; t < out_cnt; t++) {
        uint8_t rg = k->rt[t].regid;
        bool hf = k->rt[t].half != 0;
        if (rg >= A6XX_REG_NONE) {
            g_string_append_printf(body, "  out.c%u = float4(0.0f);\n", t);
            continue;
        }
        g_string_append_printf(body, "  out.c%u = float4(", t);
        for (int c = 0; c < 4; c++) {
            g_string_append(body, "as_type<float>(");
            if (hf) {
                msl_append_h_get(e, body, (rg + c) & 0xff, true);
            } else {
                msl_append_r(e, body, (rg + c) & 0xff);
            }
            g_string_append_printf(body, ")%s", c < 3 ? ", " : "");
        }
        g_string_append(body, ");\n");
        if (k->rt[t].fmt == A6XX_FMT_A8) {
            g_string_append_printf(body, "  out.c%u = float4(out.c%u.a, 0.0f, 0.0f, 1.0f);\n", t, t);
        }
    }
    if (k->dual_color && k->num_targets >= 2) {
        uint8_t rg = k->rt[1].regid;
        bool hf = k->rt[1].half != 0;
        g_string_append(body, "  out.c0_1 = float4(");
        for (int c = 0; c < 4; c++) {
            g_string_append(body, "as_type<float>(");
            if (hf) {
                msl_append_h_get(e, body, (rg + c) & 0xff, true);
            } else {
                msl_append_r(e, body, (rg + c) & 0xff);
            }
            g_string_append_printf(body, ")%s", c < 3 ? ", " : "");
        }
        g_string_append(body, ");\n");
    }
    if (k->rb_ps_out_cntl & OUTPUT_DEPTH) {
        unsigned num = extract32(k->ps_out_cntl, 8, 8);
        g_string_append(body, "  out.depth = as_type<float>(");
        msl_append_r(e, body, num & 0xff);
        g_string_append(body, ");\n");
    }
    g_string_append(body, "  return out;\n}\n");

    /* Build header + helpers + FragOut + signature */
    g_string_append(hdr,
        "#include <metal_stdlib>\n"
        "using namespace metal;\n"
        "struct DrawUniforms { int off_x; int off_y; uint num_var; uint pad; };\n"
        "struct TriMeta { uint var_off; uint back; };\n"
        "struct UboInfo { uint word_off; uint word_len; };\n"
        "static inline uint rget_mh(uint rv, uint hi, int is_f) {\n"
        "  uint v = (rv >> (hi * 16u)) & 0xffffu;\n"
        "  return is_f ? as_type<uint>(float(as_type<half>(ushort(v)))) : v;\n"
        "}\n"
        "static inline uint rset_mh(uint rv, uint hi, uint val, int is_f) {\n"
        "  ushort h = is_f ? as_type<ushort>(half(as_type<float>(val))) : ushort(val & 0xffffu);\n"
        "  uint sh = hi * 16u;\n"
        "  return (rv & ~(0xffffu << sh)) | (uint(h) << sh);\n"
        "}\n"
        "static inline uint rget_sh(ushort hv, int is_f) {\n"
        "  return is_f ? as_type<uint>(float(as_type<half>(hv))) : uint(hv);\n"
        "}\n"
        "static inline ushort rset_sh(uint val, int is_f) {\n"
        "  return is_f ? as_type<ushort>(half(as_type<float>(val))) : ushort(val & 0xffffu);\n"
        "}\n"
        "static inline uint rget_h(thread uint *r, thread ushort *hr, uint idx, int merged, int is_f) {\n"
        "  uint v = merged ? ((r[idx >> 1] >> ((idx & 1u) * 16u)) & 0xffffu) : uint(hr[idx & 127u]);\n"
        "  return is_f ? as_type<uint>(float(as_type<half>(ushort(v)))) : v;\n"
        "}\n"
        "static inline void rset_h(thread uint *r, thread ushort *hr, uint idx, uint val, int merged, int is_f) {\n"
        "  ushort h = is_f ? as_type<ushort>(half(as_type<float>(val))) : ushort(val & 0xffffu);\n"
        "  if (merged) {\n"
        "    uint sh = (idx & 1u) * 16u;\n"
        "    r[idx >> 1] = (r[idx >> 1] & ~(0xffffu << sh)) | (uint(h) << sh);\n"
        "  } else {\n"
        "    hr[idx & 127u] = h;\n"
        "  }\n"
        "}\n"
        "static inline uint sat_f(uint u) {\n"
        "  float f = as_type<float>(u);\n"
        "  return as_type<uint>((f > 0.0f) ? min(f, 1.0f) : 0.0f);\n"
        "}\n"
        "static inline float tri_var(const device float *tv, TriMeta tm, uint nvar, uint vi, uint slot) {\n"
        "  return (vi < nvar) ? tv[tm.var_off + slot * nvar + vi] : 0.0f;\n"
        "}\n"
        "static inline uint ubo_read(const device uint *ubos, UboInfo info, uint w) {\n"
        "  return (w < info.word_len) ? ubos[info.word_off + w] : 0u;\n"
        "}\n"
        "struct FragOut {\n");
    for (unsigned t = 0; t < out_cnt; t++) {
        g_string_append_printf(hdr, "  float4 c%u [[color(%u)]];\n", t, t);
    }
    if (k->dual_color && k->num_targets >= 2) {
        g_string_append(hdr, "  float4 c0_1 [[color(0), index(1)]];\n");
    }
    if (k->rb_ps_out_cntl & OUTPUT_DEPTH) {
        g_string_append(hdr, "  float depth [[depth(any)]];\n");
    }
    g_string_append(hdr,
        "};\n"
        "fragment FragOut a6xx_fs(\n"
        "    float4 pos [[position]],\n"
        "    float3 bc [[barycentric_coord]],\n"
        "    float3 bcn [[barycentric_coord, center_no_perspective]],\n"
        "    uint pid [[primitive_id]],\n"
        "    constant uint *c [[buffer(0)]],\n"
        "    constant DrawUniforms &u [[buffer(1)]],\n"
        "    const device float *tv [[buffer(2)]],\n"
        "    const device TriMeta *metas [[buffer(3)]],\n"
        "    const device uint *ubos [[buffer(4)]],\n"
        "    constant UboInfo *ubo_info [[buffer(5)]]");
    if (e->num_tex > 0) {
        g_string_append_printf(hdr,
            ",\n    array<texture2d<float>, %u> tex [[texture(0)]],\n"
            "    array<sampler, %u> samp [[sampler(0)]]",
            e->num_tex, e->num_tex);
    }
    g_string_append(hdr, ") {\n");
    if (!e->has_rel_reg) {
        for (uint32_t i = 0; i < 256; i++) {
            if (e->used_r[i]) {
                g_string_append_printf(hdr, "  uint r%u = 0u;\n", i);
            }
        }
        if (!sh->merged) {
            for (uint32_t i = 0; i < 128; i++) {
                if (e->used_hr[i]) {
                    g_string_append_printf(hdr, "  ushort h%u = 0u;\n", i);
                }
            }
        }
    } else {
        g_string_append(hdr, "  uint r[256] = { 0 };\n  ushort hr[128] = { 0 };\n");
    }
    g_string_append(hdr, "  TriMeta tmeta = metas[pid];\n");
    g_string_append_len(hdr, body->str, body->len);

    NSString *src = [NSString stringWithUTF8String:hdr->str];
    g_string_free(body, TRUE);
    g_string_free(hdr, TRUE);
    return src;
}

/* ---- Pipeline & DepthStencil State Caches ---- */

static uint64_t fnv1a_words(const uint32_t *w, uint32_t n)
{
    uint64_t h = 14695981039346656037ULL;
    for (uint32_t i = 0; i < n; i++) {
        h ^= w[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static MetalPipeEntry *metal_get_pipeline(MsmA6xxGfx *g, MsmA6xxMetal *m,
                                          const A6xxMetalDraw *d)
{
    MetalPipeKey key;
    memset(&key, 0, sizeof(key));
    key.fs_hash = d->fs ? fnv1a_words(d->fs->code, d->fs->words) : 0;
    key.fs_words = d->fs ? d->fs->words : 0;
    key.prog_id0 = g->regs[SP_REG_PROG_ID_0];
    key.prog_id1 = g->regs[SP_REG_PROG_ID_1];
    key.prog_id2 = g->regs[SP_REG_PROG_ID_2];
    key.ps_out_cntl = g->regs[SP_PS_OUTPUT_CNTL];
    key.rb_ps_out_cntl = g->regs[RB_PS_OUTPUT_CNTL];
    key.init_tex_cntl = g->regs[SP_PS_INITIAL_TEX_LOAD_CNTL];
    for (int i = 0; i < 4; i++) {
        key.init_tex_load[i] = g->regs[SP_PS_INITIAL_TEX_LOAD(i)];
        key.init_tex_idx[i] = g->regs[SP_PS_INITIAL_TEX_INDEX(i)];
    }
    key.branch_consts = a6xx_branch_constants(g, A6XX_FS);
    key.num_targets = d->num_targets;
    key.samples = d->samples;
    key.dual_color = d->dual_color ? 1 : 0;
    key.fs_merged = (d->fs && d->fs->merged) ? 1 : 0;
    key.fs_disable = (g->regs[RB_RENDER_CNTL] & RENDER_FS_DISABLE) ? 1 : 0;
    if ((d->depth_control & DEPTH_TEST) || (d->stencil_control & STENCIL_ENABLE)) {
        key.depth_fmt = d->depth->fmt;
        key.has_stencil = (d->depth->fmt == A6XX_FMT_Z24S8) ? 1 : 0;
    }
    for (unsigned i = 0; i < d->num_targets; i++) {
        key.rt[i].fmt = d->target[i].s->fmt;
        key.rt[i].srgb = d->target[i].s->srgb ? 1 : 0;
        key.rt[i].regid = d->target[i].regid;
        key.rt[i].half = d->target[i].half ? 1 : 0;
        key.rt[i].control = d->target[i].control;
        key.rt[i].blend = d->target[i].blend;
    }

    uint32_t kh = (uint32_t)(fnv1a_words((const uint32_t *)&key, sizeof(key) / 4) %
                             METAL_MAX_PIPELINES);
    for (uint32_t step = 0; step < 16; step++) {
        MetalPipeEntry *e = &m->pipes[(kh + step) % METAL_MAX_PIPELINES];
        if (e->used && memcmp(&e->key, &key, sizeof(key)) == 0) {
            return e->failed ? NULL : e;
        }
        if (!e->used) {
            kh = (kh + step) % METAL_MAX_PIPELINES;
            break;
        }
    }
    MetalPipeEntry *e = &m->pipes[kh];
    if (e->used) {
        [e->pso release];
        e->pso = nil;
    }
    memset(e, 0, sizeof(*e));
    e->used = true;
    e->key = key;

    MTLRenderPipelineDescriptor *pd = [[MTLRenderPipelineDescriptor alloc] init];
    pd.vertexFunction = m->vs_func;
    pd.rasterSampleCount = d->samples;

    id<MTLLibrary> fs_lib = nil;
    id<MTLFunction> fs_fn = nil;
    int64_t t_pc0 = metal_now_ns();
    if (!key.fs_disable) {
        MslEmit em;
        memset(&em, 0, sizeof(em));
        em.sh = d->fs;
        em.key = &key;
        NSString *msl = msl_compile_fs(&em);
        if (!msl) {
            if (m->log_msl_fail < 20) {
                m->log_msl_fail++;
                MLOG("msl_emit_fail: reason=%s cat=%u opc=%u extra=0x%x tex=%u ubo=%u",
                     em.fail_reason ? em.fail_reason : "limit",
                     em.fail_cat, em.fail_opc, em.fail_extra, em.num_tex, em.num_ubo);
            }
            e->failed = true;
            [pd release];
            return NULL;
        }
        NSError *err = nil;
        fs_lib = [m->dev newLibraryWithSource:msl options:nil error:&err];
        if (!fs_lib) {
            MLOG("MSL compile failed: %s", err ? [[err localizedDescription] UTF8String] : "?");
            e->failed = true;
            [pd release];
            return NULL;
        }
        fs_fn = [fs_lib newFunctionWithName:@"a6xx_fs"];
        pd.fragmentFunction = fs_fn;
        if (em.has_cf) {
            m->cf_pipes++;
        }
        e->num_tex = em.num_tex;
        memcpy(e->tex, em.tex, sizeof(em.tex));
        e->num_ubo = em.num_ubo;
        memcpy(e->ubo, em.ubo, sizeof(em.ubo));
    }

    unsigned out_cnt = d->dual_color ? 1u : d->num_targets;
    for (unsigned i = 0; i < out_cnt; i++) {
        MTLPixelFormat pf = a6xx_fmt_to_mtl_rt(key.rt[i].fmt, key.rt[i].srgb != 0);
        if (pf == MTLPixelFormatInvalid) {
            if (m->log_pipe_fail < 20) {
                m->log_pipe_fail++;
                MLOG("pipe_fail: rt[%u] fmt=0x%02x srgb=%u", i, key.rt[i].fmt, key.rt[i].srgb);
            }
            e->failed = true;
            goto fail;
        }
        MTLRenderPipelineColorAttachmentDescriptor *ca = pd.colorAttachments[i];
        ca.pixelFormat = pf;
        unsigned wmask = RB_MRT_COMPONENTS(key.rt[i].control);
        if (key.rt[i].fmt == A6XX_FMT_A8) {
            ca.writeMask = (wmask & 8) ? MTLColorWriteMaskRed : MTLColorWriteMaskNone;
        } else {
            MTLColorWriteMask cm = MTLColorWriteMaskNone;
            if (wmask & 1) cm |= MTLColorWriteMaskRed;
            if (wmask & 2) cm |= MTLColorWriteMaskGreen;
            if (wmask & 4) cm |= MTLColorWriteMaskBlue;
            if ((wmask & 8) && key.rt[i].fmt != A6XX_FMT_RGBX8) cm |= MTLColorWriteMaskAlpha;
            ca.writeMask = cm;
        }
        if (key.rt[i].control & RB_MRT_BLEND) {
            uint32_t bv = key.rt[i].blend;
            MTLBlendFactor srgb_f, drgb_f, sa_f, da_f;
            bool rgb_en = (key.rt[i].control & BIT(0)) != 0;
            bool a_en = (key.rt[i].control & BIT(1)) != 0;
            if (rgb_en) {
                if (!a6xx_blend_factor_to_mtl(extract32(bv, 0, 5), &srgb_f) ||
                    !a6xx_blend_factor_to_mtl(extract32(bv, 8, 5), &drgb_f)) {
                    e->failed = true;
                    goto fail;
                }
            } else {
                srgb_f = MTLBlendFactorOne; drgb_f = MTLBlendFactorZero;
            }
            if (a_en) {
                if (!a6xx_blend_factor_to_mtl(extract32(bv, 16, 5), &sa_f) ||
                    !a6xx_blend_factor_to_mtl(extract32(bv, 24, 5), &da_f)) {
                    e->failed = true;
                    goto fail;
                }
            } else {
                sa_f = MTLBlendFactorOne; da_f = MTLBlendFactorZero;
            }
            ca.blendingEnabled = YES;
            ca.sourceRGBBlendFactor = srgb_f;
            ca.destinationRGBBlendFactor = drgb_f;
            ca.rgbBlendOperation = rgb_en ? a6xx_blend_op_to_mtl(extract32(bv, 5, 3))
                                          : MTLBlendOperationAdd;
            ca.sourceAlphaBlendFactor = sa_f;
            ca.destinationAlphaBlendFactor = da_f;
            ca.alphaBlendOperation = a_en ? a6xx_blend_op_to_mtl(extract32(bv, 21, 3))
                                          : MTLBlendOperationAdd;
        }
    }
    if (key.depth_fmt) {
        MTLPixelFormat df = a6xx_depth_to_mtl(key.depth_fmt);
        if (df == MTLPixelFormatInvalid) {
            if (m->log_pipe_fail < 20) {
                m->log_pipe_fail++;
                MLOG("pipe_fail: depth_fmt=0x%02x", key.depth_fmt);
            }
            e->failed = true;
            goto fail;
        }
        pd.depthAttachmentPixelFormat = df;
        if (df == MTLPixelFormatDepth32Float_Stencil8) {
            pd.stencilAttachmentPixelFormat = df;
        }
    }

    NSError *perr = nil;
    e->pso = [m->dev newRenderPipelineStateWithDescriptor:pd error:&perr];
    if (t_pc0) m->ns_pipe_compile += (uint64_t)(metal_now_ns() - t_pc0);
    if (!e->pso) {
        MLOG("PSO create failed: %s", perr ? [[perr localizedDescription] UTF8String] : "?");
        e->failed = true;
    } else {
        m->pipe_compiles++;
    }
fail:
    [fs_fn release];
    [fs_lib release];
    [pd release];
    return e->failed ? NULL : e;
}

static id<MTLDepthStencilState> metal_get_ds_state(MsmA6xxGfx *g, MsmA6xxMetal *m,
                                                   uint32_t dcntl, uint32_t scntl)
{
    uint32_t smask = g->regs[RB_STENCIL_MASK];
    uint32_t swmask = g->regs[RB_STENCIL_WRITE_MASK];
    int free_idx = -1;
    for (int i = 0; i < METAL_MAX_DS_STATES; i++) {
        MetalDsEntry *e = &m->ds_cache[i];
        if (e->used && e->depth_cntl == dcntl && e->stencil_cntl == scntl &&
            e->stencil_mask == smask && e->stencil_wmask == swmask) {
            return e->state;
        }
        if (!e->used && free_idx < 0) {
            free_idx = i;
        }
    }
    if (free_idx < 0) {
        free_idx = 0;
        [m->ds_cache[0].state release];
    }

    MTLDepthStencilDescriptor *dd = [[MTLDepthStencilDescriptor alloc] init];
    if (dcntl & DEPTH_TEST) {
        dd.depthCompareFunction = a6xx_cmp_to_mtl(DEPTH_FUNC(dcntl));
        dd.depthWriteEnabled = (dcntl & DEPTH_WRITE) != 0;
    } else {
        dd.depthCompareFunction = MTLCompareFunctionAlways;
        dd.depthWriteEnabled = NO;
    }
    if (scntl & STENCIL_ENABLE) {
        MTLStencilDescriptor *f = [[MTLStencilDescriptor alloc] init];
        f.stencilCompareFunction = a6xx_cmp_to_mtl(extract32(scntl, 8, 3));
        f.stencilFailureOperation = a6xx_stencil_op_to_mtl(extract32(scntl, 11, 3));
        f.depthStencilPassOperation = a6xx_stencil_op_to_mtl(extract32(scntl, 14, 3));
        f.depthFailureOperation = a6xx_stencil_op_to_mtl(extract32(scntl, 17, 3));
        f.readMask = extract32(smask, 0, 8);
        f.writeMask = extract32(swmask, 0, 8);
        dd.frontFaceStencil = f;
        if (scntl & STENCIL_ENABLE_BF) {
            MTLStencilDescriptor *b = [[MTLStencilDescriptor alloc] init];
            b.stencilCompareFunction = a6xx_cmp_to_mtl(extract32(scntl, 20, 3));
            b.stencilFailureOperation = a6xx_stencil_op_to_mtl(extract32(scntl, 23, 3));
            b.depthStencilPassOperation = a6xx_stencil_op_to_mtl(extract32(scntl, 26, 3));
            b.depthFailureOperation = a6xx_stencil_op_to_mtl(extract32(scntl, 29, 3));
            b.readMask = extract32(smask, 8, 8);
            b.writeMask = extract32(swmask, 8, 8);
            dd.backFaceStencil = b;
            [b release];
        } else {
            dd.backFaceStencil = f;
        }
        [f release];
    }
    id<MTLDepthStencilState> st = [m->dev newDepthStencilStateWithDescriptor:dd];
    [dd release];

    m->ds_cache[free_idx] = (MetalDsEntry){
        .used = true, .depth_cntl = dcntl, .stencil_cntl = scntl,
        .stencil_mask = smask, .stencil_wmask = swmask, .state = st,
    };
    return st;
}

/* ---- Main Metal Draw Entry Point ---- */

bool a6xx_metal_draw(MsmA6xxGfx *g, const A6xxMetalDraw *d,
                     const A6xxMetalTri *tris, uint32_t n_tris,
                     const float *tri_vars, uint32_t var_floats)
{
    MsmA6xxMetal *m = g->metal;
    if (!m) {
        return false;
    }
    if (n_tris == 0) {
        m->draws_culled++;
        return true;
    }
    /* Currently accelerate GMEM tiled rendering (the 99% Android path) */
    if (!d->gmem) {
        m->draws_cpu++;
        return false;
    }
    /* Unsupported fixed-function edge cases fall back cleanly to CPU */
    if (g->regs[RB_ALPHA_TEST_CNTL] & ALPHA_TEST) {
        m->fb_alpha++;
        m->draws_cpu++;
        return false;
    }
    if (d->samples > 1 && (g->regs[RB_PS_OUTPUT_CNTL] & OUTPUT_SAMPLE_MASK)) {
        m->fb_smask++;
        m->draws_cpu++;
        return false;
    }
    unsigned out_cnt = d->dual_color ? 1u : d->num_targets;
    for (unsigned i = 0; i < out_cnt; i++) {
        if ((d->target[i].control & RB_MRT_ROP_ENABLE) &&
            RB_MRT_ROP(d->target[i].control) != 12) {
            m->fb_rop++;
            m->draws_cpu++;
            return false;
        }
    }

    int64_t td0 = metal_now_ns();
    @autoreleasepool {
        /* 1. Compile or fetch render pipeline state */
        MetalPipeEntry *pe = metal_get_pipeline(g, m, d);
        if (!pe) {
            m->fb_pipe++;
            m->draws_cpu++;
            return false;
        }

        /* 2. Resolve GMEM slots for color targets and depth/stencil */
        MetalGmemSlot *rts[8] = { NULL };
        uint8_t rt_srgb[8] = { 0 };
        for (unsigned i = 0; i < out_cnt; i++) {
            rts[i] = metal_get_gmem_slot(m, (uint32_t)d->target[i].s->base,
                                         d->bin_w, d->bin_h, d->target[i].s->fmt,
                                         d->samples, false);
            if (!rts[i]) {
                m->fb_gmem++;
                m->draws_cpu++;
                return false;
            }
            if (rts[i]->dirty_on_cpu && !metal_upload_gmem_slot(g, m, rts[i])) {
                m->fb_dirty_cpu++;
                m->draws_cpu++;
                return false;
            }
            rt_srgb[i] = d->target[i].s->srgb ? 1 : 0;
        }
        MetalGmemSlot *ds_slot = NULL;
        if ((d->depth_control & DEPTH_TEST) || (d->stencil_control & STENCIL_ENABLE)) {
            if ((d->stencil_control & STENCIL_ENABLE) &&
                (d->stencil->base != d->depth->base || d->stencil->fmt != d->depth->fmt)) {
                /* Separate stencil buffer: fallback */
                m->fb_sep_stencil++;
                m->draws_cpu++;
                return false;
            }
            ds_slot = metal_get_gmem_slot(m, (uint32_t)d->depth->base,
                                          d->bin_w, d->bin_h, d->depth->fmt,
                                          d->samples, true);
            if (!ds_slot) {
                m->fb_gmem++;
                m->draws_cpu++;
                return false;
            }
            if (ds_slot->dirty_on_cpu && !metal_upload_gmem_slot(g, m, ds_slot)) {
                m->fb_dirty_cpu++;
                m->draws_cpu++;
                return false;
            }
        }

        /* 3. Resolve & upload textures + samplers BEFORE opening render encoder */
        id<MTLTexture> bound_tex[METAL_MAX_TEX_BINDINGS];
        id<MTLSamplerState> bound_samp[METAL_MAX_TEX_BINDINGS];
        for (unsigned i = 0; i < pe->num_tex; i++) {
            const MetalTexBind *tb = &pe->tex[i];
            uint32_t tdesc[A6XX_TEX_WORDS];
            uint32_t sdesc[A6XX_SAMP_WORDS];
            if (tb->bindless) {
                uint64_t b = a6xx_bindless_base(g, A6XX_FS, tb->desc_base % A6XX_NUM_BINDLESS);
                a6xx_read_bytes(g, b + (uint64_t)tb->tex_num * A6XX_TEX_WORDS * 4,
                                tdesc, sizeof(tdesc));
                a6xx_read_bytes(g, b + (uint64_t)tb->samp_num * A6XX_TEX_WORDS * 4,
                                sdesc, sizeof(sdesc));
            } else {
                memcpy(tdesc, g->tex[A6XX_FS][tb->tex_num % A6XX_NUM_TEXTURES], sizeof(tdesc));
                memcpy(sdesc, g->samp[A6XX_FS][tb->samp_num % A6XX_NUM_SAMPLERS], sizeof(sdesc));
            }
            bound_tex[i] = metal_get_texture(g, m, tdesc);
            if (!bound_tex[i]) {
                m->fb_tex++;
                m->draws_cpu++;
                return false;
            }
            bound_samp[i] = tb->need_samp ? metal_get_sampler(g, m, sdesc) : m->dummy_samp;
        }

        /* 4. Allocate dynamic buffers (verts, consts, tri_vars, tri_metas, UBOs) */
        uint32_t v_bytes = n_tris * 3 * sizeof(float) * 4;
        uint32_t c_bytes = A6XX_NUM_CONSTS * sizeof(uint32_t);
        uint32_t tv_bytes = MAX(var_floats, 1u) * sizeof(float);
        uint32_t tm_bytes = n_tris * sizeof(uint32_t) * 2;
        uint32_t ubo_words_total = 0;
        uint64_t ubo_addrs[METAL_MAX_UBO_BINDINGS] = { 0 };
        uint32_t ubo_wlen[METAL_MAX_UBO_BINDINGS] = { 0 };
        for (unsigned i = 0; i < pe->num_ubo; i++) {
            const MetalUboBind *ub = &pe->ubo[i];
            uint32_t lo = 0, hi = 0;
            if (ub->bindless) {
                uint64_t b = a6xx_bindless_base(g, A6XX_FS, ub->desc_base % A6XX_NUM_BINDLESS) +
                             (uint64_t)ub->ubo_num * 4ULL * A6XX_TEX_WORDS;
                lo = a6xx_read32(g, b);
                hi = a6xx_read32(g, b + 4);
            } else if (ub->ubo_num < A6XX_NUM_UBOS) {
                lo = g->ubo[A6XX_FS][ub->ubo_num][0];
                hi = g->ubo[A6XX_FS][ub->ubo_num][1];
            }
            ubo_addrs[i] = ((uint64_t)extract32(hi, 0, 17) << 32) | lo;
            ubo_wlen[i] = MIN(extract32(hi, 17, 15) * 4u, 16384u);
            ubo_words_total += ubo_wlen[i];
        }
        uint32_t ubo_bytes = MAX(ubo_words_total, 1u) * sizeof(uint32_t);
        uint32_t need = v_bytes + c_bytes + tv_bytes + tm_bytes + ubo_bytes + 1024;
        if (m->data_off + need > METAL_RING_SIZE) {
            a6xx_metal_flush(g);
            if (need > METAL_RING_SIZE) {
                m->fb_ring++;
                m->draws_cpu++;
                return false;
            }
        }
        uint32_t v_off = ring_alloc(&m->data_off, METAL_RING_SIZE, v_bytes, 16);
        uint32_t c_off = ring_alloc(&m->data_off, METAL_RING_SIZE, c_bytes, 16);
        uint32_t tv_off = ring_alloc(&m->data_off, METAL_RING_SIZE, tv_bytes, 16);
        uint32_t tm_off = ring_alloc(&m->data_off, METAL_RING_SIZE, tm_bytes, 16);
        uint32_t ubo_off = ring_alloc(&m->data_off, METAL_RING_SIZE, ubo_bytes, 16);

        uint8_t *dbase = (uint8_t *)[m->data_buf contents];
        float *vp = (float *)(dbase + v_off);
        uint32_t *tmp = (uint32_t *)(dbase + tm_off);
        float inv_w = 2.0f / (float)d->bin_w;
        float inv_h = 2.0f / (float)d->bin_h;
        for (uint32_t ti = 0; ti < n_tris; ti++) {
            const A6xxMetalTri *tr = &tris[ti];
            for (int k = 0; k < 3; k++) {
                float w = (tr->iw[k] > 1e-12f && isfinite(1.0f / tr->iw[k]))
                          ? (1.0f / tr->iw[k]) : 1.0f;
                float ndc_x = ((tr->x[k] + 0.5f - (float)d->offset_x) * inv_w) - 1.0f;
                float ndc_y = 1.0f - ((tr->y[k] + 0.5f - (float)d->offset_y) * inv_h);
                float ndc_z = tr->z[k] + tr->z_offset;
                *vp++ = ndc_x * w;
                *vp++ = ndc_y * w;
                *vp++ = ndc_z * w;
                *vp++ = w;
            }
            *tmp++ = tr->var_off;
            *tmp++ = tr->back;
        }
        memcpy(dbase + c_off, g->consts[A6XX_FS], c_bytes);
        if (var_floats > 0) {
            memcpy(dbase + tv_off, tri_vars, var_floats * sizeof(float));
        }
        struct { uint32_t word_off, word_len; } ubo_info[METAL_MAX_UBO_BINDINGS] = {{0}};
        uint32_t uw = 0;
        uint32_t *ubop = (uint32_t *)(dbase + ubo_off);
        for (unsigned i = 0; i < pe->num_ubo; i++) {
            ubo_info[i].word_off = uw;
            ubo_info[i].word_len = ubo_wlen[i];
            if (ubo_wlen[i] > 0) {
                a6xx_read_bytes(g, ubo_addrs[i], ubop + uw, ubo_wlen[i] * 4);
                uw += ubo_wlen[i];
            }
        }

        /* 5. Open or reuse the tile's MTLRenderCommandEncoder */
        bool same_pass = (m->enc != nil && m->enc_num_rt == out_cnt &&
                          m->enc_ds == ds_slot && m->enc_off_x == d->offset_x &&
                          m->enc_off_y == d->offset_y && m->enc_bin_w == d->bin_w &&
                          m->enc_bin_h == d->bin_h && m->enc_samples == d->samples);
        for (unsigned i = 0; same_pass && i < out_cnt; i++) {
            if (m->enc_rt[i] != rts[i] || m->enc_rt_srgb[i] != rt_srgb[i] ||
                rts[i]->has_clear) {
                same_pass = false;
            }
        }
        if (same_pass && ds_slot && (ds_slot->has_clear || ds_slot->has_clear_stencil)) {
            same_pass = false;
        }

        if (!same_pass) {
            metal_end_encoder(m);
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            for (unsigned i = 0; i < out_cnt; i++) {
                MetalGmemSlot *s = rts[i];
                id<MTLTexture> t = (rt_srgb[i] && s->srgb_view) ? s->srgb_view : s->tex;
                rpd.colorAttachments[i].texture = t;
                rpd.colorAttachments[i].storeAction = MTLStoreActionStore;
                if (s->has_clear) {
                    rpd.colorAttachments[i].loadAction = MTLLoadActionClear;
                    rpd.colorAttachments[i].clearColor = MTLClearColorMake(
                        s->clear_rgba[0], s->clear_rgba[1],
                        s->clear_rgba[2], s->clear_rgba[3]);
                    s->has_clear = false;
                } else {
                    rpd.colorAttachments[i].loadAction = MTLLoadActionLoad;
                }
                s->dirty_on_gpu = true;
                metal_activate_gmem_slot(m, s, d->offset_x, d->offset_y);
                m->enc_rt[i] = s;
                m->enc_rt_srgb[i] = rt_srgb[i];
            }
            if (ds_slot) {
                rpd.depthAttachment.texture = ds_slot->tex;
                rpd.depthAttachment.storeAction = MTLStoreActionStore;
                if (ds_slot->has_clear) {
                    rpd.depthAttachment.loadAction = MTLLoadActionClear;
                    rpd.depthAttachment.clearDepth = ds_slot->clear_depth;
                } else {
                    rpd.depthAttachment.loadAction = MTLLoadActionLoad;
                }
                if (ds_slot->pix_fmt == MTLPixelFormatDepth32Float_Stencil8) {
                    rpd.stencilAttachment.texture = ds_slot->tex;
                    rpd.stencilAttachment.storeAction = MTLStoreActionStore;
                    if (ds_slot->has_clear_stencil) {
                        rpd.stencilAttachment.loadAction = MTLLoadActionClear;
                        rpd.stencilAttachment.clearStencil = ds_slot->clear_stencil;
                    } else {
                        rpd.stencilAttachment.loadAction = MTLLoadActionLoad;
                    }
                }
                ds_slot->has_clear = false;
                ds_slot->has_clear_stencil = false;
                ds_slot->dirty_on_gpu = true;
                metal_activate_gmem_slot(m, ds_slot, d->offset_x, d->offset_y);
            }
            m->enc = [[metal_get_cmd(m) renderCommandEncoderWithDescriptor:rpd] retain];
            m->enc_num_rt = out_cnt;
            m->enc_ds = ds_slot;
            m->enc_off_x = d->offset_x;
            m->enc_off_y = d->offset_y;
            m->enc_bin_w = d->bin_w;
            m->enc_bin_h = d->bin_h;
            m->enc_samples = d->samples;
        }

        /* 6. Encode draw state & primitives */
        [m->enc setRenderPipelineState:pe->pso];
        [m->enc setCullMode:MTLCullModeNone];
        MTLViewport vp_m = { 0.0, 0.0, (double)d->bin_w, (double)d->bin_h, 0.0, 1.0 };
        [m->enc setViewport:vp_m];
        MTLScissorRect sc = {
            (NSUInteger)MAX(d->x0 - d->offset_x, 0),
            (NSUInteger)MAX(d->y0 - d->offset_y, 0),
            (NSUInteger)MIN(d->x1 - d->x0, (int)d->bin_w - MAX(d->x0 - d->offset_x, 0)),
            (NSUInteger)MIN(d->y1 - d->y0, (int)d->bin_h - MAX(d->y0 - d->offset_y, 0)),
        };
        if (sc.width == 0 || sc.height == 0) {
            m->draws_culled++;
            return true;
        }
        [m->enc setScissorRect:sc];
        [m->enc setBlendColorRed:d->blend_color[0] green:d->blend_color[1]
                            blue:d->blend_color[2] alpha:d->blend_color[3]];
        if (ds_slot) {
            id<MTLDepthStencilState> ds = metal_get_ds_state(g, m, d->depth_control,
                                                             d->stencil_control);
            [m->enc setDepthStencilState:ds];
            if (d->stencil_control & STENCIL_ENABLE) {
                uint32_t sref = g->regs[RB_STENCIL_REF_CNTL];
                [m->enc setStencilFrontReferenceValue:extract32(sref, 0, 8)
                                   backReferenceValue:extract32(sref, (d->stencil_control & STENCIL_ENABLE_BF) ? 8 : 0, 8)];
            }
        }

        struct { int32_t off_x, off_y; uint32_t num_var, pad; } du = {
            d->offset_x, d->offset_y, d->num_var, 0
        };
        [m->enc setVertexBuffer:m->data_buf offset:v_off atIndex:0];
        [m->enc setFragmentBuffer:m->data_buf offset:c_off atIndex:0];
        [m->enc setFragmentBytes:&du length:sizeof(du) atIndex:1];
        [m->enc setFragmentBuffer:m->data_buf offset:tv_off atIndex:2];
        [m->enc setFragmentBuffer:m->data_buf offset:tm_off atIndex:3];
        [m->enc setFragmentBuffer:m->data_buf offset:ubo_off atIndex:4];
        [m->enc setFragmentBytes:ubo_info length:sizeof(ubo_info) atIndex:5];
        for (unsigned i = 0; i < pe->num_tex; i++) {
            [m->enc setFragmentTexture:bound_tex[i] atIndex:i];
            [m->enc setFragmentSamplerState:bound_samp[i] atIndex:i];
        }
        [m->enc drawPrimitives:MTLPrimitiveTypeTriangle
                   vertexStart:0
                   vertexCount:n_tris * 3];

        m->draws_gpu++;
        if (td0) m->ns_draw_total += (uint64_t)(metal_now_ns() - td0);
        if (((m->draws_gpu + m->draws_cpu) & 1023) == 0) {
            MLOG("progress: gpu=%" PRIu64 " culled=%" PRIu64 " cpu=%" PRIu64
                 " sysmem=%" PRIu64 " blit_gpu=%" PRIu64 " blit_cpu=%" PRIu64 "(sol=%" PRIu64 " gdst=%" PRIu64 " gsrc=%" PRIu64 " r2r=%" PRIu64 ")"
                 " res_gpu=%" PRIu64 " res_cpu=%" PRIu64 " pipes=%" PRIu64,
                 m->draws_gpu, m->draws_culled, m->draws_cpu,
                 m->draws_sysmem, m->blits_gpu, m->blits_cpu,
                 m->blit_solid, m->blit_gmem_dst, m->blit_gmem_src, m->blit_ram2ram,
                 m->resolves_gpu, m->resolves_cpu, m->pipe_compiles);
            MLOG("  fb: draw(a=%" PRIu64 " sm=%" PRIu64 " rop=%" PRIu64
                 " pipe=%" PRIu64 " gmem=%" PRIu64 " sep=%" PRIu64
                 " tex=%" PRIu64 " ring=%" PRIu64 " dcpu=%" PRIu64 ")"
                 " res(cm=%" PRIu64 " ld=%" PRIu64 " dp=%" PRIu64
                 " sl=%" PRIu64 " sub=%" PRIu64 " cln=%" PRIu64
                 " dcpu=%" PRIu64 ")",
                 m->fb_alpha, m->fb_smask, m->fb_rop, m->fb_pipe, m->fb_gmem,
                 m->fb_sep_stencil, m->fb_tex, m->fb_ring, m->fb_dirty_cpu,
                 m->res_fb_cmask, m->res_fb_load, m->res_fb_depth, m->res_fb_slot,
                 m->res_fb_subclear, m->res_fb_clean, m->res_fb_dirty_cpu);
            MLOG("  ms: draw=%" PRIu64 " flush=%" PRIu64 "(n=%" PRIu64 " inv=%" PRIu64 " ovl=%" PRIu64 " gpu_ms=%" PRIu64 " max_us=%" PRIu64 " cf=%" PRIu64 ")"
                 " wb=%" PRIu64 " tex=%" PRIu64 "(h=%" PRIu64 "/m=%" PRIu64 ") comp=%" PRIu64
                 " sync=%" PRIu64 " cpu_blit=%" PRIu64 " cpu_vs=%" PRIu64 " cpu_draw=%" PRIu64,
                 m->ns_draw_total / 1000000, m->ns_flush_wait / 1000000,
                 m->flushes, m->fl_inval, m->fl_overlap,
                 m->ns_gpu_exec / 1000000, m->max_cmd_gpu_us, m->cf_pipes,
                 m->ns_writeback / 1000000, m->ns_tex_upload / 1000000,
                 m->tex_hits, m->tex_misses, m->ns_pipe_compile / 1000000,
                 m->ns_sync_all / 1000000, m->ns_cpu_blit / 1000000,
                 m->ns_cpu_vs / 1000000, m->ns_cpu_draw / 1000000);
        }
        return true;
    }
}

/* ---- Init / Destroy ---- */

bool a6xx_metal_enabled(MsmA6xxGfx *g)
{
    return g->metal != NULL;
}

void a6xx_metal_init(MsmA6xxGfx *g)
{
    const char *env = getenv("FP4_METAL");
    if (env && strcmp(env, "0") == 0) {
        return;
    }
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev || ![dev supportsShaderBarycentricCoordinates]) {
            MLOG("Metal unavailable or lacks shader barycentric coordinates");
            [dev release];
            return;
        }
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:[NSString stringWithUTF8String:UTIL_MSL]
                                               options:nil error:&err];
        if (!lib) {
            MLOG("Failed to compile util MSL: %s",
                 err ? [[err localizedDescription] UTF8String] : "?");
            [dev release];
            return;
        }

        MsmA6xxMetal *m = g_new0(MsmA6xxMetal, 1);
        m->dev = dev;
        m->queue = [dev newCommandQueue];
        m->util_lib = lib;
        m->vs_func = [lib newFunctionWithName:@"a6xx_vs"];
        m->clear_vs_func = [lib newFunctionWithName:@"a6xx_clear_vs"];
        m->clear_fs_func = [lib newFunctionWithName:@"a6xx_clear_fs"];

        id<MTLFunction> f_untile = [lib newFunctionWithName:@"a6xx_untile_buf"];
        id<MTLFunction> f_yuv = [lib newFunctionWithName:@"a6xx_yuv_to_rgba"];
        id<MTLFunction> f_scol = [lib newFunctionWithName:@"a6xx_store_color"];
        id<MTLFunction> f_smsaa = [lib newFunctionWithName:@"a6xx_store_msaa"];
        id<MTLFunction> f_rmsaa = [lib newFunctionWithName:@"a6xx_readback_msaa"];
        id<MTLFunction> f_sz = [lib newFunctionWithName:@"a6xx_store_z24s8"];
        m->untile_pso = [dev newComputePipelineStateWithFunction:f_untile error:&err];
        m->yuv_pso = [dev newComputePipelineStateWithFunction:f_yuv error:&err];
        m->store_color_pso = [dev newComputePipelineStateWithFunction:f_scol error:&err];
        m->store_msaa_pso = [dev newComputePipelineStateWithFunction:f_smsaa error:&err];
        m->readback_msaa_pso = [dev newComputePipelineStateWithFunction:f_rmsaa error:&err];
        m->store_z24s8_pso = [dev newComputePipelineStateWithFunction:f_sz error:&err];
        [f_untile release];
        [f_yuv release];
        [f_scol release];
        [f_smsaa release];
        [f_rmsaa release];
        [f_sz release];

        if (!m->vs_func || !m->clear_vs_func || !m->clear_fs_func ||
            !m->untile_pso || !m->yuv_pso ||
            !m->store_color_pso || !m->store_msaa_pso || !m->readback_msaa_pso ||
            !m->store_z24s8_pso) {
            MLOG("Failed to build Metal utility pipelines");
            g->metal = m;
            a6xx_metal_destroy(g);
            return;
        }

        m->data_buf = [dev newBufferWithLength:METAL_RING_SIZE options:MTLResourceStorageModeShared];
        m->wb_buf = [dev newBufferWithLength:METAL_WB_SIZE options:MTLResourceStorageModeShared];
        m->up_buf = [dev newBufferWithLength:METAL_UPLOAD_SIZE options:MTLResourceStorageModeShared];

        MTLTextureDescriptor *dtd = [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                         width:1 height:1 mipmapped:NO];
        m->dummy_tex = [dev newTextureWithDescriptor:dtd];
        MTLSamplerDescriptor *dsd = [[MTLSamplerDescriptor alloc] init];
        m->dummy_samp = [dev newSamplerStateWithDescriptor:dsd];
        [dsd release];

        g->metal = m;
        info_report("msm-a6xx: Metal hardware acceleration enabled on %s",
                    [[dev name] UTF8String]);
    }
}

void a6xx_metal_destroy(MsmA6xxGfx *g)
{
    MsmA6xxMetal *m = g->metal;
    if (!m) {
        return;
    }
    a6xx_metal_flush(g);
    MLOG("stats: gpu_draws=%" PRIu64 " culled=%" PRIu64 " cpu_draws=%" PRIu64
         " sysmem=%" PRIu64 " blits=%" PRIu64
         " gpu_res=%" PRIu64 " cpu_res=%" PRIu64
         " flushes=%" PRIu64 " pipes=%" PRIu64
         " tex_hit=%" PRIu64 " tex_miss=%" PRIu64 " tex_inval=%" PRIu64,
         m->draws_gpu, m->draws_culled, m->draws_cpu,
         m->draws_sysmem, m->blits_cpu,
         m->resolves_gpu, m->resolves_cpu, m->flushes, m->pipe_compiles,
         m->tex_hits, m->tex_misses, m->tex_inval);
    MLOG("fallbacks: draw(alpha=%" PRIu64 " smask=%" PRIu64 " rop=%" PRIu64
         " pipe=%" PRIu64 " gmem=%" PRIu64 " sep_st=%" PRIu64
         " tex=%" PRIu64 " ring=%" PRIu64 " dirty_cpu=%" PRIu64 ")"
         " res(cmask=%" PRIu64 " load=%" PRIu64 " depth=%" PRIu64
         " slot=%" PRIu64 " subclr=%" PRIu64 " clean=%" PRIu64
         " ring=%" PRIu64 " dirty_cpu=%" PRIu64 ")",
         m->fb_alpha, m->fb_smask, m->fb_rop, m->fb_pipe, m->fb_gmem,
         m->fb_sep_stencil, m->fb_tex, m->fb_ring, m->fb_dirty_cpu,
         m->res_fb_cmask, m->res_fb_load, m->res_fb_depth, m->res_fb_slot,
         m->res_fb_subclear, m->res_fb_clean, m->res_fb_ring, m->res_fb_dirty_cpu);
    MLOG("timing_ms: draw_total=%" PRIu64 " flush_wait=%" PRIu64
         " writeback=%" PRIu64 " tex_upload=%" PRIu64
         " pipe_compile=%" PRIu64 " sync_all=%" PRIu64,
         m->ns_draw_total / 1000000, m->ns_flush_wait / 1000000,
         m->ns_writeback / 1000000, m->ns_tex_upload / 1000000,
         m->ns_pipe_compile / 1000000, m->ns_sync_all / 1000000);
    @autoreleasepool {
        for (int i = 0; i < METAL_MAX_GMEM_SLOTS; i++) {
            [m->gmem[i].srgb_view release];
            [m->gmem[i].stencil_view release];
            [m->gmem[i].tex release];
        }
        for (int i = 0; i < METAL_MAX_PIPELINES; i++) {
            [m->pipes[i].pso release];
        }
        for (int i = 0; i < METAL_MAX_TEXTURES; i++) {
            [m->tex_cache[i].tex release];
        }
        for (int i = 0; i < METAL_MAX_SAMPLERS; i++) {
            [m->samp_cache[i].samp release];
        }
        for (int i = 0; i < METAL_MAX_DS_STATES; i++) {
            [m->ds_cache[i].state release];
        }
        for (int i = 0; i < METAL_MAX_CLEAR_PSOS; i++) {
            [m->clear_psos[i].pso release];
        }
        [m->dummy_tex release];
        [m->dummy_samp release];
        [m->data_buf release];
        [m->wb_buf release];
        [m->up_buf release];
        [m->untile_pso release];
        [m->yuv_pso release];
        [m->store_color_pso release];
        [m->store_msaa_pso release];
        [m->readback_msaa_pso release];
        [m->store_z24s8_pso release];
        [m->vs_func release];
        [m->clear_vs_func release];
        [m->clear_fs_func release];
        [m->util_lib release];
        [m->queue release];
        [m->dev release];
    }
    g_free(m);
    g->metal = NULL;
}

/*
 * Qualcomm Adreno 619 graphics processor: OpenGL hardware backend
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Does on the computer's graphics card what msm_a6xx_metal.m does on a Mac, and
 * provides the same functions. It needs OpenGL 4.5 and EGL, without a window.
 * In WSL that is Mesa's d3d12 driver, which reaches the card of the Windows PC.
 *
 * Triangles arrive here after clipping. The fragment shader is translated from
 * the phone's own; what it cannot do or what this file cannot, the software
 * renderer does (functions then return false).
 *
 * Pictures in the internal memory (GMEM) live in textures, the "slots". What
 * is copied from there to the phone's memory arrives at the next flush.
 *
 * FP4_GL=0 in the environment switches this off, FP4_GL=force also accepts a
 * driver that only uses the processor, FP4_GL_LOG=1 prints what happens.
 */

#include "qemu/osdep.h"
#include <math.h>
#include <dlfcn.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/glcorearb.h>
#include "qemu/bswap.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "msm_a6xx_internal.h"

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

#define MAX_TEX_BINDINGS        16
#define MAX_UBO_BINDINGS        8
#define MAX_SLOTS               16
#define MAX_PROGRAMS            1024
#define MAX_TEXTURES            512
#define TPL1_GFX_BORDER_COLOR_BASE 0xb302
#define BORDER_COLOR_SIZE       128
#define TEX_PROBES              8
#define MAX_SAMPLERS            256
#define MAX_FBOS                64
#define MAX_WRITEBACKS          256
#define MAX_TS_WRITES           256
#define MAX_DEAD                256
#define DATA_SIZE               (32 * MiB)
#define WB_SIZE                 (32 * MiB)
#define UPLOAD_SIZE             (64 * MiB)
#define ZS_SIZE                 (2 * A6XX_GMEM_SIZE)
/* Enough for every offset alignment that OpenGL may ask for */
#define ALIGNMENT               256

#define GL_FUNCS(F)                                                            \
    F(ATTACHSHADER, AttachShader) F(BINDBUFFER, BindBuffer)                    \
    F(BINDBUFFERBASE, BindBufferBase)                                          \
    F(BINDBUFFERRANGE, BindBufferRange) F(BINDFRAMEBUFFER, BindFramebuffer)    \
    F(BINDIMAGETEXTURE, BindImageTexture) F(BINDSAMPLER, BindSampler)          \
    F(BINDTEXTUREUNIT, BindTextureUnit) F(BINDVERTEXARRAY, BindVertexArray)    \
    F(BLENDCOLOR, BlendColor)                                                  \
    F(BLENDEQUATIONSEPARATEI, BlendEquationSeparatei)                          \
    F(BLENDFUNCSEPARATEI, BlendFuncSeparatei)                                  \
    F(BLITNAMEDFRAMEBUFFER, BlitNamedFramebuffer)                              \
    F(CHECKNAMEDFRAMEBUFFERSTATUS, CheckNamedFramebufferStatus)                \
    F(CLEARNAMEDFRAMEBUFFERFV, ClearNamedFramebufferfv)                        \
    F(CLEARNAMEDFRAMEBUFFERIV, ClearNamedFramebufferiv)                        \
    F(CLIENTWAITSYNC, ClientWaitSync) F(CLIPCONTROL, ClipControl)              \
    F(COLORMASKI, ColorMaski) F(COMPILESHADER, CompileShader)                  \
    F(COPYNAMEDBUFFERSUBDATA, CopyNamedBufferSubData)                          \
    F(CREATEBUFFERS, CreateBuffers) F(CREATEFRAMEBUFFERS, CreateFramebuffers)  \
    F(CREATEPROGRAM, CreateProgram) F(CREATESAMPLERS, CreateSamplers)          \
    F(CREATESHADER, CreateShader) F(CREATETEXTURES, CreateTextures)            \
    F(CREATEVERTEXARRAYS, CreateVertexArrays)                                  \
    F(DEBUGMESSAGECALLBACK, DebugMessageCallback)                              \
    F(DELETEFRAMEBUFFERS, DeleteFramebuffers)                                  \
    F(DELETEPROGRAM, DeleteProgram) F(DELETESAMPLERS, DeleteSamplers)          \
    F(DELETESHADER, DeleteShader) F(DELETESYNC, DeleteSync)                    \
    F(DELETETEXTURES, DeleteTextures) F(DEPTHFUNC, DepthFunc)                  \
    F(DEPTHMASK, DepthMask) F(DISABLE, Disable) F(DISABLEI, Disablei)          \
    F(DISPATCHCOMPUTE, DispatchCompute) F(DRAWARRAYS, DrawArrays)              \
    F(ENABLE, Enable) F(ENABLEI, Enablei)                                      \
    F(ENABLEVERTEXARRAYATTRIB, EnableVertexArrayAttrib)                        \
    F(PIXELSTOREI, PixelStorei) F(TEXTURESUBIMAGE2D, TextureSubImage2D)        \
    F(FENCESYNC, FenceSync) F(FINISH, Finish)                                  \
    F(GETTEXTUREIMAGE, GetTextureImage)                                        \
    F(GETERROR, GetError)                              \
    F(GETINTEGERV, GetIntegerv) F(GETPROGRAMINFOLOG, GetProgramInfoLog)        \
    F(GETPROGRAMIV, GetProgramiv) F(GETSHADERINFOLOG, GetShaderInfoLog)        \
    F(GETSHADERIV, GetShaderiv) F(GETSTRING, GetString) F(LINKPROGRAM, LinkProgram)                        \
    F(MAPNAMEDBUFFERRANGE, MapNamedBufferRange)                                \
    F(MEMORYBARRIER, MemoryBarrier) F(NAMEDBUFFERSTORAGE, NamedBufferStorage)  \
    F(GENTEXTURES, GenTextures)                                                \
    F(NAMEDFRAMEBUFFERDRAWBUFFERS, NamedFramebufferDrawBuffers)                \
    F(NAMEDFRAMEBUFFERTEXTURE, NamedFramebufferTexture)                        \
    F(SAMPLERPARAMETERF, SamplerParameterf)                                    \
    F(SAMPLERPARAMETERFV, SamplerParameterfv)                                  \
    F(SAMPLERPARAMETERI, SamplerParameteri) F(SCISSOR, Scissor)                \
    F(SHADERSOURCE, ShaderSource) F(STENCILFUNC, StencilFunc)                  \
    F(STENCILMASK, StencilMask) F(STENCILOP, StencilOp)                        \
    F(TEXTUREPARAMETERI, TextureParameteri)                                    \
    F(TEXTUREPARAMETERIV, TextureParameteriv)                                  \
    F(TEXTURESTORAGE2D, TextureStorage2D)                                      \
    F(TEXTURESTORAGE2DMULTISAMPLE, TextureStorage2DMultisample)                \
    F(TEXTUREVIEW, TextureView) F(UNIFORM1UIV, Uniform1uiv)                    \
    F(UNMAPNAMEDBUFFER, UnmapNamedBuffer) F(USEPROGRAM, UseProgram)            \
    F(VERTEXARRAYATTRIBBINDING, VertexArrayAttribBinding)                      \
    F(VERTEXARRAYATTRIBFORMAT, VertexArrayAttribFormat)                        \
    F(VERTEXARRAYATTRIBIFORMAT, VertexArrayAttribIFormat)                      \
    F(VERTEXARRAYVERTEXBUFFER, VertexArrayVertexBuffer)                        \
    F(VIEWPORT, Viewport)

#define MEMBER(type, name) PFNGL##type##PROC name;
static struct {
    GL_FUNCS(MEMBER)
} gl;

static bool log_on;

#define GLOG(fmt, ...) do {                                                    \
    if (log_on) {                                                              \
        fprintf(stderr, "a6xx-gl: " fmt "\n", ##__VA_ARGS__);                  \
    }                                                                          \
} while (0)

/* Textures and uniform buffers that a translated shader uses */
typedef struct GlTexBind {
    bool bindless;
    uint8_t desc_base;
    uint8_t tex_num;
    uint8_t samp_num;
    bool need_samp;
} GlTexBind;

typedef struct GlUboBind {
    bool bindless;
    uint8_t desc_base;
    uint8_t ubo_num;
} GlUboBind;

/* All that the text of a translated shader depends on */
typedef struct GlProgKey {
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
    uint8_t dual_color;
    uint8_t fs_merged;
    uint8_t fs_disable;
    struct {
        uint8_t fmt;
        uint8_t regid;
        uint8_t half;
        uint8_t pad;
    } rt[8];
} GlProgKey;

typedef struct GlProgram {
    bool used;
    GlProgKey key;
    GLuint name;                /* 0 if it could not be translated */
    uint8_t num_tex;
    GlTexBind tex[MAX_TEX_BINDINGS];
    uint8_t num_ubo;
    GlUboBind ubo[MAX_UBO_BINDINGS];
} GlProgram;

/* A picture in GMEM */
typedef struct GlSlot {
    bool valid;
    uint32_t gmem_base;
    uint32_t bin_w;
    uint32_t bin_h;
    uint8_t fmt;
    uint8_t samples;
    bool is_depth;
    bool has_stencil;
    GLuint tex;
    GLuint srgb_view;
    bool filled;                /* The texture has what GMEM should contain */
    bool dirty_on_gpu;          /* And g->gmem does not have it yet */
    bool dirty_on_cpu;          /* The other way round */
    bool has_clear;             /* To be cleared before anything else */
    bool has_clear_stencil;
    int last_off_x;
    int last_off_y;
    bool has_last_off;
    uint64_t use_seq;
    float clear_rgba[4];
    float clear_depth;
    uint32_t clear_stencil;
} GlSlot;

typedef struct GlFbo {
    GLuint name;
    GLuint color[8];
    GLuint depth;
} GlFbo;

/*
 * A texture of the phone. When its memory may have changed, it is "stale":
 * at the next use a hash of the memory tells whether it really has.
 */
typedef struct GlTexture {
    bool used;
    bool stale;
    uint32_t desc[A6XX_TEX_WORDS];
    GLuint name;
    uint32_t width;
    uint32_t height;
    uint64_t addr_start;
    uint64_t addr_end;
    uint64_t hash;
    uint64_t use_seq;
} GlTexture;

typedef struct GlSampler {
    bool used;
    uint32_t words[A6XX_SAMP_WORDS];
    float border[4];
    GLuint name;
} GlSampler;

/* What the next flush writes to the phone's memory */
typedef struct GlWriteback {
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
} GlWriteback;

typedef struct GlGmemSync {
    GlSlot *slot;
    uint32_t wb_off;
    uint32_t bytes;
} GlGmemSync;

typedef struct StoreParams {
    uint32_t x0, y0, w, h;
    uint32_t cpp, swap, fmt, row_bytes;
    uint32_t samples, mean, tiled_pack, nbx;
    uint32_t shift_x, shift_y, to_srgb, rem_off;
    uint32_t w_blk, rem_row, all_samples, slot_w;
} StoreParams;

typedef struct LoadParams {
    uint32_t dst_x, dst_y, w, h;
    uint32_t pitch, cpp, shift_x, shift_y;
    uint32_t banks, tiled, swap, pad;
} LoadParams;

typedef struct YuvParams {
    uint32_t w, h, planes, tiled;
    uint32_t y_pitch, y_sx, y_sy, y_banks;
    uint32_t c_pitch, c_sx, c_sy, c_banks;
    uint32_t c_cpp, u_off, v_off, pad;
} YuvParams;

typedef struct DrawUniforms {
    int32_t info[4];            /* Offset of the section, number of varyings */
    uint32_t ubo[MAX_UBO_BINDINGS][4];
    float tex_scale[MAX_TEX_BINDINGS][4];
} DrawUniforms;

typedef struct GlVertex {
    float pos[4];
    uint32_t var_off;
    uint32_t back;
} GlVertex;

typedef struct MsmA6xxMetal {
    EGLDisplay display;
    EGLContext context;
    EGLBoolean (*make_current)(EGLDisplay, EGLSurface, EGLSurface, EGLContext);
    EGLBoolean (*bind_api)(EGLenum);
    EGLBoolean (*destroy_context)(EGLDisplay, EGLContext);
    EGLBoolean (*terminate)(EGLDisplay);
    bool current;               /* In the thread that uses it */
    GLuint vertex_shader;
    GLuint no_fragments;        /* A program without a fragment shader */
    GLuint store[3];            /* One sample, several, depth and stencil */
    GLuint load[5];             /* For 1, 2, 4, 8 and 16 bytes */
    GLuint yuv;
    GLuint vao;
    GLuint empty_sampler;

    GLuint data_buf, up_buf, wb_buf, read_buf, zs_buf;
    uint8_t *data, *up;
    uint32_t data_off, up_off, wb_off;
    bool pending;               /* Commands since the last flush */

    GlSlot slot[MAX_SLOTS];
    GlFbo fbo[MAX_FBOS];
    unsigned next_fbo;
    GlProgram program[MAX_PROGRAMS];
    GHashTable *by_text;        /* The same program for the same GLSL */
    GlTexture texture[MAX_TEXTURES];
    GlSampler sampler[MAX_SAMPLERS];
    unsigned next_sampler;
    GLuint dead[MAX_DEAD];      /* Textures that a draw may still use */
    unsigned num_dead;
    uint64_t use_seq;

    GlWriteback wbs[MAX_WRITEBACKS];
    uint32_t num_wbs;
    struct {
        uint64_t addr;
        uint32_t val;
    } ts_writes[MAX_TS_WRITES];
    uint32_t num_ts_writes;

    struct {
        uint64_t draws, cpu_draws, resolves, cpu_resolves, blits, cpu_blits;
        uint64_t flushes, compiles, tex_hits, tex_same, tex_loads;
        int64_t next_log;
        uint64_t ns_wait, ns_write, ns_tex, ns_compile, ns_sync, ns_draw;
        uint64_t why[16];
    } stat;
} MsmA6xxMetal;

enum {
    WHY_ALPHA, WHY_SAMPLE_MASK, WHY_ROP, WHY_SHADER, WHY_SLOT, WHY_STENCIL,
    WHY_TEXTURE, WHY_SPACE, WHY_CPU_DATA, WHY_CLEAR_MASK, WHY_LOAD,
    WHY_DEPTH_STORE, WHY_UNTOUCHED,
};

/* Shaders of this file */

static const char vs_text[] =
"#version 450\n"
"layout(location = 0) in vec4 pos;\n"
"layout(location = 1) in uvec2 meta;\n"
"layout(location = 0) smooth out vec3 bc;\n"
"layout(location = 1) noperspective out vec3 bcn;\n"
"layout(location = 2) flat out uvec2 tri;\n"
"void main() {\n"
"  int k = gl_VertexID % 3;\n"
"  bc = bcn = vec3(k == 0, k == 1, k == 2);\n"
"  tri = meta;\n"
"  gl_Position = pos;\n"
"}\n";

/* For the translated shaders; NUM_TEX comes first, then USE_ARRAYS */
static const char fs_header[] =
"layout(location = 0) smooth in vec3 bc;\n"
"layout(location = 1) noperspective in vec3 bcn;\n"
"layout(location = 2) flat in uvec2 tri;\n"
"layout(std140, binding = 0) uniform Consts { uvec4 consts[512]; };\n"
"layout(std140, binding = 1) uniform Draw {\n"
"  ivec4 draw_info; uvec4 ubo_info[8]; vec4 tex_scale[16];\n"
"};\n"
"layout(std430, binding = 0) readonly buffer Vars { float tri_vars[]; };\n"
"layout(std430, binding = 1) readonly buffer Ubos { uint ubo_words[]; };\n"
"layout(binding = 0) uniform sampler2D tex[NUM_TEX];\n"
"#define C(i) consts[(i) >> 2][(i) & 3u]\n"
"#define asf(V) uintBitsToFloat(V)\n"
"#define asu(V) floatBitsToUint(V)\n"
"#define s16(V) bitfieldExtract(int(V), 0, 16)\n"
"#define s8(V) bitfieldExtract(int(V), 0, 8)\n"
"#define h2f(V) asu(unpackHalf2x16(V).x)\n"
"#define f2h(V) packHalf2x16(vec2(asf(V), 0.0))\n"
"#define clz(V) uint(31 - findMSB(V))\n"
"#define tri_back tri.y\n"
"uint rget_mh(uint rv, uint hi, int is_f) {\n"
"  uint v = (rv >> (hi * 16u)) & 0xffffu;\n"
"  return is_f != 0 ? h2f(v) : v;\n"
"}\n"
"uint to_half(uint val, int is_f) {\n"
"  return is_f != 0 ? f2h(val) : val & 0xffffu;\n"
"}\n"
"uint rset_mh(uint rv, uint hi, uint val, int is_f) {\n"
"  uint sh = hi * 16u;\n"
"  return (rv & ~(0xffffu << sh)) | (to_half(val, is_f) << sh);\n"
"}\n"
"uint rget_sh(uint hv, int is_f) { return is_f != 0 ? h2f(hv) : hv; }\n"
"#define rset_sh(val, is_f) to_half(val, is_f)\n"
"#ifdef USE_ARRAYS\n"
"uint r[256];\n"
"uint hr[128];\n"
"uint rget_h(uint idx, int merged, int is_f) {\n"
"  uint v = merged != 0 ? (r[idx >> 1] >> ((idx & 1u) * 16u)) & 0xffffu\n"
"                       : hr[idx & 127u];\n"
"  return is_f != 0 ? h2f(v) : v;\n"
"}\n"
"void rset_h(uint idx, uint val, int merged, int is_f) {\n"
"  if (merged != 0) {\n"
"    r[idx >> 1] = rset_mh(r[idx >> 1], idx & 1u, val, is_f);\n"
"  } else {\n"
"    hr[idx & 127u] = to_half(val, is_f);\n"
"  }\n"
"}\n"
"#endif\n"
"uint sat_f(uint u) {\n"
"  float f = asf(u);\n"
"  return asu(f > 0.0 ? min(f, 1.0) : 0.0);\n"
"}\n"
"float round_away(float f) { return sign(f) * floor(abs(f) + 0.5); }\n"
"uint add_sat16(int a, int b) { return uint(clamp(a + b, -32768, 32767)); }\n"
"uint sub_sat16(int a, int b) { return uint(clamp(a - b, -32768, 32767)); }\n"
"uint add_sat32(int a, int b) {\n"
"  int s = a + b;\n"
"  return ((a ^ s) & (b ^ s)) < 0 ? (a < 0 ? 0x80000000u : 0x7fffffffu)\n"
"                                 : uint(s);\n"
"}\n"
"uint sub_sat32(int a, int b) {\n"
"  int s = a - b;\n"
"  return ((a ^ b) & (a ^ s)) < 0 ? (a < 0 ? 0x80000000u : 0x7fffffffu)\n"
"                                 : uint(s);\n"
"}\n"
"float tri_var(uint vi, uint slot) {\n"
"  uint n = uint(draw_info.z);\n"
"  return vi < n ? tri_vars[tri.x + slot * n + vi] : 0.0;\n"
"}\n"
"uint ubo_read(int i, uint w) {\n"
"  return w < ubo_info[i].y ? ubo_words[ubo_info[i].x + w] : 0u;\n"
"}\n"
"vec4 tex_fetch(sampler2D t, uint u, uint v, uint lod) {\n"
"  int l = int(min(lod, uint(textureQueryLevels(t) - 1)));\n"
"  uvec2 last = uvec2(textureSize(t, l) - 1);\n"
"  return texelFetch(t, ivec2(min(uvec2(u, v), last)), l);\n"
"}\n"
"uvec4 tex_dims(sampler2D t, uint lod) {\n"
"  int n = textureQueryLevels(t);\n"
"  return uvec4(textureSize(t, int(min(lod, uint(n - 1)))), 1, n);\n"
"}\n"
"#define tex_read(i, u, v, l) tex_fetch(tex[i], u, v, l)\n"
"#define tex_size(i, l) tex_dims(tex[i], l)\n";

static const char tile_text[] =
"uint tile_pixel(uint x, uint y) {\n"
"  return (x & 1u) | ((y & 1u) << 1) | ((x & 2u) << 1) | ((y & 2u) << 2) |\n"
"         ((x & 0x1cu) << 2) | ((y & 4u) << 5);\n"
"}\n"
"uint tile_off(uint x, uint y, uint pitch, uint cpp, uint sx, uint sy,\n"
"              uint banks) {\n"
"  uint bx = x >> sx, by = y >> sy;\n"
"  uint pixel = tile_pixel(x & ((1u << sx) - 1u), y & ((1u << sy) - 1u));\n"
"  uint block = ((bx & 1u) * 7u) ^ (cpp < 16u ? (bx & 2u) : 0u) ^\n"
"               ((bx >> 1) << 3) ^ ((by & 1u) * 6u) ^\n"
"               (((by >> 1) & 1u) * 3u) ^ (((by >> 2) & banks) << 5);\n"
"  return (by >> 2) * (pitch << (sy + 2u)) + ((block << 8) | (pixel * cpp));\n"
"}\n";

/* From memory to a texture, whose bytes stay as they are; FORMAT comes first */
static const char load_text[] =
"layout(local_size_x = 8, local_size_y = 8) in;\n"
"layout(std430, binding = 0) readonly buffer Src { uint src[]; };\n"
"layout(binding = 0, FORMAT) writeonly uniform uimage2D dst;\n"
"layout(location = 0) uniform uint p[12];\n"
"void main() {\n"
"  uvec2 at = gl_GlobalInvocationID.xy;\n"
"  uint cpp = p[5], swap = p[10];\n"
"  if (at.x >= p[2] || at.y >= p[3]) return;\n"
"  uint off = p[9] != 0u ? tile_off(at.x, at.y, p[4], cpp, p[6], p[7], p[8])\n"
"                        : at.y * p[4] + at.x * cpp;\n"
"  uvec4 v = uvec4(src[off >> 2], 0, 0, 0);\n"
"  if (cpp < 4u) {\n"
"    v.x = bitfieldExtract(v.x, int(off & 3u) * 8, int(cpp) * 8);\n"
"  } else if (cpp >= 8u) {\n"
"    v.y = src[(off >> 2) + 1u];\n"
"    if (cpp == 16u) {\n"
"      v.zw = uvec2(src[(off >> 2) + 2u], src[(off >> 2) + 3u]);\n"
"    }\n"
"  } else if (swap == 1u) {\n"
"    v.x = (v.x & 0xff00ff00u) | (v.x & 0xffu) << 16 | (v.x >> 16 & 0xffu);\n"
"  } else if (swap == 2u) {\n"
"    v.x = v.x >> 8 | v.x << 24;\n"
"  } else if (swap == 3u) {\n"
"    v.x = v.x >> 24 | (v.x >> 8 & 0xff00u) | (v.x << 8 & 0xff0000u) |\n"
"          v.x << 24;\n"
"  }\n"
"  imageStore(dst, ivec2(p[0] + at.x, p[1] + at.y), v);\n"
"}\n";

static const char yuv_text[] =
"layout(local_size_x = 8, local_size_y = 8) in;\n"
"layout(std430, binding = 0) readonly buffer Src { uint src[]; };\n"
"layout(binding = 0, rgba8) writeonly uniform image2D dst;\n"
"layout(location = 0) uniform uint p[16];\n"
"uint byte_at(uint o) { return src[o >> 2] >> ((o & 3u) * 8u) & 0xffu; }\n"
"void main() {\n"
"  uvec2 at = gl_GlobalInvocationID.xy, c = at >> 1;\n"
"  if (at.x >= p[0] || at.y >= p[1]) return;\n"
"  uint yoff = p[3] != 0u ? tile_off(at.x, at.y, p[4], 1u, p[5], p[6], p[7])\n"
"                         : at.y * p[4] + at.x;\n"
"  uint coff = p[3] != 0u ? tile_off(c.x, c.y, p[8], p[12], p[9], p[10],\n"
"                                    p[11])\n"
"                         : c.y * p[8] + c.x * p[12];\n"
"  uint u = byte_at(p[13] + coff);\n"
"  uint v = p[2] == 2u ? byte_at(p[13] + coff + 1u) : byte_at(p[14] + coff);\n"
"  imageStore(dst, ivec2(at), vec4(byte_at(yoff), u, v, 255) / 255.0);\n"
"}\n";

/* From a slot to memory; KIND (0 to 2, as in "store") comes first */
static const char store_text[] =
"layout(local_size_x = 8, local_size_y = 8) in;\n"
"#if KIND == 1\n"
"layout(binding = 0) uniform sampler2DMS from;\n"
"#else\n"
"layout(binding = 0) uniform sampler2D from;\n"
"#endif\n"
"#if KIND == 2\n"
"layout(std430, binding = 1) readonly buffer Zs { uvec2 zs[]; };\n"
"#endif\n"
"layout(std430, binding = 0) buffer Dst { uint dst[]; };\n"
"layout(location = 0) uniform uint p[20];\n"
"float to_srgb(float v) {\n"
"  v = clamp(v, 0.0, 1.0);\n"
"  return v <= 0.0031308 ? v * 12.92 : 1.055 * pow(v, 1.0 / 2.4) - 0.055;\n"
"}\n"
"uint unorm(float v, float m) { return uint(clamp(v * m + 0.5, 0.0, m)); }\n"
"uint offset(uvec2 at) {\n"
"  uint cpp = p[4];\n"
"  if (p[10] == 0u) return at.y * p[7] + at.x * cpp * (p[18] != 0u ? p[8] : 1u);\n"
"  if (at.x >= p[16]) return p[15] + at.y * p[17] + (at.x - p[16]) * cpp;\n"
"  uint sx = p[12], sy = p[13];\n"
"  return (((at.y >> sy) * p[11] + (at.x >> sx)) << 8) +\n"
"         tile_pixel(at.x & ((1u << sx) - 1u), at.y & ((1u << sy) - 1u)) * cpp;\n"
"}\n"
"void put(uint off, vec4 c) {\n"
"  uint cpp = p[4], swap = p[5], fmt = p[6], v = 0u;\n"
"  if (p[14] != 0u) c.rgb = vec3(to_srgb(c.r), to_srgb(c.g), to_srgb(c.b));\n"
"  vec4 s = swap == 1u ? c.bgra : swap == 2u ? c.argb :\n"
"           swap == 3u ? c.abgr : c;\n"
"  switch (fmt) {\n"
"  case 0x30u: case 0x31u:\n"
"    v = unorm(s.r, 255.0) | unorm(s.g, 255.0) << 8 |\n"
"        unorm(s.b, 255.0) << 16 | unorm(s.a, 255.0) << 24;\n"
"    break;\n"
"  case 0x02u: case 0x03u:\n"
"    v = unorm(c.r, 255.0);\n"
"    break;\n"
"  case 0x0fu: case 0x13u:\n"
"    v = unorm(c.r, 255.0) | unorm(c.g, 255.0) << 8;\n"
"    break;\n"
"  case 0x0eu:\n"
"    v = unorm(s.r, 31.0) | unorm(s.g, 63.0) << 5 | unorm(s.b, 31.0) << 11;\n"
"    break;\n"
"  case 0x36u: case 0x37u:\n"
"    v = unorm(s.r, 1023.0) | unorm(s.g, 1023.0) << 10 |\n"
"        unorm(s.b, 1023.0) << 20 | unorm(s.a, 3.0) << 30;\n"
"    break;\n"
"  case 0x62u:\n"
"    dst[off >> 2] = packHalf2x16(s.rg);\n"
"    dst[(off >> 2) + 1u] = packHalf2x16(s.ba);\n"
"    return;\n"
"  case 0x4au:\n"
"    v = floatBitsToUint(c.r);\n"
"    break;\n"
"  case 0x82u:\n"
"    for (uint i = 0u; i < 4u; i++) {\n"
"      dst[(off >> 2) + i] = floatBitsToUint(s[i]);\n"
"    }\n"
"    return;\n"
"  }\n"
"  if (cpp == 4u) {\n"
"    dst[off >> 2] = v;\n"
"  } else {\n"
"    uint sh = (off & 3u) * 8u, mask = (cpp == 1u ? 0xffu : 0xffffu) << sh;\n"
"    atomicAnd(dst[off >> 2], ~mask);\n"
"    atomicOr(dst[off >> 2], v << sh);\n"
"  }\n"
"}\n"
"void main() {\n"
"  uvec2 at = gl_GlobalInvocationID.xy;\n"
"  if (at.x >= p[2] || at.y >= p[3]) return;\n"
"  ivec2 xy = ivec2(p[0] + at.x, p[1] + at.y);\n"
"  uint off = offset(at);\n"
"#if KIND == 2\n"
"  uvec2 v = zs[uint(xy.y) * p[19] + uint(xy.x)];\n"
"  precise float d = clamp(uintBitsToFloat(v.x), 0.0, 1.0);\n"
"  dst[off >> 2] = min(uint(roundEven(d * 16777215.0)), 0xffffffu) |\n"
"                  v.y << 24;\n"
"#elif KIND == 1\n"
"  if (p[18] != 0u) {\n"
"    for (uint i = 0u; i < p[8]; i++) {\n"
"      put(off + i * p[4], texelFetch(from, xy, int(i)));\n"
"    }\n"
"    return;\n"
"  }\n"
"  vec4 c = texelFetch(from, xy, 0);\n"
"  if (p[9] != 0u) {\n"
"    for (uint i = 1u; i < p[8]; i++) c += texelFetch(from, xy, int(i));\n"
"    c /= float(p[8]);\n"
"  }\n"
"  put(off, c);\n"
"#else\n"
"  put(off, texelFetch(from, xy, 0));\n"
"#endif\n"
"}\n";

/* Formats and states */

static GLenum slot_format(uint8_t fmt)
{
    switch (fmt) {
    case A6XX_FMT_RGBA8:
    case A6XX_FMT_RGBX8:
    case A6XX_FMT_565:          /* Becomes 565 when it is stored */
        return GL_RGBA8;
    case A6XX_FMT_R8:
    case A6XX_FMT_A8:
        return GL_R8;
    case A6XX_FMT_RG8:
    case A6XX_FMT_L8A8:
        return GL_RG8;
    case 0x36:
    case 0x37:
        return GL_RGB10_A2;
    case A6XX_FMT_R32F:
        return GL_R32F;
    case 0x62:
        return GL_RGBA16F;
    case 0x82:
        return GL_RGBA32F;
    default:
        return 0;
    }
}

static GLenum depth_format(uint8_t fmt)
{
    switch (fmt) {
    case A6XX_FMT_Z24S8:
        return GL_DEPTH32F_STENCIL8;
    case A6XX_FMT_R16:
        return GL_DEPTH_COMPONENT16;
    case A6XX_FMT_R32F:
        return GL_DEPTH_COMPONENT32F;
    default:
        return 0;
    }
}

/*
 * The format for a texture. With "convert", it gets what a6xx_unpack() makes of
 * the pixels, otherwise their bytes.
 */
static GLenum texture_format(uint8_t fmt, uint8_t swap, bool srgb,
                             bool *convert)
{
    *convert = false;
    switch (fmt) {
    case A6XX_FMT_RGBA8:
    case A6XX_FMT_RGBX8:
        return srgb ? GL_SRGB8_ALPHA8 : GL_RGBA8;
    case A6XX_FMT_565:
    case A6XX_FMT_4444:
    case A6XX_FMT_5551:
    case A6XX_FMT_1555:
    case A6XX_FMT_RGB8:
        *convert = true;
        return srgb ? GL_SRGB8_ALPHA8 : GL_RGBA8;
    case A6XX_FMT_9995:
        *convert = true;
        return GL_RGBA16F;
    default:
        break;
    }
    if (swap) {
        /* Rare enough to do it on the processor */
        *convert = true;
        return (a6xx_formats[fmt].kind == A6XX_UNORM ||
                a6xx_formats[fmt].kind == A6XX_FLOAT) &&
               a6xx_formats[fmt].cpp && a6xx_formats[fmt].cpp <= 8 ?
               GL_RGBA16F : 0;
    }
    switch (fmt) {
    case A6XX_FMT_R8:
    case A6XX_FMT_A8:
        return GL_R8;
    case A6XX_FMT_RG8:
    case A6XX_FMT_L8A8:
        return GL_RG8;
    case A6XX_FMT_R16:
        return GL_R16;
    case 0x17:
        return GL_R16F;
    case 0x36:
    case 0x37:
        return GL_RGB10_A2;
    case A6XX_FMT_111110:
        return GL_R11F_G11F_B10F;
    case 0x43:
        return GL_RG16;
    case 0x45:
        return GL_RG16F;
    case A6XX_FMT_R32F:
        return GL_R32F;
    case 0x60:
        return GL_RGBA16;
    case 0x62:
        return GL_RGBA16F;
    case 0x67:
        return GL_RG32F;
    case 0x82:
        return GL_RGBA32F;
    default:
        return 0;
    }
}

/* GL_INVALID_ENUM if there is no such factor */
static GLenum blend_factor(unsigned f)
{
    static const GLenum factors[] = {
        [0] = GL_ZERO, [1] = GL_ONE,
        [4] = GL_SRC_COLOR, GL_ONE_MINUS_SRC_COLOR,
        GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA,
        GL_DST_COLOR, GL_ONE_MINUS_DST_COLOR,
        GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA,
        GL_CONSTANT_COLOR, GL_ONE_MINUS_CONSTANT_COLOR,
        GL_CONSTANT_ALPHA, GL_ONE_MINUS_CONSTANT_ALPHA,
        GL_SRC_ALPHA_SATURATE,
        [20] = GL_SRC1_COLOR, GL_ONE_MINUS_SRC1_COLOR,
        GL_SRC1_ALPHA, GL_ONE_MINUS_SRC1_ALPHA,
    };

    if (f >= ARRAY_SIZE(factors) || (f && !factors[f])) {
        return GL_INVALID_ENUM;
    }
    return factors[f];
}

static GLenum blend_op(unsigned op)
{
    static const GLenum ops[] = {
        GL_FUNC_ADD, GL_FUNC_SUBTRACT, GL_FUNC_REVERSE_SUBTRACT, GL_MIN,
    };

    return op < ARRAY_SIZE(ops) ? ops[op] : GL_MAX;
}

static GLenum stencil_op(unsigned op)
{
    static const GLenum ops[] = {
        GL_KEEP, GL_ZERO, GL_REPLACE, GL_INCR, GL_DECR, GL_INVERT,
        GL_INCR_WRAP, GL_DECR_WRAP,
    };

    return ops[op & 7];
}

static GLint swizzle(unsigned sw)
{
    static const GLint order[] = {
        GL_RED, GL_GREEN, GL_BLUE, GL_ALPHA, GL_ZERO, GL_ONE, GL_ONE, GL_ONE,
    };

    return order[sw & 7];
}

static GLint wrap_mode(unsigned w)
{
    switch (w) {
    case WRAP_REPEAT:
        return GL_REPEAT;
    case WRAP_MIRROR:
        return GL_MIRRORED_REPEAT;
    case WRAP_BORDER:
        return GL_CLAMP_TO_BORDER;
    case WRAP_MIRROR_CLAMP:
        return GL_MIRROR_CLAMP_TO_EDGE;
    default:
        return GL_CLAMP_TO_EDGE;
    }
}

static int64_t now_ns(void)
{
    return log_on ? qemu_clock_get_ns(QEMU_CLOCK_REALTIME) : 0;
}

/*
 * The backend, if it is in use. OpenGL's context belongs to one thread: to the
 * command processor's, from the first time it comes here.
 */
static MsmA6xxMetal *get_gl(MsmA6xxGfx *g)
{
    MsmA6xxMetal *m = g->metal;

    if (m && unlikely(!m->current)) {
        m->bind_api(EGL_OPENGL_API);
        if (!m->make_current(m->display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                             m->context)) {
            warn_report("msm-a6xx: OpenGL cannot be used in this thread");
            g->metal = NULL;
            return NULL;
        }
        m->current = true;
    }
    return m;
}

static bool refuse(MsmA6xxMetal *m, unsigned why)
{
    m->stat.why[why]++;
    return false;
}

static uint32_t ring_alloc(uint32_t *off, uint32_t cap, uint32_t bytes)
{
    uint32_t start = ROUND_UP(*off, ALIGNMENT);

    if (bytes > cap || start > cap - bytes) {
        return UINT32_MAX;
    }
    *off = start + bytes;
    return start;
}

/* Flushing */

/* Copies pixels from the GPU to the phone's memory */
static void apply_writeback(MsmA6xxGfx *g, const GlWriteback *wb,
                            const uint8_t *src)
{
    int w = wb->x1 - wb->x0, h = wb->y1 - wb->y0, done = 0;
    uint32_t cpp = wb->mem.cpp, row_bytes = wb->row_bytes;

    if (!wb->mem.tiled) {
        for (int row = 0; row < h; row++) {
            a6xx_write_bytes(g, wb->mem.base +
                             (uint64_t)(wb->y0 + row) * wb->mem.pitch +
                             (uint64_t)wb->x0 * cpp,
                             src + (size_t)row * row_bytes, w * cpp);
        }
        return;
    }
    if (wb->tiled_packed) {
        /* Blocks of 256 bytes, in which the order is right already */
        uint32_t sx = wb->mem.tiles.shift_x, sy = wb->mem.tiles.shift_y;
        uint32_t nbx = wb->w_blk >> sx, nby = h >> sy;

        for (uint32_t by = 0; by < nby; by++) {
            for (uint32_t bx = 0; bx < nbx; bx++) {
                uint64_t addr = wb->mem.base +
                    msm_tiles_offset(&wb->mem.tiles, wb->x0 + (bx << sx),
                                     wb->y0 + (by << sy));
                const uint8_t *block = src + ((size_t)(by * nbx + bx) << 8);

                if (likely(addr % A6XX_PAGE_SIZE <= A6XX_PAGE_SIZE - 256)) {
                    memcpy(a6xx_host(g, addr, true), block, 256);
                } else {
                    a6xx_write_bytes(g, addr, block, 256);
                }
            }
        }
        /* What is narrower than a block at the right */
        done = wb->w_blk;
        src += wb->rem_off;
        row_bytes = wb->rem_row;
    }
    for (int row = 0; row < h; row++) {
        const uint8_t *from = src + (size_t)row * row_bytes;

        for (int x = done; x < w; x++, from += cpp) {
            a6xx_write_bytes(g, wb->mem.base +
                             msm_tiles_offset(&wb->mem.tiles, wb->x0 + x,
                                              wb->y0 + row), from, cpp);
        }
    }
}

static void free_dead_textures(MsmA6xxMetal *m)
{
    if (m->num_dead) {
        gl.DeleteTextures(m->num_dead, m->dead);
        m->num_dead = 0;
    }
}

static void log_numbers(MsmA6xxMetal *m)
{
    GLOG("%" PRIu64 " draws (%" PRIu64 " refused), %" PRIu64 " resolves (%"
         PRIu64 "), %" PRIu64 " blits (%" PRIu64 "), %" PRIu64
         " flushes, %" PRIu64 " shaders, textures: %" PRIu64 " known, %"
         PRIu64 " unchanged, %" PRIu64 " loaded; ms: wait %" PRIu64
         " write %" PRIu64 " textures %" PRIu64 " shaders %" PRIu64
         " sync %" PRIu64 " draw %" PRIu64, m->stat.draws,
         m->stat.cpu_draws, m->stat.resolves, m->stat.cpu_resolves,
         m->stat.blits, m->stat.cpu_blits, m->stat.flushes,
         m->stat.compiles, m->stat.tex_hits, m->stat.tex_same,
         m->stat.tex_loads, m->stat.ns_wait / SCALE_MS,
         m->stat.ns_write / SCALE_MS, m->stat.ns_tex / SCALE_MS,
         m->stat.ns_compile / SCALE_MS, m->stat.ns_sync / SCALE_MS,
         m->stat.ns_draw / SCALE_MS);
    for (unsigned i = 0; i < ARRAY_SIZE(m->stat.why); i++) {
        if (m->stat.why[i]) {
            GLOG("  refused for reason %u: %" PRIu64, i, m->stat.why[i]);
        }
    }
}

/* Waits for the GPU and passes on what it has made */
static void finish(MsmA6xxGfx *g, MsmA6xxMetal *m, const GlGmemSync *sync,
                   unsigned num_sync)
{
    int64_t start = now_ns();

    if (m->pending) {
        const uint8_t *from = NULL;
        GLsync fence;

        if (m->wb_off) {
            gl.MemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
            gl.CopyNamedBufferSubData(m->wb_buf, m->read_buf, 0, 0,
                                      ROUND_UP(m->wb_off, 4));
        }
        /* The ring buffers are used again from their start */
        fence = gl.FenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        while (gl.ClientWaitSync(fence, GL_SYNC_FLUSH_COMMANDS_BIT,
                                 NANOSECONDS_PER_SECOND) ==
               GL_TIMEOUT_EXPIRED) {
            continue;
        }
        gl.DeleteSync(fence);
        m->pending = false;
        m->stat.flushes++;
        m->stat.ns_wait += now_ns() - start;
        start = now_ns();
        if (m->wb_off) {
            from = gl.MapNamedBufferRange(m->read_buf, 0, m->wb_off,
                                          GL_MAP_READ_BIT);
        }
        if (from) {
            for (uint32_t i = 0; i < m->num_wbs; i++) {
                apply_writeback(g, &m->wbs[i], from + m->wbs[i].wb_off);
            }
            for (unsigned i = 0; i < num_sync; i++) {
                memcpy(g->gmem + sync[i].slot->gmem_base,
                       from + sync[i].wb_off, sync[i].bytes);
                sync[i].slot->dirty_on_gpu = false;
            }
            gl.UnmapNamedBuffer(m->read_buf);
        } else if (m->wb_off) {
            error_report_once("msm-a6xx: OpenGL error 0x%x, a picture is lost",
                              gl.GetError());
        }
        m->stat.ns_write += now_ns() - start;
        if (log_on && now_ns() > m->stat.next_log) {
            log_numbers(m);
            m->stat.next_log = now_ns() + 10 * NANOSECONDS_PER_SECOND;
        }
    }
    m->num_wbs = 0;
    for (uint32_t i = 0; i < m->num_ts_writes; i++) {
        a6xx_write32(g, m->ts_writes[i].addr, m->ts_writes[i].val);
    }
    m->num_ts_writes = 0;
    m->data_off = m->up_off = m->wb_off = 0;
}

void a6xx_metal_flush(MsmA6xxGfx *g)
{
    MsmA6xxMetal *m = get_gl(g);

    if (m) {
        finish(g, m, NULL, 0);
    }
}

bool a6xx_metal_defer_write32(MsmA6xxGfx *g, uint64_t addr, uint32_t val)
{
    MsmA6xxMetal *m = g->metal;

    if (!m || (!m->pending && !m->num_ts_writes) ||
        m->num_ts_writes >= MAX_TS_WRITES) {
        return false;
    }
    m->ts_writes[m->num_ts_writes].addr = addr;
    m->ts_writes[m->num_ts_writes++].val = val;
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

static void flush_if_overlapping(MsmA6xxGfx *g, MsmA6xxMetal *m,
                                 uint64_t start, uint64_t end)
{
    for (uint32_t i = 0; i < m->num_wbs; i++) {
        if (start < m->wbs[i].addr_end && end > m->wbs[i].addr_start) {
            finish(g, m, NULL, 0);
            return;
        }
    }
}

static void textures_changed(MsmA6xxMetal *m, uint64_t start, uint64_t end)
{
    for (int i = 0; i < MAX_TEXTURES; i++) {
        GlTexture *t = &m->texture[i];

        if (start < t->addr_end && end > t->addr_start) {
            t->stale = true;
        }
    }
}

void a6xx_metal_invalidate_textures(MsmA6xxGfx *g)
{
    MsmA6xxMetal *m = get_gl(g);

    if (m) {
        finish(g, m, NULL, 0);
        free_dead_textures(m);
        textures_changed(m, 0, UINT64_MAX);
    }
}

/* Slots: pictures in GMEM */

static GLuint new_texture(GLenum target)
{
    GLuint name;

    gl.CreateTextures(target, 1, &name);
    return name;
}

static GLuint get_fbo(MsmA6xxMetal *m, const GLuint color[8], GLuint depth,
                      bool stencil)
{
    static const GLenum buffers[] = {
        GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1, GL_COLOR_ATTACHMENT2,
        GL_COLOR_ATTACHMENT3, GL_COLOR_ATTACHMENT4, GL_COLOR_ATTACHMENT5,
        GL_COLOR_ATTACHMENT6, GL_COLOR_ATTACHMENT7,
    };
    unsigned num = 0;
    GlFbo *f;

    for (int i = 0; i < MAX_FBOS; i++) {
        f = &m->fbo[i];
        if (f->name && f->depth == depth &&
            !memcmp(f->color, color, sizeof(f->color))) {
            return f->name;
        }
    }
    f = &m->fbo[m->next_fbo++ % MAX_FBOS];
    if (f->name) {
        gl.DeleteFramebuffers(1, &f->name);
    }
    gl.CreateFramebuffers(1, &f->name);
    memcpy(f->color, color, sizeof(f->color));
    f->depth = depth;
    for (int i = 0; i < 8; i++) {
        if (color[i]) {
            gl.NamedFramebufferTexture(f->name, buffers[i], color[i], 0);
            num = i + 1;
        }
    }
    if (depth) {
        gl.NamedFramebufferTexture(f->name, stencil ?
                                   GL_DEPTH_STENCIL_ATTACHMENT :
                                   GL_DEPTH_ATTACHMENT, depth, 0);
    }
    /* None that is not there: a second source for blending forbids it */
    gl.NamedFramebufferDrawBuffers(f->name, MAX(num, 1), buffers);
    if (gl.CheckNamedFramebufferStatus(f->name, GL_FRAMEBUFFER) !=
        GL_FRAMEBUFFER_COMPLETE) {
        GLOG("incomplete framebuffer");
    }
    return f->name;
}

/* After textures are deleted: their names can come again */
static void forget_fbos(MsmA6xxMetal *m)
{
    for (int i = 0; i < MAX_FBOS; i++) {
        if (m->fbo[i].name) {
            gl.DeleteFramebuffers(1, &m->fbo[i].name);
            m->fbo[i].name = 0;
        }
    }
}

static void drop_slot(MsmA6xxMetal *m, GlSlot *s)
{
    gl.DeleteTextures(1, &s->tex);
    gl.DeleteTextures(1, &s->srgb_view);
    memset(s, 0, sizeof(*s));
    forget_fbos(m);
}

static GlSlot *get_slot(MsmA6xxMetal *m, uint32_t gmem_base, uint32_t bin_w,
                        uint32_t bin_h, uint8_t fmt, uint8_t samples,
                        bool is_depth)
{
    GLenum format = is_depth ? depth_format(fmt) : slot_format(fmt);
    GLenum target = samples > 1 ? GL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_2D;
    GlSlot *s = NULL;

    if (!format || !bin_w || !bin_h ||
        (samples != 1 && samples != 2 && samples != 4)) {
        return NULL;
    }
    for (int i = 0; i < MAX_SLOTS; i++) {
        GlSlot *o = &m->slot[i];

        if (o->valid && o->gmem_base == gmem_base && o->bin_w == bin_w &&
            o->bin_h == bin_h && o->fmt == fmt && o->samples == samples &&
            o->is_depth == is_depth) {
            return o;
        }
        /* Otherwise an empty one, or the one that is unused for longest */
        if (!o->valid ||
            (!o->dirty_on_gpu && !o->has_clear && !o->has_clear_stencil)) {
            if (!s || o->use_seq < s->use_seq) {
                s = o;
            }
        }
    }
    if (!s) {
        return NULL;
    }
    if (s->valid) {
        drop_slot(m, s);
    }
    s->valid = true;
    s->gmem_base = gmem_base;
    s->bin_w = bin_w;
    s->bin_h = bin_h;
    s->fmt = fmt;
    s->samples = samples;
    s->is_depth = is_depth;
    s->has_stencil = is_depth && fmt == A6XX_FMT_Z24S8;
    s->tex = new_texture(target);
    if (samples > 1) {
        gl.TextureStorage2DMultisample(s->tex, samples, format, bin_w, bin_h,
                                       GL_TRUE);
    } else {
        gl.TextureStorage2D(s->tex, 1, format, bin_w, bin_h);
        gl.TextureParameteri(s->tex, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    }
    if (format == GL_RGBA8) {
        gl.GenTextures(1, &s->srgb_view);
        gl.TextureView(s->srgb_view, target, s->tex, GL_SRGB8_ALPHA8, 0, 1, 0,
                       1);
    }
    return s;
}

static uint32_t slot_bytes(const GlSlot *s)
{
    return s->bin_w * s->bin_h * MAX(a6xx_formats[s->fmt].cpp, 1) * s->samples;
}

/* From now on this slot is what its part of GMEM contains */
static void activate_slot(MsmA6xxMetal *m, GlSlot *s, int off_x, int off_y)
{
    uint32_t end = s->gmem_base + slot_bytes(s);

    s->use_seq = ++m->use_seq;
    s->last_off_x = off_x;
    s->last_off_y = off_y;
    s->has_last_off = true;
    for (int i = 0; i < MAX_SLOTS; i++) {
        GlSlot *o = &m->slot[i];

        if (o->valid && o != s && s->gmem_base < o->gmem_base + slot_bytes(o) &&
            end > o->gmem_base) {
            o->filled = o->dirty_on_gpu = o->dirty_on_cpu = false;
            o->has_clear = o->has_clear_stencil = false;
        }
    }
}

/* Clears a part of a slot: x, y, width and height, or all for NULL */
static void clear_slot(MsmA6xxMetal *m, GlSlot *s, const GLint *rect,
                       const float rgba[4], float depth, GLint stencil,
                       bool clear_depth, bool clear_stencil)
{
    GLuint color[8] = { s->is_depth ? 0 : s->tex };
    GLuint fbo = get_fbo(m, color, s->is_depth ? s->tex : 0, s->has_stencil);

    if (rect) {
        gl.Scissor(rect[0], rect[1], rect[2], rect[3]);
    } else {
        gl.Scissor(0, 0, s->bin_w, s->bin_h);
    }
    if (!s->is_depth) {
        gl.ColorMaski(0, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        gl.ClearNamedFramebufferfv(fbo, GL_COLOR, 0, rgba);
    }
    if (clear_depth) {
        gl.DepthMask(GL_TRUE);
        gl.ClearNamedFramebufferfv(fbo, GL_DEPTH, 0, &depth);
    }
    if (clear_stencil && s->has_stencil) {
        gl.StencilMask(0xff);
        gl.ClearNamedFramebufferiv(fbo, GL_STENCIL, 0, &stencil);
    }
    s->filled = s->dirty_on_gpu = true;
    m->pending = true;
}

static void clear_if_due(MsmA6xxMetal *m, GlSlot *s)
{
    if (s->has_clear || s->has_clear_stencil) {
        clear_slot(m, s, NULL, s->clear_rgba, s->clear_depth, s->clear_stencil,
                   s->is_depth && s->has_clear, s->has_clear_stencil);
        s->has_clear = s->has_clear_stencil = false;
    }
}

static GLenum bytes_format(uint32_t cpp)
{
    return cpp == 1 ? GL_R8UI : cpp == 2 ? GL_R16UI : cpp == 4 ? GL_R32UI :
           cpp == 8 ? GL_RG32UI : GL_RGBA32UI;
}

/* Fills a texture from the upload buffer */
static void load_texture(MsmA6xxMetal *m, GLuint tex, unsigned level,
                         uint32_t up_off, uint32_t bytes, const LoadParams *p)
{
    gl.UseProgram(m->load[ctz32(p->cpp)]);
    gl.Uniform1uiv(0, sizeof(*p) / 4, (const GLuint *)p);
    gl.BindBufferRange(GL_SHADER_STORAGE_BUFFER, 0, m->up_buf, up_off,
                       ROUND_UP(bytes, 16));
    gl.BindImageTexture(0, tex, level, GL_FALSE, 0, GL_WRITE_ONLY,
                        bytes_format(p->cpp));
    gl.DispatchCompute(DIV_ROUND_UP(p->w, 8), DIV_ROUND_UP(p->h, 8), 1);
    gl.MemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT | GL_FRAMEBUFFER_BARRIER_BIT |
                     GL_SHADER_IMAGE_ACCESS_BARRIER_BIT);
    m->pending = true;
}

/* A texture like a slot's, but with one sample for each pixel */
static GLuint new_plain_texture(const GlSlot *s)
{
    GLuint tex = new_texture(GL_TEXTURE_2D);

    gl.TextureStorage2D(tex, 1, s->is_depth ? depth_format(s->fmt) :
                        slot_format(s->fmt), s->bin_w, s->bin_h);
    return tex;
}

/* Between a texture with several samples for each pixel and one without */
static void copy_samples(MsmA6xxMetal *m, const GlSlot *s, GLuint from,
                         GLuint to, int x, int y, int w, int h)
{
    const GLuint color[2][8] = {
        { s->is_depth ? 0 : from }, { s->is_depth ? 0 : to },
    };
    GLuint read = get_fbo(m, color[0], s->is_depth ? from : 0, s->has_stencil);
    GLuint draw = get_fbo(m, color[1], s->is_depth ? to : 0, s->has_stencil);

    gl.Scissor(x, y, w, h);
    gl.BlitNamedFramebuffer(read, draw, x, y, x + w, y + h, x, y, x + w, y + h,
                            s->is_depth ? GL_DEPTH_BUFFER_BIT |
                                          GL_STENCIL_BUFFER_BIT :
                                          GL_COLOR_BUFFER_BIT, GL_NEAREST);
}

/*
 * The same for a slot. Depth cannot be written by a compute shader, and several
 * samples for each pixel get what a copy with one of them has.
 */
static void load_slot(MsmA6xxMetal *m, GlSlot *s, uint32_t up_off,
                      uint32_t bytes, const LoadParams *p)
{
    GLuint tex = s->tex;

    if (s->samples > 1) {
        tex = new_plain_texture(s);
    }
    if (s->is_depth) {
        gl.BindBuffer(GL_PIXEL_UNPACK_BUFFER, m->up_buf);
        gl.PixelStorei(GL_UNPACK_ROW_LENGTH, p->pitch / p->cpp);
        gl.TextureSubImage2D(tex, 0, p->dst_x, p->dst_y, p->w, p->h,
                             GL_DEPTH_STENCIL,
                             GL_FLOAT_32_UNSIGNED_INT_24_8_REV,
                             (const void *)(uintptr_t)up_off);
        gl.BindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
        m->pending = true;
    } else {
        load_texture(m, tex, 0, up_off, bytes, p);
    }
    if (s->samples > 1) {
        copy_samples(m, s, tex, s->tex, p->dst_x, p->dst_y, p->w, p->h);
        gl.DeleteTextures(1, &tex);
        forget_fbos(m);
    }
}

/* Space for a picture that goes to the GPU; a flush may be necessary */
static uint32_t upload_alloc(MsmA6xxGfx *g, MsmA6xxMetal *m, uint32_t bytes)
{
    uint32_t off;

    bytes = ROUND_UP(bytes, 16);
    off = ring_alloc(&m->up_off, UPLOAD_SIZE, bytes);
    if (off == UINT32_MAX) {
        finish(g, m, NULL, 0);
        off = ring_alloc(&m->up_off, UPLOAD_SIZE, bytes);
    }
    return off;
}

/* Brings what the software renderer has drawn to the GPU */
static bool upload_slot(MsmA6xxGfx *g, MsmA6xxMetal *m, GlSlot *s)
{
    LoadParams p = { .w = s->bin_w, .h = s->bin_h };
    uint32_t bytes = slot_bytes(s), off;

    if (!s->dirty_on_cpu) {
        return true;
    }
    p.cpp = a6xx_formats[s->fmt].cpp;
    p.pitch = s->bin_w * p.cpp;
    if (s->is_depth || s->samples > 1 || s->fmt == A6XX_FMT_565 ||
        s->gmem_base + bytes > A6XX_GMEM_SIZE) {
        return false;
    }
    off = upload_alloc(g, m, bytes);
    if (off == UINT32_MAX) {
        return false;
    }
    memcpy(m->up + off, g->gmem + s->gmem_base, bytes);
    load_texture(m, s->tex, 0, off, bytes, &p);
    s->dirty_on_cpu = false;
    s->filled = s->dirty_on_gpu = true;
    return true;
}

/* Packs a part of a slot into the buffer that the next flush reads */
static void store_slot(MsmA6xxMetal *m, GlSlot *s, bool srgb, uint32_t wb_off,
                       uint32_t bytes, const StoreParams *p)
{
    unsigned kind = s->is_depth && s->has_stencil ? 2 : s->samples > 1;

    if (kind == 2) {
        /*
         * Through a buffer: where shaders read the stencil as a texture, Mesa's
         * driver for Direct3D 12 gives them zeros
         */
        GLuint tex = s->tex;

        if (s->samples > 1) {
            tex = new_plain_texture(s);
            copy_samples(m, s, s->tex, tex, 0, 0, s->bin_w, s->bin_h);
        }
        gl.BindBuffer(GL_PIXEL_PACK_BUFFER, m->zs_buf);
        gl.GetTextureImage(tex, 0, GL_DEPTH_STENCIL,
                           GL_FLOAT_32_UNSIGNED_INT_24_8_REV, ZS_SIZE, NULL);
        gl.BindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        if (s->samples > 1) {
            gl.DeleteTextures(1, &tex);
            forget_fbos(m);
        }
        gl.MemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
    }
    gl.UseProgram(m->store[kind]);
    gl.Uniform1uiv(0, sizeof(*p) / 4, (const GLuint *)p);
    gl.BindBufferRange(GL_SHADER_STORAGE_BUFFER, 0, m->wb_buf, wb_off,
                       ROUND_UP(bytes, 16));
    if (kind == 2) {
        gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, m->zs_buf);
    } else {
        gl.BindTextureUnit(0, srgb ? s->srgb_view : s->tex);
        gl.BindSampler(0, 0);
    }
    gl.DispatchCompute(DIV_ROUND_UP(p->w, 8), DIV_ROUND_UP(p->h, 8), 1);
    gl.MemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
    m->pending = true;
}

/* Before the software renderer uses GMEM */
void a6xx_metal_sync_all(MsmA6xxGfx *g)
{
    MsmA6xxMetal *m = get_gl(g);
    GlGmemSync sync[MAX_SLOTS];
    unsigned n = 0;
    int64_t start = now_ns();

    if (!m) {
        return;
    }
    if (m->wb_off > WB_SIZE - MAX_SLOTS * (A6XX_GMEM_SIZE + ALIGNMENT)) {
        finish(g, m, NULL, 0);
    }
    for (int i = 0; i < MAX_SLOTS; i++) {
        GlSlot *s = &m->slot[i];
        uint32_t bytes = slot_bytes(s);
        StoreParams p = {
            .w = s->bin_w, .h = s->bin_h, .cpp = a6xx_formats[s->fmt].cpp,
            .fmt = s->fmt, .samples = s->samples, .all_samples = 1,
            .slot_w = s->bin_w,
        };

        if (!s->valid) {
            continue;
        }
        clear_if_due(m, s);
        if (!s->dirty_on_gpu) {
            continue;
        }
        if ((s->is_depth && (s->samples > 1 || !s->has_stencil)) ||
            s->gmem_base + bytes > A6XX_GMEM_SIZE) {
            s->dirty_on_gpu = false;
            continue;
        }
        p.row_bytes = p.w * p.cpp * p.samples;
        sync[n] = (GlGmemSync) {
            s, ring_alloc(&m->wb_off, WB_SIZE, bytes), bytes
        };
        store_slot(m, s, false, sync[n].wb_off, bytes, &p);
        n++;
    }
    finish(g, m, sync, n);
    m->stat.ns_sync += now_ns() - start;
}

/* After the software renderer has written to GMEM, or to memory */
void a6xx_metal_mark_cpu_gmem(MsmA6xxGfx *g, bool is_sysmem, bool is_blit)
{
    MsmA6xxMetal *m = get_gl(g);

    if (!m) {
        return;
    }
    if (is_sysmem) {
        textures_changed(m, 0, UINT64_MAX);
        return;
    }
    if (is_blit) {
        uint64_t to = a6xx_reg64(g->regs, RB_A2D_DEST_BASE);

        m->stat.cpu_blits++;
        if (!a6xx_gmem_page(g, to)) {
            uint32_t pitch = (g->regs[RB_A2D_DEST_PITCH] & 0xffff) << 6;
            uint64_t h = extract32(g->regs[GRAS_A2D_DEST_BR], 16, 14) + 33;

            textures_changed(m, to, to + h * MAX(pitch, 4096));
            return;
        }
    }
    for (int i = 0; i < MAX_SLOTS; i++) {
        GlSlot *s = &m->slot[i];

        if (s->valid) {
            s->dirty_on_cpu = true;
            s->filled = s->dirty_on_gpu = false;
            s->has_clear = s->has_clear_stencil = false;
        }
    }
}

/* Lets the next flush write a part of a slot to memory */
static bool store_to_memory(MsmA6xxGfx *g, MsmA6xxMetal *m, GlSlot *s,
                            const A6xxSurface *mem, int x0, int y0, int x1,
                            int y1, int from_x, int from_y, bool mean,
                            bool srgb)
{
    uint32_t w = x1 - x0, h = y1 - y0;
    uint32_t sx = mem->tiles.shift_x, sy = mem->tiles.shift_y;
    uint32_t bw = 1u << sx, bh = 1u << sy, bytes, off;
    bool packed = mem->tiled && is_power_of_2(mem->cpp) &&
                  !(x0 & (bw - 1)) && !(y0 & (bh - 1)) && !(y1 & (bh - 1)) &&
                  w >= bw;
    uint64_t end = mem->base + (uint64_t)
        (mem->tiled ? ROUND_UP(y1, mem->cpp == 1 ? 32 : 16) : y1) * mem->pitch;
    StoreParams p = {
        .x0 = from_x, .y0 = from_y, .w = w, .h = h,
        .cpp = mem->cpp, .swap = mem->swap, .fmt = mem->fmt,
        .row_bytes = ROUND_UP(w * mem->cpp, 16),
        .samples = s->samples, .mean = mean, .to_srgb = srgb,
        .shift_x = sx, .shift_y = sy, .slot_w = s->bin_w,
    };

    if (packed) {
        p.tiled_pack = 1;
        p.nbx = w >> sx;
        p.w_blk = p.nbx << sx;
        p.rem_off = p.nbx * (h >> sy) * 256;
        p.rem_row = ROUND_UP((w - p.w_blk) * mem->cpp, 16);
        bytes = p.rem_off + p.rem_row * h;
    } else {
        bytes = p.row_bytes * h;
    }
    if (m->num_wbs >= MAX_WRITEBACKS) {
        finish(g, m, NULL, 0);
    }
    off = ring_alloc(&m->wb_off, WB_SIZE, bytes);
    if (off == UINT32_MAX) {
        finish(g, m, NULL, 0);
        off = ring_alloc(&m->wb_off, WB_SIZE, bytes);
        if (off == UINT32_MAX) {
            return false;
        }
    }
    store_slot(m, s, srgb, off, bytes, &p);
    textures_changed(m, mem->base, end);
    m->wbs[m->num_wbs++] = (GlWriteback) {
        .mem = *mem, .x0 = x0, .y0 = y0, .x1 = x1, .y1 = y1,
        .wb_off = off, .row_bytes = p.row_bytes, .tiled_packed = packed,
        .w_blk = p.w_blk, .rem_off = p.rem_off, .rem_row = p.rem_row,
        .addr_start = mem->base, .addr_end = end,
    };
    return true;
}

/* Which parts of a clear value an operation needs; false if it is mixed */
static bool clear_parts(uint8_t fmt, unsigned mask, bool *depth, bool *stencil)
{
    unsigned all = fmt == A6XX_FMT_A8 ? 8 : fmt == A6XX_FMT_RGBX8 ? 7 :
                   a6xx_formats[fmt].comps ?
                   (1u << a6xx_formats[fmt].comps) - 1 : 0xf;

    *depth = *stencil = false;
    if (fmt == A6XX_FMT_Z24S8) {
        *depth = mask & 1;
        *stencil = mask & 2;
        return mask == 0xf || !(mask & ~3);
    }
    *depth = fmt == A6XX_FMT_R16;
    return (mask & all) == all;
}

static void set_clear_value(MsmA6xxGfx *g, GlSlot *s)
{
    uint8_t bytes[16];
    uint32_t v;

    for (int i = 0; i < 4; i++) {
        stl_le_p(bytes + i * 4, g->regs[RB_RESOLVE_CLEAR_COLOR + i]);
    }
    v = ldl_le_p(bytes);
    if (s->is_depth && s->has_stencil) {
        s->clear_depth = (v & 0xffffff) / 16777215.0;
        s->clear_stencil = v >> 24;
    } else if (s->is_depth) {
        s->clear_depth = (v & 0xffff) / 65535.0;
    } else {
        A6xxSurface from = {
            .fmt = s->fmt, .cpp = a6xx_formats[s->fmt].cpp,
        };

        a6xx_unpack(&from, bytes, false, s->clear_rgba);
        if (s->fmt == A6XX_FMT_A8) {
            s->clear_rgba[0] = s->clear_rgba[3];
        } else if (s->fmt == A6XX_FMT_L8A8) {
            s->clear_rgba[1] = s->clear_rgba[3];
        }
    }
}

/* Clears GMEM, loads it from memory or stores it there */
static bool resolve(MsmA6xxGfx *g, MsmA6xxMetal *m)
{
    uint32_t op = g->regs[RB_RESOLVE_OPERATION];
    uint32_t info = g->regs[RB_RESOLVE_INFO];
    uint32_t tl = g->regs[RB_RESOLVE_TL], br = g->regs[RB_RESOLVE_BR];
    uint32_t offset = g->regs[RB_RESOLVE_WINDOW_OFFSET];
    uint32_t bin = g->regs[RB_RESOLVE_BIN];
    unsigned type = RESOLVE_TYPE(op), mask = RESOLVE_CLEAR_MASK(op);
    int bin_w = BIN_WIDTH(bin), bin_h = BIN_HEIGHT(bin);
    int off_x = extract32(offset, 0, 14), off_y = extract32(offset, 16, 14);
    int x0 = MAX((int)extract32(tl, 0, 14), off_x);
    int y0 = MAX((int)extract32(tl, 16, 14), off_y);
    int x1 = MIN((int)extract32(br, 0, 14) + 1, off_x + bin_w);
    int y1 = MIN((int)extract32(br, 16, 14) + 1, off_y + bin_h);
    uint8_t samples = MSAA_SAMPLES(g->regs[RB_RESOLVE_GMEM_INFO] >> 3);
    uint8_t fmt = extract32(info, 7, 8);
    bool is_depth = fmt == A6XX_FMT_Z24S8 || fmt == A6XX_FMT_R16;
    bool clears = type == RESOLVE_CLEAR || type == RESOLVE_STORE_AND_CLEAR;
    bool clear_depth, clear_stencil;
    A6xxSurface mem = {
        .base = a6xx_reg64(g->regs, RB_RESOLVE_BASE),
        .pitch = g->regs[RB_RESOLVE_PITCH] << 6,
        .fmt = fmt,
        .swap = extract32(info, 5, 2),
        .tiled = extract32(info, 0, 2) != 0,
    };
    uint64_t end;
    GlSlot *s;

    if (x0 >= x1 || y0 >= y1 || (type == RESOLVE_CLEAR && !mask)) {
        return true;
    }
    if (!clear_parts(fmt, mask, &clear_depth, &clear_stencil) && clears) {
        return refuse(m, WHY_CLEAR_MASK);
    }
    if (is_depth && fmt != A6XX_FMT_Z24S8 && type != RESOLVE_CLEAR) {
        return refuse(m, WHY_DEPTH_STORE);
    }
    s = get_slot(m, g->regs[RB_RESOLVE_GMEM_BASE], bin_w, bin_h, fmt, samples,
                 is_depth);
    if (!s) {
        return refuse(m, WHY_SLOT);
    }

    if (type == RESOLVE_CLEAR) {
        bool whole = x0 == off_x && y0 == off_y && x1 == off_x + bin_w &&
                     y1 == off_y + bin_h;
        bool same = s->has_last_off && s->last_off_x == off_x &&
                    s->last_off_y == off_y;

        if (same && s->dirty_on_cpu &&
            (!whole || (s->has_stencil && !(clear_depth && clear_stencil)))) {
            return refuse(m, WHY_CPU_DATA);
        }
        if (!whole && same) {
            const GLint rect[] = { x0 - off_x, y0 - off_y, x1 - x0, y1 - y0 };

            clear_if_due(m, s);
            set_clear_value(g, s);
            clear_slot(m, s, rect, s->clear_rgba, s->clear_depth,
                       s->clear_stencil, clear_depth, clear_stencil);
        } else {
            if (s->has_stencil && same && !(clear_depth && clear_stencil)) {
                clear_if_due(m, s);
            } else {
                s->filled = s->dirty_on_gpu = false;
                s->has_clear = s->has_clear_stencil = false;
            }
            s->dirty_on_cpu = false;
            set_clear_value(g, s);
            s->has_clear = !is_depth || clear_depth;
            s->has_clear_stencil = clear_stencil;
        }
        activate_slot(m, s, off_x, off_y);
        return true;
    }

    a6xx_surface_init(&mem);
    if (!mem.cpp) {
        return refuse(m, WHY_SLOT);
    }
    end = mem.base + (uint64_t)
        (mem.tiled ? ROUND_UP(y1, mem.cpp == 1 ? 32 : 16) : y1) * mem.pitch;
    if (type == RESOLVE_LOAD) {
        LoadParams p = {
            .dst_x = x0 - off_x, .dst_y = y0 - off_y,
            .w = x1 - x0, .h = y1 - y0, .cpp = mem.cpp, .swap = mem.swap,
        };
        /* These are kept in another format on the graphics card */
        bool z = fmt == A6XX_FMT_Z24S8, c565 = fmt == A6XX_FMT_565;
        uint32_t up_off;

        p.cpp = z ? 8 : c565 ? 4 : mem.cpp;
        p.pitch = ROUND_UP(p.w * p.cpp, 16);

        if (fmt == A6XX_FMT_R16 || (mem.swap && !c565 && fmt != A6XX_FMT_RGBA8 &&
                                    fmt != A6XX_FMT_RGBX8)) {
            return refuse(m, WHY_LOAD);
        }
        if (x0 != off_x || y0 != off_y || x1 != off_x + bin_w ||
            y1 != off_y + bin_h) {
            if (s->dirty_on_cpu) {
                return refuse(m, WHY_CPU_DATA);
            }
            clear_if_due(m, s);
        }
        flush_if_overlapping(g, m, mem.base, end);
        up_off = upload_alloc(g, m, p.pitch * p.h);
        if (up_off == UINT32_MAX) {
            return refuse(m, WHY_SPACE);
        }
        for (uint32_t y = 0; y < p.h; y++) {
            uint8_t *to = m->up + up_off + y * p.pitch;

            if (!mem.tiled && !z && !c565) {
                a6xx_read_bytes(g, mem.base + a6xx_offset(&mem, x0, y0 + y),
                                to, p.w * mem.cpp);
                continue;
            }
            for (uint32_t x = 0; x < p.w; x++) {
                uint8_t pix[16];

                a6xx_read_bytes(g, mem.base +
                                a6xx_offset(&mem, x0 + x, y0 + y), pix,
                                mem.cpp);
                if (z) {
                    float depth = (ldl_le_p(pix) & 0xffffff) / 16777215.0;

                    memcpy(to + x * 8, &depth, 4);
                    stl_le_p(to + x * 8 + 4, pix[3]);
                } else if (c565) {
                    float c[4];

                    a6xx_unpack(&mem, pix, false, c);
                    for (int i = 0; i < 4; i++) {
                        to[x * 4 + i] = lrintf(c[i] * 255);
                    }
                } else {
                    memcpy(to + x * mem.cpp, pix, mem.cpp);
                }
            }
        }
        if (c565) {
            p.swap = 0;             /* a6xx_unpack() has done that */
        }
        load_slot(m, s, up_off, p.pitch * p.h, &p);
        s->has_clear = s->has_clear_stencil = s->dirty_on_cpu = false;
        s->filled = s->dirty_on_gpu = true;
        activate_slot(m, s, off_x, off_y);
        return true;
    }

    /* Stores */
    if (s->dirty_on_cpu) {
        return refuse(m, WHY_CPU_DATA);
    }
    if (!s->filled && !s->has_clear && !s->has_clear_stencil) {
        return refuse(m, WHY_UNTOUCHED);
    }
    clear_if_due(m, s);
    if (!store_to_memory(g, m, s, &mem, x0, y0, x1, y1, x0 - off_x, y0 - off_y,
                         samples > 1 && !(op & RESOLVE_SAMPLE_0), false)) {
        return refuse(m, WHY_SPACE);
    }
    if (clears && mask) {
        set_clear_value(g, s);
        s->has_clear = !is_depth || clear_depth;
        s->has_clear_stencil = clear_stencil;
        if (!is_depth || (clear_depth && clear_stencil)) {
            s->filled = s->dirty_on_gpu = false;
        }
    }
    return true;
}

bool a6xx_metal_resolve(MsmA6xxGfx *g)
{
    MsmA6xxMetal *m = get_gl(g);
    bool done = m && resolve(g, m);

    if (m) {
        m->stat.resolves++;
        m->stat.cpu_resolves += !done;
    }
    return done;
}

/* A copy from GMEM to memory, which drivers use where a resolve cannot do it */
bool a6xx_metal_blit(MsmA6xxGfx *g)
{
    MsmA6xxMetal *m = get_gl(g);
    uint32_t cntl = g->regs[GRAS_A2D_BLT_CNTL];
    uint32_t from_info = g->regs[TPL1_A2D_SRC_INFO];
    uint32_t to_info = g->regs[RB_A2D_DEST_INFO];
    uint32_t tl = g->regs[GRAS_A2D_DEST_TL], br = g->regs[GRAS_A2D_DEST_BR];
    uint32_t size = g->regs[TPL1_A2D_SRC_SIZE];
    uint64_t from = a6xx_reg64(g->regs, TPL1_A2D_SRC_BASE);
    uint8_t from_fmt = extract32(from_info, 0, 8);
    bool from_srgb = extract32(from_info, 13, 1);
    uint8_t samples = A2D_SAMPLES(from_info);
    int dx0 = extract32(tl, 0, 14), dy0 = extract32(tl, 16, 14);
    int dx1 = extract32(br, 0, 14) + 1, dy1 = extract32(br, 16, 14) + 1;
    int x0 = dx0, y0 = dy0, x1 = dx1, y1 = dy1, left = 0, top = 0, u, v;
    int32_t sx0 = g->regs[GRAS_A2D_SRC_XMIN], sx1 = g->regs[GRAS_A2D_SRC_XMAX];
    int32_t sy0 = g->regs[GRAS_A2D_SRC_YMIN], sy1 = g->regs[GRAS_A2D_SRC_YMAX];
    A6xxSurface to = {
        .base = a6xx_reg64(g->regs, RB_A2D_DEST_BASE),
        .pitch = (g->regs[RB_A2D_DEST_PITCH] & 0xffff) << 6,
        .fmt = extract32(to_info, 0, 8),
        .tiled = extract32(to_info, 8, 2) != 0,
        .swap = extract32(to_info, 10, 2),
        .srgb = extract32(to_info, 13, 1),
    };
    bool is_depth = to.fmt == A6XX_FMT_Z24S8, rgba, mean;
    uint32_t gmem_base, bin_w;
    GlSlot *s = NULL;

    if (!m || (cntl & A2D_SOLID_COLOR) || A2D_ROTATE(cntl) ||
        A2D_MASK(cntl) != 0xf || !a6xx_gmem_page(g, from) ||
        a6xx_gmem_page(g, to.base) || from_srgb != to.srgb) {
        return false;
    }
    rgba = (from_fmt == A6XX_FMT_RGBA8 || from_fmt == A6XX_FMT_RGBX8) &&
           (to.fmt == A6XX_FMT_RGBA8 || to.fmt == A6XX_FMT_RGBX8);
    if ((from_fmt != to.fmt && !rgba) ||
        (!is_depth && !slot_format(to.fmt)) || (is_depth && samples > 1)) {
        return false;
    }
    if (dx0 >= dx1 || dy0 >= dy1) {
        return true;
    }
    if (sx1 - sx0 != (dx1 - dx0 - 1) * 256 ||
        sy1 - sy0 != (dy1 - dy0 - 1) * 256) {
        return false;                   /* It changes the size */
    }
    if (cntl & A2D_SCISSOR) {
        uint32_t stl = g->regs[GRAS_A2D_SCISSOR_TL];
        uint32_t sbr = g->regs[GRAS_A2D_SCISSOR_BR];

        x0 = MAX(x0, (int)extract32(stl, 0, 14));
        y0 = MAX(y0, (int)extract32(stl, 16, 14));
        x1 = MIN(x1, (int)extract32(sbr, 0, 14) + 1);
        y1 = MIN(y1, (int)extract32(sbr, 16, 14) + 1);
    }
    if (x0 >= x1 || y0 >= y1) {
        return true;
    }
    a6xx_surface_init(&to);
    if (!to.cpp) {
        return false;
    }
    if (extract32(from_info, 8, 2) == TILE_DRAWN) {
        uint32_t offset = g->regs[SP_WINDOW_OFFSET];

        left = extract32(offset, 0, 14);
        top = extract32(offset, 16, 14);
    }
    u = (sx0 + 128) >> 8;
    v = (sy0 + 128) >> 8;
    u += x0 - dx0;
    v += y0 - dy0;
    if (u < left || v < top || u + x1 - x0 > extract32(size, 0, 15) ||
        v + y1 - y0 > extract32(size, 15, 15)) {
        return false;
    }
    u -= left;
    v -= top;

    gmem_base = from - a6xx_reg64(g->regs, UCHE_GMEM_RANGE_MIN);
    bin_w = (extract32(g->regs[TPL1_A2D_SRC_PITCH], 9, 15) << 6) /
            (to.cpp * samples);
    for (int i = 0; i < MAX_SLOTS; i++) {
        GlSlot *o = &m->slot[i];

        if (o->valid && o->gmem_base == gmem_base && o->samples == samples &&
            o->is_depth == is_depth && o->bin_w == bin_w &&
            (o->fmt == from_fmt ||
             (rgba && (o->fmt == A6XX_FMT_RGBA8 ||
                       o->fmt == A6XX_FMT_RGBX8))) &&
            u + x1 - x0 <= o->bin_w && v + y1 - y0 <= o->bin_h &&
            (o->filled || o->dirty_on_cpu || o->has_clear ||
             o->has_clear_stencil) && (!s || o->use_seq > s->use_seq)) {
            s = o;
        }
    }
    if (!s || s->dirty_on_cpu) {
        return false;
    }
    if (extract32(from_info, 8, 2) == TILE_DRAWN &&
        (!s->has_last_off || s->last_off_x != left || s->last_off_y != top)) {
        return false;
    }
    mean = samples > 1 && A2D_IFMT(cntl) < IFMT_INTEGER &&
           (from_info & A2D_SRC_AVERAGE);
    clear_if_due(m, s);
    if (!store_to_memory(g, m, s, &to, x0, y0, x1, y1, u, v, mean,
                         mean && from_srgb && s->srgb_view)) {
        return false;
    }
    m->stat.blits++;
    return true;
}

/* Textures */

static GLuint get_sampler(MsmA6xxGfx *g, MsmA6xxMetal *m, const uint32_t *w)
{
    bool mag = extract32(w[0], 1, 2), min = extract32(w[0], 3, 2);
    bool mip = extract32(w[0], 0, 1);
    GlSampler *s;
    float border[4] = { };
    GLuint n;

    if (extract32(w[0], 5, 3) == WRAP_BORDER ||
        extract32(w[0], 8, 3) == WRAP_BORDER) {
        if (w[2] & BIT(4)) {
            border[0] = border[1] = border[2] = extract32(w[2], 3, 1);
            border[3] = extract32(w[2], 2, 1);
        } else {
            a6xx_read_bytes(g, a6xx_reg64(g->regs, TPL1_GFX_BORDER_COLOR_BASE) +
                            (uint64_t)(w[2] >> 7) * BORDER_COLOR_SIZE, border,
                            sizeof(border));
        }
    }
    for (int i = 0; i < MAX_SAMPLERS; i++) {
        s = &m->sampler[i];
        if (s->used && !memcmp(s->words, w, sizeof(s->words)) &&
            !memcmp(s->border, border, sizeof(border))) {
            return s->name;
        }
    }
    s = &m->sampler[m->next_sampler++ % MAX_SAMPLERS];
    if (s->used) {
        gl.DeleteSamplers(1, &s->name);
    }
    gl.CreateSamplers(1, &n);
    s->used = true;
    s->name = n;
    memcpy(s->words, w, sizeof(s->words));
    memcpy(s->border, border, sizeof(border));
    gl.SamplerParameteri(n, GL_TEXTURE_MAG_FILTER, mag ? GL_LINEAR : GL_NEAREST);
    gl.SamplerParameteri(n, GL_TEXTURE_MIN_FILTER,
                         min ? (mip ? GL_LINEAR_MIPMAP_LINEAR :
                                      GL_LINEAR_MIPMAP_NEAREST) :
                               (mip ? GL_NEAREST_MIPMAP_LINEAR :
                                      GL_NEAREST_MIPMAP_NEAREST));
    gl.SamplerParameteri(n, GL_TEXTURE_WRAP_S, wrap_mode(extract32(w[0], 5, 3)));
    gl.SamplerParameteri(n, GL_TEXTURE_WRAP_T, wrap_mode(extract32(w[0], 8, 3)));
    gl.SamplerParameterf(n, GL_TEXTURE_LOD_BIAS,
                         sextract32(w[0], 19, 13) / 256.0f);
    if (!extract32(w[1], 5, 1)) {
        float lod = extract32(w[1], 20, 12) / 256.0f;

        gl.SamplerParameterf(n, GL_TEXTURE_MIN_LOD, lod);
        gl.SamplerParameterf(n, GL_TEXTURE_MAX_LOD,
                             MAX(extract32(w[1], 8, 12) / 256.0f, lod));
    }
    gl.SamplerParameterfv(n, GL_TEXTURE_BORDER_COLOR, border);
    return n;
}

/* A hash of memory. It only has to notice changes, and to be fast. */
static uint64_t hash_memory(MsmA6xxGfx *g, uint64_t addr, uint64_t len,
                            uint64_t hash)
{
    uint64_t h[4] = { hash, hash ^ 1, hash ^ 2, hash ^ 3 };

    while (len) {
        uint32_t n = MIN(len, A6XX_PAGE_SIZE - addr % A6XX_PAGE_SIZE);
        const uint8_t *p = a6xx_host(g, addr, false);
        uint32_t i = 0;

        for (; i + 32 <= n; i += 32) {
            for (int k = 0; k < 4; k++) {
                h[k] = rol64(h[k] ^ ldq_le_p(p + i + k * 8), 29) *
                       0x9e3779b97f4a7c15ull;
            }
        }
        for (; i < n; i++) {
            h[0] = rol64(h[0] ^ p[i], 29) * 0x9e3779b97f4a7c15ull;
        }
        addr += n;
        len -= n;
    }
    hash = h[0];
    for (int k = 1; k < 4; k++) {
        hash = rol64(hash, 23) * 0xff51afd7ed558ccdull ^ h[k];
    }
    return hash;
}

typedef struct TexLevel {
    A6xxSurface s;
    uint32_t w, h, bytes;
} TexLevel;

/* A texture's place in memory, as levels or as the planes of a video */
typedef struct TexLayout {
    uint8_t fmt;
    uint8_t planes;
    unsigned num;               /* Of levels or planes */
    TexLevel level[A6XX_MAX_LEVELS];
} TexLayout;

static bool get_layout(const uint32_t *c, TexLayout *l)
{
    uint8_t type = extract32(c[2], 29, 3);
    uint8_t swap = extract32(c[0], 30, 2);
    bool tiled = extract32(c[0], 0, 2), tile_all = c[3] & BIT(27);
    uint32_t w = MAX(extract32(c[1], 0, 15), 1);
    uint32_t h = type == TEX_1D ? 1 : MAX(extract32(c[1], 15, 15), 1);
    uint32_t pitch = extract32(c[2], 7, 22);
    uint32_t align = 64u << extract32(c[2], 0, 4);
    uint64_t addr = (uint64_t)extract32(c[5], 0, 17) << 32 | (c[4] & ~31u);

    l->fmt = extract32(c[0], 22, 8);
    l->planes = l->fmt == A6XX_FMT_NV12 || l->fmt == A6XX_FMT_NV12_4R ? 2 :
                l->fmt == A6XX_FMT_YV12 ? 3 : 0;
    if ((type != TEX_2D && type != TEX_1D) || w > 16384 || h > 16384) {
        return false;
    }
    l->num = l->planes ? l->planes :
             MIN(extract32(c[0], 16, 4) + 1, 32 - clz32(MAX(w, h)));
    for (unsigned i = 0; i < l->num; i++) {
        TexLevel *v = &l->level[i];

        if (l->planes) {
            v->w = i ? DIV_ROUND_UP(w, 2) : w;
            v->h = i ? DIV_ROUND_UP(h, 2) : h;
            if (i) {
                addr = (uint64_t)extract32(c[6 + i * 2], 0, 17) << 32 |
                       (c[5 + i * 2] & ~31u);
            }
            v->s = (A6xxSurface) {
                .base = addr, .tiled = tiled,
                .pitch = i ? extract32(c[6], 8, 24) : pitch,
                .fmt = i && l->planes == 2 ? A6XX_FMT_RG8 : A6XX_FMT_R8,
            };
        } else {
            v->w = MAX(w >> i, 1);
            v->h = MAX(h >> i, 1);
            v->s = (A6xxSurface) {
                .base = addr, .fmt = l->fmt, .swap = swap,
                .pitch = i ? ROUND_UP(pitch >> i, align) : pitch,
                .tiled = tiled && (tile_all || v->w >= 16),
            };
        }
        a6xx_surface_init(&v->s);
        v->bytes = v->s.pitch * (v->s.tiled ?
                                 ROUND_UP(v->h, v->s.cpp == 1 ? 32 : 16) :
                                 v->h);
        addr += v->bytes;
        if (!v->s.cpp || v->bytes > UPLOAD_SIZE / 2) {
            return false;
        }
    }
    return true;
}

static bool load_video(MsmA6xxGfx *g, MsmA6xxMetal *m, GLuint tex,
                       const TexLayout *l)
{
    const TexLevel *y = &l->level[0], *c = &l->level[1];
    uint32_t start[3] = { }, bytes = 0, off;
    YuvParams p = {
        .w = y->w, .h = y->h, .planes = l->planes, .tiled = y->s.tiled,
        .y_pitch = y->s.pitch, .y_sx = y->s.tiles.shift_x,
        .y_sy = y->s.tiles.shift_y, .y_banks = y->s.tiles.banks,
        .c_pitch = c->s.pitch, .c_sx = c->s.tiles.shift_x,
        .c_sy = c->s.tiles.shift_y, .c_banks = c->s.tiles.banks,
        .c_cpp = c->s.cpp,
    };

    for (unsigned i = 0; i < l->num; i++) {
        start[i] = bytes;
        bytes += ROUND_UP(l->level[i].bytes, 64);
    }
    p.u_off = start[1];
    p.v_off = start[l->num - 1];
    off = upload_alloc(g, m, bytes);
    if (off == UINT32_MAX) {
        return false;
    }
    for (unsigned i = 0; i < l->num; i++) {
        a6xx_read_bytes(g, l->level[i].s.base, m->up + off + start[i],
                        l->level[i].bytes);
    }
    gl.UseProgram(m->yuv);
    gl.Uniform1uiv(0, sizeof(p) / 4, (const GLuint *)&p);
    gl.BindBufferRange(GL_SHADER_STORAGE_BUFFER, 0, m->up_buf, off,
                       ROUND_UP(bytes, 16));
    gl.BindImageTexture(0, tex, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA8);
    gl.DispatchCompute(DIV_ROUND_UP(p.w, 8), DIV_ROUND_UP(p.h, 8), 1);
    gl.MemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT);
    m->pending = true;
    return true;
}

static bool load_level(MsmA6xxGfx *g, MsmA6xxMetal *m, GLuint tex,
                       unsigned level, const TexLevel *l, GLenum format,
                       bool convert)
{
    A6xxSurface s = l->s;
    uint32_t bytes = l->bytes, off;
    LoadParams p = {
        .w = l->w, .h = l->h, .pitch = s.pitch, .cpp = s.cpp,
        .tiled = s.tiled, .shift_x = s.tiles.shift_x,
        .shift_y = s.tiles.shift_y, .banks = s.tiles.banks, .swap = s.swap,
    };

    if (convert) {
        p = (LoadParams) { .w = l->w, .h = l->h };
        p.cpp = format == GL_RGBA16F ? 8 : 4;
        p.pitch = p.w * p.cpp;
        bytes = p.pitch * p.h;
    }
    off = upload_alloc(g, m, bytes);
    if (off == UINT32_MAX) {
        return false;
    }
    if (!convert) {
        a6xx_read_bytes(g, s.base, m->up + off, bytes);
    } else {
        s.srgb = false;         /* The texture's format does this */
        for (uint32_t y = 0; y < l->h; y++) {
            for (uint32_t x = 0; x < l->w; x++) {
                uint8_t px[16], *to = m->up + off + y * p.pitch + x * p.cpp;
                float c[4];

                a6xx_read_bytes(g, s.base + a6xx_offset(&s, x, y), px, s.cpp);
                a6xx_unpack(&s, px, false, c);
                if (p.cpp == 8) {
                    stq_le_p(to, (uint64_t)a6xx_float_to_half(c[0]) |
                             (uint64_t)a6xx_float_to_half(c[1]) << 16 |
                             (uint64_t)a6xx_float_to_half(c[2]) << 32 |
                             (uint64_t)a6xx_float_to_half(c[3]) << 48);
                    continue;
                }
                for (int k = 0; k < 4; k++) {
                    to[k] = c[k] > 0 ? MIN(c[k], 1.0f) * 255.0f + 0.5f : 0;
                }
            }
        }
    }
    load_texture(m, tex, level, off, bytes, &p);
    return true;
}

/* The texture that a descriptor is for, as it is in memory now, or NULL */
static GlTexture *get_texture(MsmA6xxGfx *g, MsmA6xxMetal *m,
                              const uint32_t *c)
{
    uint32_t where = (c[4] / 4096 ^ c[1] * 2654435761u ^ c[0] >> 16 ^ c[5]);
    bool convert = false, fits;
    GlTexture *t = NULL;
    TexLayout l;
    GLenum format;
    GLint order[4];
    uint64_t hash = 1, start = UINT64_MAX, end = 0;

    for (int i = 0; i < TEX_PROBES; i++) {
        GlTexture *o = &m->texture[(where + i) % MAX_TEXTURES];

        if (o->used && !memcmp(o->desc, c, sizeof(o->desc))) {
            o->use_seq = ++m->use_seq;
            if (!o->stale) {
                m->stat.tex_hits++;
                return o;
            }
            t = o;
            break;
        }
        if (!t || o->use_seq < t->use_seq) {
            t = o;
        }
    }
    fits = t->used && !memcmp(t->desc, c, sizeof(t->desc));

    if (!get_layout(c, &l) || a6xx_gmem_page(g, l.level[0].s.base)) {
        GLOG("texture refused: type %u, format 0x%02x%s",
             extract32(c[2], 29, 3), l.fmt,
             a6xx_gmem_page(g, l.level[0].s.base) ? ", in GMEM" : "");
        return NULL;
    }
    format = l.planes ? GL_RGBA8 :
             texture_format(l.fmt, l.level[0].s.swap, extract32(c[0], 2, 1),
                            &convert);
    if (!format) {
        GLOG("texture refused: format 0x%02x", l.fmt);
        return NULL;
    }
    for (unsigned i = 0; i < l.num; i++) {
        const TexLevel *v = &l.level[i];

        flush_if_overlapping(g, m, v->s.base, v->s.base + v->bytes);
        start = MIN(start, v->s.base);
        end = MAX(end, v->s.base + v->bytes);
        hash = hash_memory(g, v->s.base, v->bytes, hash);
    }
    if (fits && t->hash == hash) {
        t->stale = false;
        m->stat.tex_same++;
        return t;
    }
    m->stat.tex_loads++;

    if (!fits) {
        if (t->used) {
            if (m->num_dead == MAX_DEAD) {
                return NULL;
            }
            m->dead[m->num_dead++] = t->name;
        }
        t->used = true;
        t->name = new_texture(GL_TEXTURE_2D);
        memcpy(t->desc, c, sizeof(t->desc));
        t->width = l.level[0].w;
        t->height = l.level[0].h;
        gl.TextureStorage2D(t->name, l.planes ? 1 : l.num, format, t->width,
                            t->height);
        for (int i = 0; i < 4; i++) {
            unsigned sw = extract32(c[0], 4 + i * 3, 3);

            order[i] = swizzle(sw);
            if (sw > 3 || convert) {
                continue;
            }
            if (l.fmt == A6XX_FMT_RGBX8 && sw == 3) {
                order[i] = GL_ONE;
            } else if (l.fmt == A6XX_FMT_A8) {
                order[i] = sw == 3 ? GL_RED : GL_ZERO;
            } else if (l.fmt == A6XX_FMT_L8A8) {
                order[i] = sw == 3 ? GL_GREEN : GL_RED;
            }
        }
        gl.TextureParameteriv(t->name, GL_TEXTURE_SWIZZLE_RGBA, order);
    }
    t->use_seq = ++m->use_seq;
    t->addr_start = start;
    t->addr_end = end;
    t->hash = hash;
    t->stale = true;            /* Until it is complete */
    if (l.planes) {
        if (!load_video(g, m, t->name, &l)) {
            t->hash = 0;
            return NULL;
        }
    } else {
        for (unsigned i = 0; i < l.num; i++) {
            if (!load_level(g, m, t->name, i, &l.level[i], format, convert)) {
                t->hash = 0;
                return NULL;
            }
        }
    }
    t->stale = false;
    return t;
}

/* ---- From ir3 to GLSL: the Fragment Shader Compiler ---- */

typedef struct GlslEmit {
    GString *s;
    const A6xxShader *sh;
    const GlProgKey *key;
    uint8_t num_tex;
    GlTexBind tex[MAX_TEX_BINDINGS];
    uint8_t num_ubo;
    GlUboBind ubo[MAX_UBO_BINDINGS];
    bool ok;
    bool has_cf;
    bool has_rel_reg;
    bool used_r[256];
    bool used_hr[128];
    uint32_t shps_end;  /* PC after SHPE, if preamble exists */
    const char *fail_reason;
    uint32_t fail_cat, fail_opc, fail_extra;
} GlslEmit;

static void glsl_append_r(GlslEmit *e, GString *s, uint32_t idx)
{
    idx &= 0xffu;
    if (!e->has_rel_reg) {
        e->used_r[idx] = true;
        g_string_append_printf(s, "r%u", idx);
    } else {
        g_string_append_printf(s, "r[%u]", idx);
    }
}

static void glsl_append_h_get(GlslEmit *e, GString *s, uint32_t idx, bool is_f)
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
        g_string_append_printf(s, "rget_h(%u, %d, %d)",
                               idx, e->sh->merged ? 1 : 0, is_f ? 1 : 0);
    }
}

static void glsl_append_h_set(GlslEmit *e, GString *s, uint32_t idx,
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
        g_string_append_printf(s, "rset_h(%u, %s, %d, %d);",
                               idx, val_expr, e->sh->merged ? 1 : 0, is_f ? 1 : 0);
    }
}

static int glsl_add_tex(GlslEmit *e, bool bindless, uint8_t base,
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
    if (e->num_tex >= MAX_TEX_BINDINGS) {
        e->ok = false;
        return 0;
    }
    int idx = e->num_tex++;
    e->tex[idx] = (GlTexBind){
        .bindless = bindless, .desc_base = base,
        .tex_num = tnum, .samp_num = snum, .need_samp = need_samp,
    };
    return idx;
}

static int glsl_add_ubo(GlslEmit *e, bool bindless, uint8_t base, uint8_t num)
{
    for (int i = 0; i < e->num_ubo; i++) {
        if (e->ubo[i].bindless == bindless && e->ubo[i].desc_base == base &&
            e->ubo[i].ubo_num == num) {
            return i;
        }
    }
    if (e->num_ubo >= MAX_UBO_BINDINGS) {
        e->ok = false;
        return 0;
    }
    int idx = e->num_ubo++;
    e->ubo[idx] = (GlUboBind){
        .bindless = bindless, .desc_base = base, .ubo_num = num,
    };
    return idx;
}

static void glsl_emit_src(GlslEmit *e, const A6xxSrc *src, unsigned rpt,
                         int interp /* 0=float, 1=int, 2=bits */,
                         const char *var)
{
    int32_t num = src->num + (src->repeat ? (int32_t)rpt : 0);
    GString *s = e->s;

    g_string_append_printf(s, "  uint %s = ", var);
    switch (src->kind) {
    case A6XX_SRC_REG:
        if (src->half) {
            glsl_append_h_get(e, s, (uint32_t)num, interp == 0);
        } else {
            glsl_append_r(e, s, (uint32_t)num);
        }
        break;
    case A6XX_SRC_CONST:
        if (src->half && interp == 0) {
            g_string_append_printf(s, "h2f(f2h(C(%uu)))",
                                   (uint32_t)num % A6XX_NUM_CONSTS);
        } else {
            g_string_append_printf(s, "C(%uu)", (uint32_t)num % A6XX_NUM_CONSTS);
        }
        break;
    case A6XX_SRC_IMMEDIATE:
        g_string_append_printf(s, "0x%08xu", (uint32_t)src->num);
        break;
    case A6XX_SRC_REL_CONST:
        g_string_append_printf(s, "C((uint(%d + int(s16(", num);
        glsl_append_r(e, s, A6XX_REG_A0);
        g_string_append_printf(s, ")))) %% %uu)", A6XX_NUM_CONSTS);
        break;
    default: /* A6XX_SRC_REL_REG */
        if (src->half) {
            g_string_append_printf(s, "rget_h(uint(%d + int(s16(r[%u]))) & 0xffu, %d, %d)",
                                   num, A6XX_REG_A0, e->sh->merged ? 1 : 0,
                                   interp == 0 ? 1 : 0);
        } else {
            g_string_append_printf(s, "r[uint(%d + int(s16(r[%u]))) & 0xffu]",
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
                g_string_append_printf(s, "  { int _n = int(s16(%s)); ", var);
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

static void glsl_emit_dst(GlslEmit *e, const A6xxInstr *in, unsigned rpt,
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
            glsl_append_h_set(e, s, d, val_expr, is_float);
            g_string_append(s, "\n");
        } else {
            g_string_append(s, "  ");
            glsl_append_r(e, s, d);
            g_string_append_printf(s, " = %s;\n", val_expr);
        }
    } else {
        int32_t off = sextract32(in->dst, 0, 8) + (int32_t)rpt;
        if (in->dst_half) {
            g_string_append_printf(s,
                "  rset_h(uint(%d + int(s16(r[%u]))) & 0xffu, %s, %d, %d);\n",
                off, A6XX_REG_A0, val_expr, e->sh->merged ? 1 : 0,
                is_float ? 1 : 0);
        } else {
            g_string_append_printf(s,
                "  r[uint(%d + int(s16(r[%u]))) & 0xffu] = %s;\n",
                off, A6XX_REG_A0, val_expr);
        }
    }
}

static void glsl_emit_pred(GlslEmit *e, const A6xxInstr *in, const char *pvar)
{
    GString *s = e->s;
    g_string_append(s, "  bool _pa = (");
    glsl_append_r(e, s, A6XX_REG_P0 + (in->comp[0] & 3));
    g_string_append_printf(s, " != 0u) ^^ %s;\n", in->inv[0] ? "true" : "false");
    if (in->opc == OPC_BR && (in->cond == BR_OR || in->cond == BR_AND)) {
        g_string_append(s, "  bool _pb = (");
        glsl_append_r(e, s, A6XX_REG_P0 + (in->comp[1] & 3));
        g_string_append_printf(s, " != 0u) ^^ %s;\n", in->inv[1] ? "true" : "false");
        g_string_append_printf(s, "  bool %s = _pa %s _pb;\n",
                               pvar, in->cond == BR_OR ? "||" : "&&");
    } else {
        g_string_append_printf(s, "  bool %s = _pa;\n", pvar);
    }
}

static void glsl_emit_instr(GlslEmit *e, uint32_t pc, const A6xxInstr *in)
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
                g_string_append_printf(s, "  pc = %u;\n", pc + in->target);
            }
            break;
        case OPC_END:
            if (e->has_cf) {
                g_string_append(s, "  pc = ~0u;\n");
            }
            break;
        case OPC_KILL:
            g_string_append(s, "  {\n");
            glsl_emit_pred(e, in, "_kill");
            g_string_append(s, "  if (_kill) discard;\n  }\n");
            break;
        case OPC_JUMP:
            g_string_append_printf(s, "  pc = %u;\n", pc + in->target);
            break;
        case OPC_BR:
            if (in->cond == BR_CONST) {
                bool taken = (e->key->branch_consts >> extract32(in->hi, 0, 5)) & 1;
                g_string_append_printf(s, "  pc = %u;\n",
                                       taken ? pc + in->target : pc + 1);
            } else if (in->cond <= BR_AND || in->cond == BR_ANY || in->cond == BR_ALL) {
                glsl_emit_pred(e, in, "_br");
                g_string_append_printf(s, "  pc = _br ? %uu : %uu;\n",
                                       pc + in->target, pc + 1);
            } else {
                e->ok = false;
            }
            break;
        case OPC_PREDT:
            g_string_append(s, "  pc = (");
            glsl_append_r(e, s, A6XX_REG_P0);
            g_string_append_printf(s, " == 0u) ? %uu : %uu;\n",
                                   pc + in->target, pc + 1);
            break;
        case OPC_PREDF:
            g_string_append(s, "  pc = (");
            glsl_append_r(e, s, A6XX_REG_P0);
            g_string_append_printf(s, " != 0u) ? %uu : %uu;\n",
                                   pc + in->target, pc + 1);
            break;
        case OPC_BKT:
            g_string_append_printf(s, "  pc = %uu;\n", pc + in->target);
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
                    glsl_append_h_get(e, s, from[i], false);
                } else {
                    glsl_append_r(e, s, from[i]);
                }
                g_string_append(s, ";\n");
            }
            for (unsigned i = 0; i < n; i++) {
                char vbuf[16];
                snprintf(vbuf, sizeof(vbuf), "_m[%u]", i);
                g_string_append(s, "    ");
                if (in->dst_half) {
                    glsl_append_h_set(e, s, to[i], vbuf, false);
                    g_string_append(s, "\n");
                } else {
                    glsl_append_r(e, s, to[i]);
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
            glsl_emit_src(e, &in->src[0], r, from_f ? 0 : 2, "_a");
            if (copy || (from_f && to_f)) {
                g_string_append_printf(s, "    _t[%u] = _a;\n", r);
            } else if (from_f && !to_f) {
                const char *clamp_expr =
                    in->type == A6XX_U16 ? "clamp(asf(_a), 0.0f, 65535.0f)" :
                    in->type == A6XX_S16 ? "clamp(asf(_a), -32768.0f, 32767.0f)" :
                    in->type == A6XX_U8  ? "clamp(asf(_a), 0.0f, 255.0f)" :
                    in->type == A6XX_S8  ? "clamp(asf(_a), -128.0f, 127.0f)" :
                    in->type == A6XX_U32 ? "clamp(asf(_a), 0.0f, 4294967040.0f)" :
                                           "clamp(asf(_a), -2147483648.0f, 2147483520.0f)";
                const char *cast = (in->type == A6XX_U16 || in->type == A6XX_U8 || in->type == A6XX_U32)
                                   ? "uint" : "int";
                g_string_append_printf(s,
                    "    { float _f = asf(_a); _t[%u] = isnan(_f) ? 0u : uint(%s(%s)); }\n",
                    r, cast, clamp_expr);
            } else if (!from_f && to_f) {
                const char *conv =
                    in->src_type == A6XX_U16 ? "float(_a & 0xffffu)" :
                    in->src_type == A6XX_S16 ? "float(s16(_a & 0xffffu))" :
                    in->src_type == A6XX_U8  ? "float(_a & 0xffu)" :
                    in->src_type == A6XX_S8  ? "float(s8(_a & 0xffu))" :
                    in->src_type == A6XX_S32 ? "float(int(_a))" :
                                               "float(_a)";
                g_string_append_printf(s, "    _t[%u] = asu(%s);\n", r, conv);
            } else {
                const char *conv =
                    in->src_type == A6XX_U16 ? "(_a & 0xffffu)" :
                    in->src_type == A6XX_S16 ? "uint(int(s16(_a & 0xffffu)))" :
                    in->src_type == A6XX_U8  ? "(_a & 0xffu)" :
                    in->src_type == A6XX_S8  ? "uint(int(s8(_a & 0xffu)))" : "_a";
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
            glsl_emit_dst(e, in, r, buf, to_f);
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
            glsl_emit_src(e, &in->src[0], r, in->opc == BARY_F ? 1 : interp, "_a");
            glsl_emit_src(e, &in->src[1], r, interp, "_b");
            if (interp == 1) {
                if (in->src[0].half) {
                    g_string_append_printf(s, "    _a = %s;\n",
                        is_signed ? "uint(int(s16(_a)))" : "(_a & 0xffffu)");
                }
                if (in->src[1].half) {
                    g_string_append_printf(s, "    _b = %s;\n",
                        is_signed ? "uint(int(s16(_b)))" : "(_b & 0xffffu)");
                }
            }
            const char *cmp_op =
                in->cond == 0 ? "<" : in->cond == 1 ? "<=" :
                in->cond == 2 ? ">" : in->cond == 3 ? ">=" :
                in->cond == 4 ? "==" : "!=";

            switch (in->opc) {
            case ADD_F:
                g_string_append_printf(s, "    _t[%u] = asu(asf(_a) + asf(_b));\n", r);
                break;
            case MUL_F:
                g_string_append_printf(s, "    _t[%u] = asu(asf(_a) * asf(_b));\n", r);
                break;
            case MUL_F_MUL2:
            case MUL_F_DIV2:
                g_string_append_printf(s, "    _t[%u] = asu(asf(_a) * asf(_b) * %s);\n",
                                       r, in->opc == MUL_F_MUL2 ? "2.0f" : "0.5f");
                break;
            case ADD_F_MUL2:
            case ADD_F_DIV2:
                g_string_append_printf(s, "    _t[%u] = asu((asf(_a) + asf(_b)) * %s);\n",
                                       r, in->opc == ADD_F_MUL2 ? "2.0f" : "0.5f");
                break;
            case MIN_F:
                g_string_append_printf(s,
                    "    { float _fa = asf(_a), _fb = asf(_b); _t[%u] = (isnan(_fb) || _fa < _fb) ? _a : _b; }\n", r);
                break;
            case MAX_F:
                g_string_append_printf(s,
                    "    { float _fa = asf(_a), _fb = asf(_b); _t[%u] = (isnan(_fb) || _fa > _fb) ? _a : _b; }\n", r);
                break;
            case SIGN_F:
                g_string_append_printf(s,
                    "    { float _fa = asf(_a); _t[%u] = asu(sign(_fa)); }\n", r);
                break;
            case CMPS_F:
                g_string_append_printf(s, "    _t[%u] = (asf(_a) %s asf(_b)) ? 1u : 0u;\n", r, cmp_op);
                break;
            case CMPV_F:
                g_string_append_printf(s, "    _t[%u] = (asf(_a) %s asf(_b)) ? 0xffffffffu : 0u;\n", r, cmp_op);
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
                g_string_append_printf(s, "    _t[%u] = asu(floor(asf(_a)));\n", r);
                break;
            case CEIL_F:
                g_string_append_printf(s, "    _t[%u] = asu(ceil(asf(_a)));\n", r);
                break;
            case RNDNE_F:
                g_string_append_printf(s, "    _t[%u] = asu(roundEven(asf(_a)));\n", r);
                break;
            case RNDAZ_F:
                g_string_append_printf(s, "    _t[%u] = asu(round_away(asf(_a)));\n", r);
                break;
            case TRUNC_F:
                g_string_append_printf(s, "    _t[%u] = asu(trunc(asf(_a)));\n", r);
                break;
            case ADD_U:
            case ADD_S:
                if (in->sat) {
                    if (in->opc == ADD_S) {
                        g_string_append_printf(s, "    _t[%u] = %s(int(_a), int(_b));\n",
                            r, in->dst_half ? "add_sat16" : "add_sat32");
                    } else {
                        g_string_append_printf(s, "    _t[%u] = %s;\n",
                            r, in->dst_half ? "min(_a + _b, 65535u)" :
                                              "_a + min(_b, ~_a)");
                    }
                } else {
                    g_string_append_printf(s, "    _t[%u] = _a + _b;\n", r);
                }
                break;
            case SUB_U:
            case SUB_S:
                if (in->sat) {
                    if (in->opc == SUB_S) {
                        g_string_append_printf(s, "    _t[%u] = %s(int(_a), int(_b));\n",
                            r, in->dst_half ? "sub_sat16" : "sub_sat32");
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
                g_string_append_printf(s, "    _t[%u] = bitfieldReverse(_a) >> %u;\n",
                                       r, in->src[0].half ? 16u : 0u);
                break;
            case CLZ_B:
                g_string_append_printf(s, "    _t[%u] = _a != 0u ? (clz(_a) - %uu) : 0xffffffffu;\n",
                                       r, in->src[0].half ? 16u : 0u);
                break;
            case CLZ_S:
                g_string_append_printf(s,
                    "    { uint _v = int(_a) < 0 ? ~_a : _a; _t[%u] = _v != 0u ? (clz(_v) - %uu) : 0xffffffffu; }\n",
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
                            "    { uint _fv = asu(tri_var(%uu, 0u));\n"
                            "      _t[%u] = %s; }\n",
                            vi, r,
                            in->dst_half ? "f2h(_fv)" : "_fv");
                    } else {
                        g_string_append_printf(s,
                            "    { uint _vi = _a %% %uu; uint _fv = asu(tri_var(_vi, 0u));\n"
                            "      _t[%u] = %s; }\n",
                            A6XX_NUM_VARYINGS, r,
                            in->dst_half ? "f2h(_fv)" : "_fv");
                    }
                } else {
                    glsl_emit_src(e, &js, 0, 0, "_j");
                    if (in->src[0].kind == A6XX_SRC_IMMEDIATE) {
                        unsigned vi = (in->src[0].num + (in->src[0].repeat ? r : 0)) % A6XX_NUM_VARYINGS;
                        g_string_append_printf(s,
                            "    { float _v = tri_var(%uu, 0u) + asf(_b) * tri_var(%uu, 1u) + asf(_j) * tri_var(%uu, 2u);\n"
                            "      _t[%u] = asu(_v); }\n",
                            vi, vi, vi, r);
                    } else {
                        g_string_append_printf(s,
                            "    { uint _vi = _a %% %uu;\n"
                            "      float _v = tri_var(_vi, 0u) + asf(_b) * tri_var(_vi, 1u) + asf(_j) * tri_var(_vi, 2u);\n"
                            "      _t[%u] = asu(_v); }\n",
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
                g_string_append_printf(s, "    _t[%u] = uint(bitCount(_a));\n", r);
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
            glsl_emit_dst(e, in, r, buf, is_f);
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
            glsl_emit_src(e, &in->src[0], r, interp, "_a");
            glsl_emit_src(e, &in->src[1], r, interp, "_b");
            glsl_emit_src(e, &in->src[2], r, interp, "_c");
            switch (in->opc) {
            case MAD_F16:
            case MAD_F32:
                g_string_append_printf(s,
                    "    _t[%u] = asu(asf(_a) * asf(_b) + asf(_c));\n", r);
                break;
            case MAD_F16_MUL2:
            case MAD_F32_MUL2:
            case MAD_F16_DIV2:
            case MAD_F32_DIV2:
                g_string_append_printf(s,
                    "    _t[%u] = asu((asf(_a) * asf(_b) + asf(_c)) * %s);\n",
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
                                       r, in->src[1].half ? "int(s16(_b))" : "int(_b)");
                break;
            case SEL_F16:
            case SEL_F32:
                g_string_append_printf(s, "    _t[%u] = (asf(_b) >= 0.0f) ? _a : _c;\n", r);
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
            glsl_emit_dst(e, in, r, buf, is_f);
        }
        g_string_append(s, "  }\n");
        break;
    }

    case 4: {
        g_string_append(s, "  { uint _t[4];\n");
        for (unsigned r = 0; r <= in->repeat; r++) {
            g_string_append(s, "    {\n");
            glsl_emit_src(e, &in->src[0], r, 0, "_a");
            const char *fn = NULL;
            switch (in->opc) {
            case RCP:   fn = "1.0f / asf(_a)"; break;
            case RSQ:
            case HRSQ:  fn = "inversesqrt(asf(_a))"; break;
            case LOG2:
            case HLOG2: fn = "log2(asf(_a))"; break;
            case EXP2:
            case HEXP2: fn = "exp2(asf(_a))"; break;
            case SIN:   fn = "sin(asf(_a))"; break;
            case COS:   fn = "cos(asf(_a))"; break;
            case SQRT:  fn = "sqrt(asf(_a))"; break;
            default:    e->ok = false; return;
            }
            g_string_append_printf(s, "    _t[%u] = asu(%s);\n", r, fn);
            if (in->sat) {
                g_string_append_printf(s, "    _t[%u] = sat_f(_t[%u]);\n", r, r);
            }
            g_string_append(s, "    }\n");
        }
        for (unsigned r = 0; r <= in->repeat; r++) {
            char buf[16];
            snprintf(buf, sizeof(buf), "_t[%u]", r);
            glsl_emit_dst(e, in, r, buf, true);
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
                glsl_emit_src(e, &cs, 0, 0, "_a");
                g_string_append_printf(s, "    _t[%u] = asu(%s(asf(_a)));\n    }\n",
                                       c, is_y ? "dFdy" : "dFdx");
            }
            for (unsigned c = 0; c < 4; c++) {
                if (in->wrmask & BIT(c)) {
                    char buf[16];
                    snprintf(buf, sizeof(buf), "_t[%u]", c);
                    glsl_emit_dst(e, in, c, buf, in->type == A6XX_F16 || in->type == A6XX_F32);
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
        int tid = glsl_add_tex(e, bindless, base, tnum, snum, need_samp);
        bool whole = (in->opc <= A6XX_ISAMM || in->opc == A6XX_GETSIZE);
        bool out_f = (in->type == A6XX_F16 || in->type == A6XX_F32);

        g_string_append(s, "  {\n");
        A6xxSrc s0 = in->src[0], s1 = in->src[0];
        s1.num += 1;
        glsl_emit_src(e, &s0, 0, whole ? 1 : 0, "_u");
        glsl_emit_src(e, &s1, 0, whole ? 1 : 0, "_v");
        if (in->flags & A6XX_TEX_PROJ) {
            A6xxSrc sp = in->src[0];
            sp.num += 2;
            glsl_emit_src(e, &sp, 0, 0, "_pw");
            g_string_append(s,
                "    float _invw = 1.0f / asf(_pw);\n"
                "    vec2 _uv = vec2(asf(_u) * _invw, asf(_v) * _invw);\n");
        } else if (!whole) {
            g_string_append(s, "    vec2 _uv = vec2(asf(_u), asf(_v));\n");
        }

        if (in->opc == A6XX_SAM) {
            g_string_append_printf(s, "    vec4 _res = texture(tex[%d], _uv * tex_scale[%d].xy);\n", tid, tid);
        } else if (in->opc == A6XX_SAML) {
            glsl_emit_src(e, &in->src[1], 0, 0, "_lod");
            g_string_append_printf(s, "    vec4 _res = textureLod(tex[%d], _uv * tex_scale[%d].xy, asf(_lod));\n", tid, tid);
        } else if (in->opc == A6XX_SAMB) {
            glsl_emit_src(e, &in->src[1], 0, 0, "_bias");
            g_string_append_printf(s, "    vec4 _res = texture(tex[%d], _uv * tex_scale[%d].xy, asf(_bias));\n", tid, tid);
        } else if (in->opc >= A6XX_GATHER4R && in->opc <= A6XX_GATHER4A) {
            const char *comp = in->opc == A6XX_GATHER4R ? "0" :
                               in->opc == A6XX_GATHER4G ? "1" :
                               in->opc == A6XX_GATHER4B ? "2" : "3";
            g_string_append_printf(s, "    vec4 _res = textureGather(tex[%d], _uv * tex_scale[%d].xy, %s);\n", tid, tid, comp);
        } else if (in->opc == A6XX_ISAM || in->opc == A6XX_ISAML || in->opc == A6XX_ISAMM) {
            if (in->opc == A6XX_ISAML) {
                glsl_emit_src(e, &in->src[1], 0, 1, "_lod");
                g_string_append_printf(s,
                    "    vec4 _res = tex_read(%d, _u, _v, _lod);\n", tid);
            } else {
                g_string_append_printf(s,
                    "    vec4 _res = tex_read(%d, _u, _v, 0u);\n", tid);
            }
        } else if (in->opc == A6XX_GETSIZE || in->opc == A6XX_GETINFO) {
            g_string_append_printf(s, "    uvec4 _ires = tex_size(%d, %s);\n",
                                   tid, in->opc == A6XX_GETSIZE ? "_u" : "0u");
            for (unsigned c = 0; c < 4; c++) {
                if (in->wrmask & BIT(c)) {
                    char buf[24];
                    snprintf(buf, sizeof(buf), "_ires[%u]", c);
                    glsl_emit_dst(e, in, c, buf, false);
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
                    snprintf(buf, sizeof(buf), "asu(_res[%u])", c);
                } else {
                    snprintf(buf, sizeof(buf), "uint(_res[%u])", c);
                }
                glsl_emit_dst(e, in, c, buf, in->type == A6XX_F16);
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
                snprintf(buf, sizeof(buf), "asu(tri_var(%uu, 0u))",
                         (base_v + c) % A6XX_NUM_VARYINGS);
                glsl_emit_dst(e, in, c, buf, false);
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
            int uid = glsl_add_ubo(e, bindless, base, num);

            g_string_append(s, "  { uint _off = ");
            if (offset_imm) {
                g_string_append_printf(s, "%uu;\n", offset * 4u + first);
            } else {
                glsl_append_r(e, s, offset & 0xffu);
                g_string_append_printf(s, " * 4u + %uu;\n", first);
            }
            for (unsigned c = 0; c < comps; c++) {
                char buf[64];
                snprintf(buf, sizeof(buf), "ubo_read(%d, _off + %uu)", uid, c);
                glsl_emit_dst(e, in, c, buf, false);
            }
            g_string_append(s, "  }\n");
        } else if (in->opc == GETSPID || in->opc == GETWID || in->opc == GETFIBERID) {
            glsl_emit_dst(e, in, 0, "0u", false);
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

/*
 * Where the program ends. After that come others, which are not the same each
 * time: a driver puts all that it needs for a frame into the same memory.
 */
static uint32_t glsl_count(const A6xxShader *sh)
{
    uint32_t last = 0;

    for (uint32_t i = 0; i < sh->count; i++) {
        const A6xxInstr *in = &sh->instr[i];

        if (in->cat) {
            continue;
        }
        if (in->opc == OPC_END && i >= last) {
            return i + 1;
        }
        if (in->opc != OPC_END && in->target > 0) {
            last = MAX(last, MIN(i + (uint32_t)in->target, sh->count));
        }
    }
    return sh->count;
}

static bool is_jump(const A6xxInstr *in)
{
    return in->cat == 0 &&
           (in->opc == OPC_JUMP || in->opc == OPC_BR || in->opc == OPC_BKT ||
            in->opc == OPC_PREDT || in->opc == OPC_PREDF ||
            in->opc == OPC_SHPS);
}

static void glsl_note_failure(GlslEmit *e, const A6xxInstr *in)
{
    if (!e->ok && !e->fail_reason) {
        e->fail_reason = "instr";
        e->fail_cat = in->cat;
        e->fail_opc = in->opc;
        e->fail_extra = (in->flags << 8) | in->desc_mode;
    }
}

/*
 * GLSL has no jumps. Each part without one becomes "if it is this one's turn",
 * in the order of the program. That is all if every jump goes forward, as in
 * most programs; otherwise a loop is around it. Drivers need far longer for
 * loops.
 */
static void glsl_emit_blocks(GlslEmit *e, uint32_t count)
{
    const A6xxShader *sh = e->sh;
    g_autofree bool *starts = g_new0(bool, count + 1);
    bool back = false;

    for (uint32_t i = e->shps_end; i < count; i++) {
        const A6xxInstr *in = &sh->instr[i];

        if (is_jump(in)) {
            int64_t to = (int64_t)i + in->target;

            if (to >= 0 && to < count) {
                starts[to] = true;
            }
            back |= in->target <= 0;
        }
        if (is_jump(in) || (in->cat == 0 && in->opc == OPC_END)) {
            starts[i + 1] = true;
        }
    }
    g_string_append_printf(e->s, "  uint pc = %uu;\n", e->shps_end);
    if (back) {
        g_string_append(e->s, "  for (uint _step = 0u; pc != ~0u && "
                        "_step < 4096u; _step++) {\n");
    }
    for (uint32_t i = e->shps_end; i < count && e->ok;) {
        const A6xxInstr *in;

        g_string_append_printf(e->s, "  if (pc == %uu) {\n", i);
        do {
            in = &sh->instr[i];
            glsl_emit_instr(e, i, in);
            glsl_note_failure(e, in);
            i++;
        } while (i < count && e->ok && !starts[i]);
        if (i == count) {
            g_string_append(e->s, "  pc = ~0u;\n");
        } else if (!is_jump(in) && !(in->cat == 0 && in->opc == OPC_END)) {
            g_string_append_printf(e->s, "  pc = %uu;\n", i);
        }
        g_string_append(e->s, "  }\n");
    }
    if (back) {
        g_string_append(e->s, "  }\n");
    }
}

static char *glsl_compile_fs(GlslEmit *e)
{
    const A6xxShader *sh = e->sh;
    const GlProgKey *k = e->key;
    uint32_t count = glsl_count(sh);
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
    for (uint32_t i = 0; i < count; i++) {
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
            glsl_append_r(e, body, persp[i]);
            g_string_append(body, " = asu(bc.y); ");
            glsl_append_r(e, body, persp[i] + 1);
            g_string_append(body, " = asu(bc.z);\n");
        }
        if (linear[i] < A6XX_REG_NONE) {
            g_string_append(body, "  ");
            glsl_append_r(e, body, linear[i]);
            g_string_append(body, " = asu(bcn.y); ");
            glsl_append_r(e, body, linear[i] + 1);
            g_string_append(body, " = asu(bcn.z);\n");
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
        int tid = glsl_add_tex(e, bindless, base, tnum, snum, true);
        bool is_half = (cmd & BIT(26)) != 0;
        unsigned dst_reg = extract32(cmd, 16, 6);
        unsigned wmask = extract32(cmd, 22, 4);

        g_string_append_printf(body,
            "  {\n"
            "    float _pu = tri_var(%uu, 0u) + bc.y * tri_var(%uu, 1u) + bc.z * tri_var(%uu, 2u);\n"
            "    float _pv = tri_var(%uu, 0u) + bc.y * tri_var(%uu, 1u) + bc.z * tri_var(%uu, 2u);\n",
            loc % A6XX_NUM_VARYINGS, loc % A6XX_NUM_VARYINGS, loc % A6XX_NUM_VARYINGS,
            (loc + 1) % A6XX_NUM_VARYINGS, (loc + 1) % A6XX_NUM_VARYINGS, (loc + 1) % A6XX_NUM_VARYINGS);
        if (kind >= 2 && kind <= 5) {
            const char *comp = kind == 2 ? "0" : kind == 3 ? "1" :
                               kind == 4 ? "2" : "3";
            g_string_append_printf(body, "    vec4 _pr = textureGather(tex[%d], vec2(_pu, _pv) * tex_scale[%d].xy, %s);\n", tid, tid, comp);
        } else {
            g_string_append_printf(body, "    vec4 _pr = texture(tex[%d], vec2(_pu, _pv) * tex_scale[%d].xy);\n", tid, tid);
        }
        for (unsigned c = 0; c < 4; c++) {
            if (wmask & BIT(c)) {
                char vbuf[32];
                snprintf(vbuf, sizeof(vbuf), "asu(_pr[%u])", c);
                g_string_append(body, "    ");
                if (is_half) {
                    glsl_append_h_set(e, body, dst_reg + c, vbuf, true);
                    g_string_append(body, "\n");
                } else {
                    glsl_append_r(e, body, dst_reg + c);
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
        glsl_append_r(e, body, rg);
        g_string_append(body, " = uint(int(gl_FragCoord.x) + draw_info.x) * 16u + 8u;\n  ");
        glsl_append_r(e, body, rg + 1);
        g_string_append(body, " = uint(int(gl_FragCoord.y) + draw_info.y) * 16u + 8u;\n");
    }
    if (extract32(id2, 24, 8) < A6XX_REG_NONE) {
        unsigned rg = extract32(id2, 24, 8);
        g_string_append(body, "  ");
        glsl_append_r(e, body, rg);
        g_string_append(body, " = asu(gl_FragCoord.z); ");
        glsl_append_r(e, body, rg + 1);
        g_string_append(body, " = asu(gl_FragCoord.w);\n");
    }
    if (extract32(id0, 24, 8) < A6XX_REG_NONE) {
        g_string_append(body, "  ");
        glsl_append_r(e, body, extract32(id0, 24, 8));
        g_string_append(body, " = asu(gl_FragCoord.w);\n");
    }
    if (extract32(id0, 0, 8) < A6XX_REG_NONE) {
        g_string_append(body, "  ");
        glsl_append_h_set(e, body, extract32(id0, 0, 8), "tri_back != 0u ? 0xffffffffu : 0u", false);
        g_string_append(body, "\n");
    }
    if (extract32(id0, 8, 8) < A6XX_REG_NONE) {
        g_string_append(body, "  ");
        glsl_append_h_set(e, body, extract32(id0, 8, 8), "0u", false);
        g_string_append(body, "\n");
    }
    if (extract32(id0, 16, 8) < A6XX_REG_NONE) {
        g_string_append(body, "  ");
        glsl_append_r(e, body, extract32(id0, 16, 8));
        g_string_append(body, " = 1u;\n");
    }

    /* Emit instructions (skipping CPU-executed preamble 0..shps_end-1) */
    if (e->has_cf) {
        glsl_emit_blocks(e, count);
    } else {
        for (uint32_t i = e->shps_end; i < count && e->ok; i++) {
            if (sh->instr[i].cat == 0 && sh->instr[i].opc == OPC_END) {
                break;
            }
            glsl_emit_instr(e, i, &sh->instr[i]);
            glsl_note_failure(e, &sh->instr[i]);
        }
    }

    if (!e->ok) {
        g_string_free(body, TRUE);
        g_string_free(hdr, TRUE);
        return NULL;
    }

    /* Emit fragment outputs */
    g_string_append(body, "");
    unsigned out_cnt = k->dual_color ? 1u : k->num_targets;
    for (unsigned t = 0; t < out_cnt; t++) {
        uint8_t rg = k->rt[t].regid;
        bool hf = k->rt[t].half != 0;
        if (rg >= A6XX_REG_NONE) {
            g_string_append_printf(body, "  out_c%u = vec4(0.0f);\n", t);
            continue;
        }
        g_string_append_printf(body, "  out_c%u = vec4(", t);
        for (int c = 0; c < 4; c++) {
            g_string_append(body, "asf(");
            if (hf) {
                glsl_append_h_get(e, body, (rg + c) & 0xff, true);
            } else {
                glsl_append_r(e, body, (rg + c) & 0xff);
            }
            g_string_append_printf(body, ")%s", c < 3 ? ", " : "");
        }
        g_string_append(body, ");\n");
        if (k->rt[t].fmt == A6XX_FMT_A8) {
            g_string_append_printf(body, "  out_c%u = vec4(out_c%u.a);\n", t, t);
        }
    }
    if (k->dual_color && k->num_targets >= 2) {
        uint8_t rg = k->rt[1].regid;
        bool hf = k->rt[1].half != 0;
        g_string_append(body, "  out_c0_1 = vec4(");
        for (int c = 0; c < 4; c++) {
            g_string_append(body, "asf(");
            if (hf) {
                glsl_append_h_get(e, body, (rg + c) & 0xff, true);
            } else {
                glsl_append_r(e, body, (rg + c) & 0xff);
            }
            g_string_append_printf(body, ")%s", c < 3 ? ", " : "");
        }
        g_string_append(body, ");\n");
    }
    if (k->rb_ps_out_cntl & OUTPUT_DEPTH) {
        unsigned num = extract32(k->ps_out_cntl, 8, 8);
        g_string_append(body, "  gl_FragDepth = asf(");
        glsl_append_r(e, body, num & 0xff);
        g_string_append(body, ");\n");
    }
    g_string_append(body, "}\n");

    /* Declarations */
    g_string_append_printf(hdr, "#version 450\n#define NUM_TEX %u\n%s%s",
                           MAX(e->num_tex, 1),
                           e->has_rel_reg ? "#define USE_ARRAYS\n" : "",
                           fs_header);
    for (unsigned t = 0; t < out_cnt; t++) {
        g_string_append_printf(hdr, "layout(location = %u, index = 0) "
                               "out vec4 out_c%u;\n", t, t);
    }
    if (k->dual_color && k->num_targets >= 2) {
        g_string_append(hdr, "layout(location = 0, index = 1) "
                        "out vec4 out_c0_1;\n");
    }
    g_string_append(hdr, "void main() {\n");
    if (!e->has_rel_reg) {
        for (uint32_t i = 0; i < 256; i++) {
            if (e->used_r[i]) {
                g_string_append_printf(hdr, "  uint r%u = 0u;\n", i);
            }
        }
        if (!sh->merged) {
            for (uint32_t i = 0; i < 128; i++) {
                if (e->used_hr[i]) {
                    g_string_append_printf(hdr, "  uint h%u = 0u;\n", i);
                }
            }
        }
    } else {
        g_string_append(hdr, "  for (int i = 0; i < 256; i++) r[i] = 0u;\n"
                        "  for (int i = 0; i < 128; i++) hr[i] = 0u;\n");
    }
    g_string_append_len(hdr, body->str, body->len);
    g_string_free(body, TRUE);
    return g_string_free(hdr, FALSE);
}

/* Shaders and programs */

static GLuint compile_shader(GLenum type, const char *const *parts, int num)
{
    GLuint name = gl.CreateShader(type);
    GLint ok = 0;

    gl.ShaderSource(name, num, parts, NULL);
    gl.CompileShader(name);
    gl.GetShaderiv(name, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char text[1024] = "";

        gl.GetShaderInfoLog(name, sizeof(text), NULL, text);
        GLOG("shader: %s", text);
        if (log_on) {
            for (int i = 0; i < num; i++) {
                fputs(parts[i], stderr);
            }
        }
        gl.DeleteShader(name);
        return 0;
    }
    return name;
}

/* Links shaders into a program; the second one may be missing */
static GLuint link_program(GLuint a, GLuint b)
{
    GLuint name = gl.CreateProgram();
    GLint ok = 0;

    gl.AttachShader(name, a);
    if (b) {
        gl.AttachShader(name, b);
    }
    gl.LinkProgram(name);
    gl.GetProgramiv(name, GL_LINK_STATUS, &ok);
    if (!ok) {
        char text[1024] = "";

        gl.GetProgramInfoLog(name, sizeof(text), NULL, text);
        GLOG("program: %s", text);
        gl.DeleteProgram(name);
        return 0;
    }
    return name;
}

static GLuint compute_program(const char *defines, const char *helpers,
                              const char *text)
{
    const char *parts[] = { "#version 450\n", defines, helpers, text };
    GLuint shader = compile_shader(GL_COMPUTE_SHADER, parts, 4);
    GLuint name = shader ? link_program(shader, 0) : 0;

    gl.DeleteShader(shader);
    return name;
}

static uint64_t hash_words(const void *words, size_t bytes)
{
    const uint8_t *p = words;
    uint64_t h = 0xcbf29ce484222325ull;

    for (size_t i = 0; i < bytes; i += 4) {
        h = (h ^ ldl_le_p(p + i)) * 0x100000001b3ull;
        h ^= h >> 32;
    }
    return h;
}

static void build_program(MsmA6xxMetal *m, GlProgram *p, const A6xxShader *fs)
{
    GlslEmit e = { .sh = fs, .key = &p->key };
    int64_t start = now_ns();
    GLuint shader;
    char *text;

    if (p->key.fs_disable) {
        if (!m->no_fragments) {
            m->no_fragments = link_program(m->vertex_shader, 0);
        }
        p->name = m->no_fragments;
        return;
    }
    text = fs ? glsl_compile_fs(&e) : NULL;
    if (!text) {
        GLOG("shader not translated: %s, category %u, operation %u, 0x%x",
             e.fail_reason ? e.fail_reason : "limit", e.fail_cat, e.fail_opc,
             e.fail_extra);
        return;
    }
    /* Different parts of the key may not matter for what it does */
    p->name = GPOINTER_TO_UINT(g_hash_table_lookup(m->by_text, text));
    if (p->name) {
        g_free(text);
    } else {
        shader = compile_shader(GL_FRAGMENT_SHADER, (const char *const *)&text,
                                1);
        if (shader) {
            p->name = link_program(m->vertex_shader, shader);
            gl.DeleteShader(shader);
        }
        g_hash_table_insert(m->by_text, text, GUINT_TO_POINTER(p->name));
        m->stat.compiles++;
    }
    p->num_tex = e.num_tex;
    memcpy(p->tex, e.tex, sizeof(p->tex));
    p->num_ubo = e.num_ubo;
    memcpy(p->ubo, e.ubo, sizeof(p->ubo));
    m->stat.ns_compile += now_ns() - start;
}

/* The program for a draw, or NULL if its shader cannot be translated */
static GlProgram *get_program(MsmA6xxGfx *g, MsmA6xxMetal *m,
                              const A6xxMetalDraw *d)
{
    GlProgram *p = NULL;
    GlProgKey key;
    uint32_t where;

    memset(&key, 0, sizeof(key));
    if (d->fs) {
        key.fs_hash = hash_words(d->fs->code, d->fs->words * 4);
        key.fs_words = d->fs->words;
        key.fs_merged = d->fs->merged;
    }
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
    key.dual_color = d->dual_color;
    key.fs_disable = !!(g->regs[RB_RENDER_CNTL] & RENDER_FS_DISABLE);
    for (unsigned i = 0; i < d->num_targets; i++) {
        key.rt[i].fmt = d->target[i].s->fmt;
        key.rt[i].regid = d->target[i].regid;
        key.rt[i].half = d->target[i].half;
    }

    where = hash_words(&key, sizeof(key));
    for (int i = 0; i < 16; i++) {
        p = &m->program[(where + i) % MAX_PROGRAMS];
        if (!p->used) {
            break;
        }
        if (!memcmp(&p->key, &key, sizeof(key))) {
            return p->name ? p : NULL;
        }
    }
    if (p->used) {
        p = &m->program[where % MAX_PROGRAMS];
    }
    memset(p, 0, sizeof(*p));
    p->used = true;
    p->key = key;
    build_program(m, p, d->fs);
    return p->name ? p : NULL;
}

/* Drawing */

/*
 * A picture with only an alpha channel is in a red one here. Its factors for
 * alpha then apply to red, and "alpha of the destination" is the red there.
 */
static GLenum alpha_only_factor(GLenum f)
{
    switch (f) {
    case GL_DST_ALPHA:
        return GL_DST_COLOR;
    case GL_ONE_MINUS_DST_ALPHA:
        return GL_ONE_MINUS_DST_COLOR;
    case GL_CONSTANT_COLOR:
        return GL_CONSTANT_ALPHA;
    case GL_ONE_MINUS_CONSTANT_COLOR:
        return GL_ONE_MINUS_CONSTANT_ALPHA;
    case GL_SRC1_COLOR:
        return GL_SRC1_ALPHA;
    case GL_ONE_MINUS_SRC1_COLOR:
        return GL_ONE_MINUS_SRC1_ALPHA;
    case GL_SRC_ALPHA_SATURATE:
        return GL_ONE;
    default:
        return f;
    }
}

typedef struct BlendState {
    bool on;
    GLenum op[2];
    GLenum from[2];
    GLenum to[2];
} BlendState;

static bool get_blend(const A6xxMetalTarget *t, BlendState *b)
{
    *b = (BlendState) {
        .on = t->control & RB_MRT_BLEND,
        .op = { GL_FUNC_ADD, GL_FUNC_ADD },
        .from = { GL_ONE, GL_ONE },
        .to = { GL_ZERO, GL_ZERO },
    };
    if (!b->on) {
        return true;
    }
    for (int i = 0; i < 2; i++) {
        uint32_t v = t->blend >> i * 16;

        if (t->control & BIT(i)) {
            b->from[i] = blend_factor(extract32(v, 0, 5));
            b->op[i] = blend_op(extract32(v, 5, 3));
            b->to[i] = blend_factor(extract32(v, 8, 5));
            if (b->from[i] == GL_INVALID_ENUM || b->to[i] == GL_INVALID_ENUM) {
                return false;
            }
        }
    }
    if (t->s->fmt == A6XX_FMT_A8) {
        b->op[0] = b->op[1];
        b->from[0] = alpha_only_factor(b->from[1]);
        b->to[0] = alpha_only_factor(b->to[1]);
    }
    return true;
}

static void set_target(unsigned i, const A6xxMetalTarget *t,
                       const BlendState *b, bool off)
{
    unsigned mask = off ? 0 : RB_MRT_COMPONENTS(t->control);

    if (t->s->fmt == A6XX_FMT_A8) {
        mask = mask >> 3;
    } else if (t->s->fmt == A6XX_FMT_RGBX8) {
        mask &= 7;
    }
    gl.ColorMaski(i, mask & 1, !!(mask & 2), !!(mask & 4), !!(mask & 8));
    if (!b->on) {
        gl.Disablei(GL_BLEND, i);
        return;
    }
    gl.Enablei(GL_BLEND, i);
    gl.BlendEquationSeparatei(i, b->op[0], b->op[1]);
    gl.BlendFuncSeparatei(i, b->from[0], b->to[0], b->from[1], b->to[1]);
}

static void set_depth_stencil(MsmA6xxGfx *g, const A6xxMetalDraw *d, bool back)
{
    uint32_t ops = d->stencil_control;

    if (d->depth_control & DEPTH_TEST) {
        gl.Enable(GL_DEPTH_TEST);
        gl.DepthFunc(GL_NEVER + DEPTH_FUNC(d->depth_control));
        gl.DepthMask(!!(d->depth_control & DEPTH_WRITE));
    } else {
        gl.Disable(GL_DEPTH_TEST);
    }
    if (ops & STENCIL_ENABLE) {
        unsigned face = back && (ops & STENCIL_ENABLE_BF) ? 8 : 0;
        uint32_t v = ops >> (face ? 20 : 8);

        gl.Enable(GL_STENCIL_TEST);
        gl.StencilFunc(GL_NEVER + extract32(v, 0, 3),
                       extract32(g->regs[RB_STENCIL_REF_CNTL], face, 8),
                       extract32(g->regs[RB_STENCIL_MASK], face, 8));
        gl.StencilOp(stencil_op(extract32(v, 3, 3)),
                     stencil_op(extract32(v, 9, 3)),
                     stencil_op(extract32(v, 6, 3)));
        gl.StencilMask(extract32(g->regs[RB_STENCIL_WRITE_MASK], face, 8));
    } else {
        gl.Disable(GL_STENCIL_TEST);
    }
}

static void fill_vertices(GlVertex *v, const A6xxMetalDraw *d,
                          const A6xxMetalTri *tris, uint32_t n)
{
    float sx = 2.0f / d->bin_w, sy = 2.0f / d->bin_h;

    for (uint32_t i = 0; i < n; i++) {
        const A6xxMetalTri *t = &tris[i];

        for (int k = 0; k < 3; k++, v++) {
            float w = t->iw[k] > 1e-12f ? 1.0f / t->iw[k] : 1.0f;

            v->pos[0] = ((t->x[k] + 0.5f - d->offset_x) * sx - 1.0f) * w;
            v->pos[1] = ((t->y[k] + 0.5f - d->offset_y) * sy - 1.0f) * w;
            v->pos[2] = (t->z[k] + t->z_offset) * w;
            v->pos[3] = w;
            v->var_off = t->var_off;
            v->back = t->back;
        }
    }
}

/* A slot for a draw, with what it must contain before */
static GlSlot *get_target(MsmA6xxGfx *g, MsmA6xxMetal *m,
                          const A6xxMetalDraw *d, const A6xxSurface *s,
                          bool is_depth)
{
    GlSlot *slot = get_slot(m, s->base, d->bin_w, d->bin_h, s->fmt, d->samples,
                            is_depth);

    if (!slot) {
        refuse(m, WHY_SLOT);
        return NULL;
    }
    slot->use_seq = ++m->use_seq;
    if (!upload_slot(g, m, slot)) {
        refuse(m, WHY_CPU_DATA);
        return NULL;
    }
    return slot;
}

static bool draw(MsmA6xxGfx *g, MsmA6xxMetal *m, const A6xxMetalDraw *d,
                 const A6xxMetalTri *tris, uint32_t n, const float *vars,
                 uint32_t num_floats)
{
    bool use_stencil = d->stencil_control & STENCIL_ENABLE;
    unsigned num = d->dual_color ? 1 : d->num_targets;
    uint32_t vert_bytes = n * 3 * sizeof(GlVertex), ubo_words = 0, need;
    uint32_t var_bytes = ROUND_UP(MAX(num_floats, 4) * 4, 16);
    uint32_t vert_off, const_off, var_off, ubo_off, uni_off;
    int x0 = MAX(d->x0 - d->offset_x, 0), y0 = MAX(d->y0 - d->offset_y, 0);
    int x1 = MIN(d->x1 - d->offset_x, (int)d->bin_w);
    int y1 = MIN(d->y1 - d->offset_y, (int)d->bin_h);
    GLuint name[MAX_TEX_BINDINGS], samp[MAX_TEX_BINDINGS], color[8] = { };
    uint64_t ubo_addr[MAX_UBO_BINDINGS];
    GlSlot *target[8], *depth = NULL;
    BlendState blend[8];
    DrawUniforms u = {
        .info = { d->offset_x, d->offset_y, d->num_var },
    };
    GlProgram *p;
    GLuint fbo;

    if (g->regs[RB_ALPHA_TEST_CNTL] & ALPHA_TEST) {
        return refuse(m, WHY_ALPHA);
    }
    if (d->samples > 1 && (g->regs[RB_PS_OUTPUT_CNTL] & OUTPUT_SAMPLE_MASK)) {
        return refuse(m, WHY_SAMPLE_MASK);
    }
    for (unsigned i = 0; i < num; i++) {
        if (((d->target[i].control & RB_MRT_ROP_ENABLE) &&
             RB_MRT_ROP(d->target[i].control) != 12) ||
            !get_blend(&d->target[i], &blend[i])) {
            return refuse(m, WHY_ROP);
        }
    }
    if (x0 >= x1 || y0 >= y1) {
        return true;
    }
    p = get_program(g, m, d);
    if (!p) {
        return refuse(m, WHY_SHADER);
    }

    for (unsigned i = 0; i < num; i++) {
        target[i] = get_target(g, m, d, d->target[i].s, false);
        if (!target[i]) {
            return false;
        }
        color[i] = d->target[i].s->srgb && target[i]->srgb_view ?
                   target[i]->srgb_view : target[i]->tex;
    }
    if ((d->depth_control & DEPTH_TEST) || use_stencil) {
        if (use_stencil && (d->stencil->base != d->depth->base ||
                            d->stencil->fmt != d->depth->fmt)) {
            return refuse(m, WHY_STENCIL);
        }
        depth = get_target(g, m, d, d->depth, true);
        if (!depth) {
            return false;
        }
    }

    for (unsigned i = 0; i < p->num_tex; i++) {
        const GlTexBind *b = &p->tex[i];
        uint32_t tex[A6XX_TEX_WORDS], smp[A6XX_SAMP_WORDS];
        int64_t start = now_ns();
        GlTexture *t;

        if (b->bindless) {
            uint64_t base = a6xx_bindless_base(g, A6XX_FS, b->desc_base %
                                                           A6XX_NUM_BINDLESS);

            a6xx_read_bytes(g, base + b->tex_num * A6XX_TEX_WORDS * 4, tex,
                            sizeof(tex));
            a6xx_read_bytes(g, base + b->samp_num * A6XX_TEX_WORDS * 4, smp,
                            sizeof(smp));
        } else {
            memcpy(tex, g->tex[A6XX_FS][b->tex_num % A6XX_NUM_TEXTURES],
                   sizeof(tex));
            memcpy(smp, g->samp[A6XX_FS][b->samp_num % A6XX_NUM_SAMPLERS],
                   sizeof(smp));
        }
        t = get_texture(g, m, tex);
        m->stat.ns_tex += now_ns() - start;
        if (!t) {
            return refuse(m, WHY_TEXTURE);
        }
        name[i] = t->name;
        samp[i] = b->need_samp ? get_sampler(g, m, smp) : m->empty_sampler;
        u.tex_scale[i][0] = u.tex_scale[i][1] = 1;
        if (b->need_samp && extract32(smp[1], 5, 1)) {
            u.tex_scale[i][0] = 1.0f / t->width;
            u.tex_scale[i][1] = 1.0f / t->height;
        }
    }

    for (unsigned i = 0; i < p->num_ubo; i++) {
        const GlUboBind *b = &p->ubo[i];
        uint32_t lo = 0, hi = 0;

        if (b->bindless) {
            uint64_t at = a6xx_bindless_base(g, A6XX_FS, b->desc_base %
                                                         A6XX_NUM_BINDLESS) +
                          b->ubo_num * A6XX_TEX_WORDS * 4;

            lo = a6xx_read32(g, at);
            hi = a6xx_read32(g, at + 4);
        } else if (b->ubo_num < A6XX_NUM_UBOS) {
            lo = g->ubo[A6XX_FS][b->ubo_num][0];
            hi = g->ubo[A6XX_FS][b->ubo_num][1];
        }
        ubo_addr[i] = (uint64_t)extract32(hi, 0, 17) << 32 | lo;
        u.ubo[i][0] = ubo_words;
        u.ubo[i][1] = MIN(extract32(hi, 17, 15) * 4, 16384);
        ubo_words += u.ubo[i][1];
    }

    need = vert_bytes + sizeof(g->consts[A6XX_FS]) + var_bytes + sizeof(u) +
           MAX(ubo_words, 4) * 4 + 5 * ALIGNMENT;
    if (need > DATA_SIZE) {
        return refuse(m, WHY_SPACE);
    }
    if (m->data_off > DATA_SIZE - need) {
        finish(g, m, NULL, 0);
    }
    vert_off = ring_alloc(&m->data_off, DATA_SIZE, vert_bytes);
    const_off = ring_alloc(&m->data_off, DATA_SIZE, sizeof(g->consts[A6XX_FS]));
    var_off = ring_alloc(&m->data_off, DATA_SIZE, var_bytes);
    ubo_off = ring_alloc(&m->data_off, DATA_SIZE, MAX(ubo_words, 4) * 4);
    uni_off = ring_alloc(&m->data_off, DATA_SIZE, sizeof(u));
    fill_vertices((GlVertex *)(m->data + vert_off), d, tris, n);
    memcpy(m->data + const_off, g->consts[A6XX_FS], sizeof(g->consts[A6XX_FS]));
    memcpy(m->data + var_off, vars, num_floats * 4);
    for (unsigned i = 0; i < p->num_ubo; i++) {
        if (u.ubo[i][1]) {
            a6xx_read_bytes(g, ubo_addr[i], m->data + ubo_off + u.ubo[i][0] * 4,
                            u.ubo[i][1] * 4);
        }
    }
    memcpy(m->data + uni_off, &u, sizeof(u));

    for (unsigned i = 0; i < num; i++) {
        clear_if_due(m, target[i]);
        target[i]->filled = target[i]->dirty_on_gpu = true;
        activate_slot(m, target[i], d->offset_x, d->offset_y);
    }
    if (depth) {
        clear_if_due(m, depth);
        depth->filled = depth->dirty_on_gpu = true;
        activate_slot(m, depth, d->offset_x, d->offset_y);
    }

    fbo = get_fbo(m, color, depth ? depth->tex : 0,
                  depth && depth->has_stencil);
    if (!num && !depth) {
        return true;
    }
    gl.BindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo);
    gl.Viewport(0, 0, d->bin_w, d->bin_h);
    gl.Scissor(x0, y0, x1 - x0, y1 - y0);
    gl.BlendColor(d->blend_color[0], d->blend_color[1], d->blend_color[2],
                  d->blend_color[3]);
    for (unsigned i = 0; i < num; i++) {
        set_target(i, &d->target[i], &blend[i], p->key.fs_disable);
    }
    gl.UseProgram(p->name);
    gl.VertexArrayVertexBuffer(m->vao, 0, m->data_buf, vert_off,
                               sizeof(GlVertex));
    gl.BindBufferRange(GL_UNIFORM_BUFFER, 0, m->data_buf, const_off,
                       sizeof(g->consts[A6XX_FS]));
    gl.BindBufferRange(GL_UNIFORM_BUFFER, 1, m->data_buf, uni_off, sizeof(u));
    gl.BindBufferRange(GL_SHADER_STORAGE_BUFFER, 0, m->data_buf, var_off,
                       var_bytes);
    gl.BindBufferRange(GL_SHADER_STORAGE_BUFFER, 1, m->data_buf, ubo_off,
                       MAX(ubo_words, 4) * 4);
    for (unsigned i = 0; i < p->num_tex; i++) {
        gl.BindTextureUnit(i, name[i]);
        gl.BindSampler(i, samp[i]);
    }
    /* Front and back may have stencil operations of their own, in order */
    for (uint32_t i = 0, end; i < n; i = end) {
        bool two = use_stencil && (d->stencil_control & STENCIL_ENABLE_BF);

        for (end = i + 1; end < n; end++) {
            if (two && tris[end].back != tris[i].back) {
                break;
            }
        }
        set_depth_stencil(g, d, tris[i].back);
        gl.DrawArrays(GL_TRIANGLES, i * 3, (end - i) * 3);
    }
    m->pending = true;
    return true;
}

bool a6xx_metal_draw(MsmA6xxGfx *g, const A6xxMetalDraw *d,
                     const A6xxMetalTri *tris, uint32_t n_tris,
                     const float *tri_vars, uint32_t var_floats)
{
    MsmA6xxMetal *m = get_gl(g);
    int64_t start = now_ns();
    bool done;

    if (!m) {
        return false;
    }
    if (!n_tris) {
        return true;
    }
    done = d->gmem && draw(g, m, d, tris, n_tris, tri_vars, var_floats);
    m->stat.draws++;
    m->stat.cpu_draws += !done;
    m->stat.ns_draw += now_ns() - start;
    return done;
}

/* Start and end */

bool a6xx_metal_enabled(MsmA6xxGfx *g)
{
    return g->metal != NULL;
}

uint64_t a6xx_gl_refused(MsmA6xxGfx *g)
{
    MsmA6xxMetal *m = g->metal;

    return m ? m->stat.cpu_draws + m->stat.cpu_resolves + m->stat.cpu_blits : 0;
}

static void APIENTRY on_message(GLenum source, GLenum type, GLuint id,
                                  GLenum severity, GLsizei length,
                                  const GLchar *text, const void *user)
{
    static int count;

    if (type == GL_DEBUG_TYPE_ERROR && count++ < 50) {
        GLOG("%s", text);
    }
}

static GLuint new_buffer(size_t size, GLbitfield flags, uint8_t **map)
{
    GLuint name;

    gl.CreateBuffers(1, &name);
    gl.NamedBufferStorage(name, size, NULL, flags);
    if (map) {
        *map = gl.MapNamedBufferRange(name, 0, size, flags);
    }
    return name;
}

/* Makes all that does not depend on the phone; the context is current */
static bool create_objects(MsmA6xxMetal *m)
{
    static const char *const formats[] = {
        "#define FORMAT r8ui\n", "#define FORMAT r16ui\n",
        "#define FORMAT r32ui\n", "#define FORMAT rg32ui\n",
        "#define FORMAT rgba32ui\n",
    };
    static const char *const kinds[] = {
        "#define KIND 0\n", "#define KIND 1\n", "#define KIND 2\n",
    };
    const GLbitfield write = GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT |
                             GL_MAP_COHERENT_BIT;
    const char *text = vs_text;
    bool ok;

    m->by_text = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    m->vertex_shader = compile_shader(GL_VERTEX_SHADER, &text, 1);
    ok = m->vertex_shader != 0;
    for (int i = 0; i < ARRAY_SIZE(formats); i++) {
        m->load[i] = compute_program(formats[i], tile_text, load_text);
        ok &= m->load[i] != 0;
    }
    for (int i = 0; i < ARRAY_SIZE(kinds); i++) {
        m->store[i] = compute_program(kinds[i], tile_text, store_text);
        ok &= m->store[i] != 0;
    }
    m->yuv = compute_program("", tile_text, yuv_text);

    m->data_buf = new_buffer(DATA_SIZE, write, &m->data);
    m->up_buf = new_buffer(UPLOAD_SIZE, write, &m->up);
    m->wb_buf = new_buffer(WB_SIZE, 0, NULL);
    m->zs_buf = new_buffer(ZS_SIZE, 0, NULL);
    m->read_buf = new_buffer(WB_SIZE, GL_MAP_READ_BIT | GL_CLIENT_STORAGE_BIT,
                             NULL);
    gl.CreateSamplers(1, &m->empty_sampler);
    gl.SamplerParameteri(m->empty_sampler, GL_TEXTURE_MIN_FILTER,
                         GL_NEAREST_MIPMAP_NEAREST);
    gl.SamplerParameteri(m->empty_sampler, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

    gl.CreateVertexArrays(1, &m->vao);
    gl.EnableVertexArrayAttrib(m->vao, 0);
    gl.EnableVertexArrayAttrib(m->vao, 1);
    gl.VertexArrayAttribFormat(m->vao, 0, 4, GL_FLOAT, GL_FALSE, 0);
    gl.VertexArrayAttribIFormat(m->vao, 1, 2, GL_UNSIGNED_INT,
                                offsetof(GlVertex, var_off));
    gl.VertexArrayAttribBinding(m->vao, 0, 0);
    gl.VertexArrayAttribBinding(m->vao, 1, 0);
    gl.BindVertexArray(m->vao);

    gl.ClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
    gl.Enable(GL_SCISSOR_TEST);
    gl.Enable(GL_DEPTH_CLAMP);
    gl.Enable(GL_FRAMEBUFFER_SRGB);
    return ok && m->yuv && m->data && m->up && gl.GetError() == GL_NO_ERROR;
}

#define LOAD_EGL(type, name) type name = (type)dlsym(lib, #name)

void a6xx_metal_init(MsmA6xxGfx *g)
{
    static const EGLint context[] = {
        EGL_CONTEXT_MAJOR_VERSION, 4, EGL_CONTEXT_MINOR_VERSION, 5,
        EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT,
        EGL_NONE
    };
    const char *env = getenv("FP4_GL"), *log = getenv("FP4_GL_LOG");
    const char *renderer;
    bool force = env && !strcmp(env, "force");
    MsmA6xxMetal *m;
    void *lib;

    if (env && !strcmp(env, "0")) {
        return;
    }
    log_on = log && strcmp(log, "0");
    if (!access("/dev/dxg", F_OK)) {
        /* WSL: Mesa would otherwise choose its software renderer */
        setenv("GALLIUM_DRIVER", "d3d12", 0);
    }
    lib = dlopen("libEGL.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        info_report("msm-a6xx: no libEGL.so.1, the processor draws");
        return;
    }
    LOAD_EGL(PFNEGLGETPROCADDRESSPROC, eglGetProcAddress);
    LOAD_EGL(PFNEGLGETDISPLAYPROC, eglGetDisplay);
    LOAD_EGL(PFNEGLINITIALIZEPROC, eglInitialize);
    LOAD_EGL(PFNEGLBINDAPIPROC, eglBindAPI);
    LOAD_EGL(PFNEGLCREATECONTEXTPROC, eglCreateContext);
    LOAD_EGL(PFNEGLMAKECURRENTPROC, eglMakeCurrent);
    LOAD_EGL(PFNEGLDESTROYCONTEXTPROC, eglDestroyContext);
    LOAD_EGL(PFNEGLTERMINATEPROC, eglTerminate);
    PFNEGLGETPLATFORMDISPLAYEXTPROC get_display;

    if (!eglGetProcAddress || !eglGetDisplay || !eglInitialize ||
        !eglBindAPI || !eglCreateContext || !eglMakeCurrent ||
        !eglDestroyContext || !eglTerminate) {
        return;
    }
    m = g_new0(MsmA6xxMetal, 1);
    get_display = (void *)eglGetProcAddress("eglGetPlatformDisplayEXT");
    m->display = get_display ? get_display(EGL_PLATFORM_SURFACELESS_MESA,
                                           EGL_DEFAULT_DISPLAY, NULL) : NULL;
    if (!m->display || !eglInitialize(m->display, NULL, NULL)) {
        m->display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
        if (!m->display || !eglInitialize(m->display, NULL, NULL)) {
            goto fail;
        }
    }
    if (!eglBindAPI(EGL_OPENGL_API)) {
        goto fail;
    }
    m->context = eglCreateContext(m->display, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT,
                                  context);
    if (!m->context || !eglMakeCurrent(m->display, EGL_NO_SURFACE,
                                       EGL_NO_SURFACE, m->context)) {
        goto fail;
    }
    m->make_current = eglMakeCurrent;
    m->bind_api = eglBindAPI;
    m->destroy_context = eglDestroyContext;
    m->terminate = eglTerminate;

#define LOAD(type, name)                                                       \
    gl.name = (PFNGL##type##PROC)eglGetProcAddress("gl" #name);                \
    if (!gl.name) {                                                            \
        goto fail;                                                             \
    }
    GL_FUNCS(LOAD)

    if (log_on) {
        gl.Enable(GL_DEBUG_OUTPUT);
        gl.DebugMessageCallback(on_message, NULL);
    }
    renderer = (const char *)gl.GetString(GL_RENDERER);
    if (!force && (strstr(renderer, "llvmpipe") ||
                   strstr(renderer, "softpipe") ||
                   strstr(renderer, "Basic Render"))) {
        info_report("msm-a6xx: OpenGL has no graphics card here (%s), "
                    "the processor draws", renderer);
        goto quiet;
    }
    if (!create_objects(m)) {
        warn_report("msm-a6xx: OpenGL cannot do what is needed on %s",
                    renderer);
        goto quiet;
    }
    info_report("msm-a6xx: OpenGL hardware acceleration enabled on %s",
                renderer);
    /* The thread that comes first takes it again */
    eglMakeCurrent(m->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    g->metal = m;
    return;

fail:
    info_report("msm-a6xx: no OpenGL 4.5, the processor draws");
quiet:
    if (m->context) {
        eglMakeCurrent(m->display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                       EGL_NO_CONTEXT);
    }
    g_free(m);
}

/*
 * The driver has threads of its own, which must not work any more when the
 * program ends. A context that belongs to a thread that is gone stays.
 */
static void end_gl(MsmA6xxMetal *m)
{
    m->bind_api(EGL_OPENGL_API);
    if (!m->make_current(m->display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                         m->context)) {
        return;
    }
    gl.Finish();
    m->make_current(m->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    m->destroy_context(m->display, m->context);
    m->terminate(m->display);
}

void a6xx_metal_destroy(MsmA6xxGfx *g)
{
    if (log_on && g->metal) {
        log_numbers(g->metal);
    }
    if (g->metal) {
        end_gl(g->metal);
        g_hash_table_destroy(g->metal->by_text);
    }
    g_free(g->metal);
    g->metal = NULL;
}

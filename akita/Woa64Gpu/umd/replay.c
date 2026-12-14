/*
 * replay.c: the replay jobs Woa64GpuUmd.dll hands the miniport (stage 3 step A, w64rj.h). The job is built here on
 * the compile thread, from our compiler's output and descriptors packed with Mesa's genxml pack headers (v10
 * layouts, arch 11's scoreboard state and TILER_FLAGS2), and holds everything the GPU needs; the miniport only makes
 * the buffers, copies, relocates and submits it through Woa64Gpu's kernel interface.
 *
 *   A0  a clear and one triangle of the compiler's test shaders, compiled in this process: the draw Woa64GpuTest
 *       proved (r146: 8192 pixels), but into a BGRA8 target as dwm's swap chain is, and run from the kernel
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Portable (no Windows calls): the host test builds the same jobs natively (tests/replay_test.c).
 */
#include <stdlib.h>
#include <string.h>

#include "w64umd.h"
#include "w64rj.h"
#include "w64rj_apply.h"
#include "w64gpucc.h"
#include "genxml/v10_pack.h"

/* ---------------------------------------------------------------------------------------------------------------- */
/* the builder                                                                                                       */

typedef struct RJB {
    W64RJ_BUFFER Buf[W64RJ_BUFFERS_MOST];
    ULONG       NBuf;
    W64RJ_RELOC *Rel;
    ULONG       NRel;
    UCHAR      *Rec;
    ULONG       RecAt, RecMax, NRec;
    int         Bad;                    /* something did not fit */
} RJB;

static int RjbInit(RJB *B, ULONG RecMax)
{
    memset(B, 0, sizeof(*B));
    B->Rel = (W64RJ_RELOC *)calloc(W64RJ_RELOCS_MOST, sizeof(W64RJ_RELOC));
    B->Rec = (UCHAR *)malloc(RecMax);
    B->RecMax = RecMax;
    return B->Rel != NULL && B->Rec != NULL ? 0 : -1;
}

static void RjbFree(RJB *B)
{
    free(B->Rel);
    free(B->Rec);
}

static ULONG RjbBuffer(RJB *B, ULONG Bytes, ULONG Flags)
{
    if (B->NBuf == W64RJ_BUFFERS_MOST) {
        B->Bad = 1;
        return 0;
    }
    B->Buf[B->NBuf].Bytes = Bytes;
    B->Buf[B->NBuf].Flags = Flags;
    return B->NBuf++;
}

static W64RJ_RECORD *RjbRecord(RJB *B, ULONG Type, ULONG Buf, ULONG Off, ULONG Bytes, ULONG Data)
{
    W64RJ_RECORD *R;
    ULONG Need = (ULONG)sizeof(*R) + ((Data + 7) & ~7u);

    if (B->NRec == W64RJ_RECORDS_MOST || B->RecMax - B->RecAt < Need) {
        B->Bad = 1;
        return NULL;
    }
    R = (W64RJ_RECORD *)(B->Rec + B->RecAt);
    memset(R, 0, Need);
    R->Type = Type;
    R->Buffer = Buf;
    R->Offset = Off;
    R->Bytes = Bytes;
    B->RecAt += Need;
    B->NRec++;
    return R;
}

static void RjbData(RJB *B, ULONG Buf, ULONG Off, const void *Data, ULONG Bytes)
{
    W64RJ_RECORD *R = RjbRecord(B, W64RJ_R_DATA, Buf, Off, Bytes, Bytes);

    if (R != NULL) {
        memcpy(R + 1, Data, Bytes);
    }
}

static void RjbFill(RJB *B, ULONG Buf, ULONG Off, ULONG Bytes, ULONG Pattern, ULONG W, ULONG H, ULONG Stride,
                    ULONG E)
{
    W64RJ_RECORD *R = RjbRecord(B, W64RJ_R_FILL, Buf, Off, Bytes, 0);

    if (R != NULL) {
        R->A = Pattern;
        R->B = W;
        R->C = H;
        R->D = Stride;
        R->E = E;
    }
}

/* the bits [Bit, Bit + Width) of the 64-bit word at Buf + Off := (address of Target + Addend) >> Shift */
static void RjbReloc(RJB *B, ULONG Buf, ULONG Off, ULONG Target, UCHAR Bit, UCHAR Width, UCHAR Shift, ULONG64 Addend)
{
    W64RJ_RELOC *R;

    if (B->NRel == W64RJ_RELOCS_MOST) {
        B->Bad = 1;
        return;
    }
    R = &B->Rel[B->NRel++];
    memset(R, 0, sizeof(*R));
    R->Buffer = Buf;
    R->Offset = Off;
    R->Target = Target;
    R->Bit = Bit;
    R->Width = Width;
    R->Shift = Shift;
    R->Addend = Addend;
}

/* a whole 64-bit address */
static void RjbAddress(RJB *B, ULONG Buf, ULONG Off, ULONG Target, ULONG64 Addend)
{
    RjbReloc(B, Buf, Off, Target, 0, 64, 0, Addend);
}

/* the job: H's fields as the caller set them, then the counts, sizes and CRC. Returns its bytes, 0 if it did not fit
 * or did not pass its own check */
static ULONG RjbFinish(RJB *B, W64RJ_HEADER *H, void *Out, ULONG Size)
{
    UCHAR *p = (UCHAR *)Out;
    ULONG Bytes = (ULONG)sizeof(*H) + B->NBuf * (ULONG)sizeof(W64RJ_BUFFER) + B->NRel * (ULONG)sizeof(W64RJ_RELOC) +
                  B->RecAt;
    W64RJ_VIEW V;

    if (B->Bad || Bytes > Size) {
        return 0;
    }
    H->Magic = W64RJ_MAGIC;
    H->Version = W64RJ_VERSION;
    H->Bytes = Bytes;
    H->Buffers = B->NBuf;
    H->Relocs = B->NRel;
    H->Records = B->NRec;
    memcpy(p + sizeof(*H), B->Buf, B->NBuf * sizeof(W64RJ_BUFFER));
    memcpy(p + sizeof(*H) + B->NBuf * sizeof(W64RJ_BUFFER), B->Rel, B->NRel * sizeof(W64RJ_RELOC));
    memcpy(p + Bytes - B->RecAt, B->Rec, B->RecAt);
    H->Crc32 = w64rj_crc32(0, p + sizeof(*H), Bytes - sizeof(*H));
    memcpy(p, H, sizeof(*H));
    return w64rj_check(Out, Bytes, &V) == 0 ? Bytes : 0;
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* the command stream                                                                                                */

#define CS_MOVE48(r, v) (1ULL << 56 | (ULONG64)(r) << 48 | ((ULONG64)(v) & 0xffffffffffffULL))
#define CS_MOVE32(r, v) (2ULL << 56 | (ULONG64)(r) << 48 | (ULONG)(v))
#define CS_STATE(s, v)  (28ULL << 56 | (ULONG64)(s) << 32 | (ULONG)(v))
#define CS_WAIT_ALL     (3ULL << 56 | 0xffffULL << 16)

typedef struct CS {
    RJB     *B;
    ULONG    Buf, Base;                 /* the stream's buffer and offset in it */
    ULONG64 *W;                         /* its words (the caller's image of that buffer, from Base) */
    ULONG    N, Max;
} CS;

static void Cs(CS *c, ULONG64 v)
{
    if (c->N == c->Max) {
        c->B->Bad = 1;
        return;
    }
    c->W[c->N++] = v;
}

/* MOVE48 r, address of Target + Addend */
static void CsAddr(CS *c, ULONG Reg, ULONG Target, ULONG64 Addend)
{
    RjbReloc(c->B, c->Buf, c->Base + 8 * c->N, Target, 0, 48, 0, Addend);
    Cs(c, CS_MOVE48(Reg, 0));
}

/* MOVE32 r, (address of Target + Addend) >> 32 | High (a FAU pointer's upper half and its count) */
static void CsAddrHigh(CS *c, ULONG Reg, ULONG Target, ULONG64 Addend, ULONG High)
{
    RjbReloc(c->B, c->Buf, c->Base + 8 * c->N, Target, 0, 16, 32, Addend);
    Cs(c, CS_MOVE32(Reg, High));
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* A0                                                                                                                */

/* buffer D: descriptors, stream, the tiler's geometry buffer (Woa64GpuTest's draw layout) */
#define A0_SIZE         256u
#define D_TILER         0x000u
#define D_FBD           0x080u
#define D_RT            0x100u
#define D_BLEND         0x140u
#define D_ZSD           0x180u
#define D_TLS           0x1c0u
#define D_SAMPLES       0x200u
#define D_SPD_POS       0x300u
#define D_SPD_FRAG      0x380u
#define D_FAU_VS        0x400u
#define D_FAU_FS        0x500u
#define D_STREAM        0x800u
#define D_HEAP          0x1000u
#define D_IMAGE         0x1040u         /* what D's data record covers */
#define D_GEOMETRY      0x2000u
#define D_BYTES         0x20000u
#define X_FRAG          0x800u
#define X_BYTES         0x1000u

#define A0_TILER_FEATURES   0x809u      /* akita's G715: 8 hierarchy levels (Woa64Gpu's GIO*, r146) */
#define A0_CHUNK_BYTES      0x200000u
#define A0_CHUNKS           2u

static ULONG HierarchyMask(ULONG W, ULONG H, ULONG Levels)
{
    static const ULONG Spread[8] = { 0, 0x80, 0x82, 0xa2, 0xaa, 0xea, 0xee, 0xfe };
    ULONG Mask = Levels >= 8 ? (1u << (Levels > 13 ? 13 : Levels)) - 1 : Spread[Levels];
    ULONG Most = W > H ? W : H, Last = 0, b, MaxLevels = Levels < 8 ? 8 : Levels;

    for (b = (Most + 15) / 16; b != 0; b >>= 1) {
        Last++;
    }
    if (Last > MaxLevels) {
        Mask <<= Last - MaxLevels;
    }
    return Mask & 0x1fff;
}

/* the colour of an empty tile, in the tile buffer's layout (R in the low byte, whatever the memory format) */
#define A0_CLEAR_RGBA   0xff402010u     /* R 0x10, G 0x20, B 0x40 */
#define BGRA_OF(rgba)   (((rgba) & 0xff00ff00u) | ((rgba) & 0xffu) << 16 | ((rgba) >> 16 & 0xffu))

ULONG w64u_replay_a0(void *Out, ULONG Size, ULONG *Why)
{
    static const float Colour[4] = { 1.0f, 0.5f, 0.25f, 1.0f };
    struct w64gpucc_result Vs, Fs;
    W64RJ_HEADER H;
    RJB B;
    CS c;
    ULONG Bytes = 0, Db, Xb, Tb, i, VsFau, FsFau;
    UCHAR *D = NULL, *X = NULL;
    ULONG *W;

    *Why = 0;
    memset(&B, 0, sizeof(B));
    memset(&Vs, 0, sizeof(Vs));
    memset(&Fs, 0, sizeof(Fs));
    if (w64u_cc_ready() != 0) {
        *Why = 1;
        return 0;
    }
    if (w64gpucc_test_draw(A0_SIZE, Colour, &Vs, &Fs) != 0) {
        *Why = 2;
        return 0;
    }
    if (Vs.size > X_FRAG || Fs.size > X_BYTES - X_FRAG || Vs.info.vs_secondary_enable || Vs.info.tls_size != 0 ||
        Fs.info.tls_size != 0 || Vs.info.fau_count > 64 || Fs.info.fau_count > 64) {
        *Why = 3;
        goto Done;
    }
    D = (UCHAR *)calloc(1, D_IMAGE);
    X = (UCHAR *)calloc(1, X_BYTES);
    if (D == NULL || X == NULL || RjbInit(&B, 0x10000) != 0) {
        *Why = 4;
        goto Done;
    }
    Db = RjbBuffer(&B, D_BYTES, 0);
    Xb = RjbBuffer(&B, X_BYTES, W64RJ_B_EXECUTE);
    Tb = RjbBuffer(&B, A0_SIZE * A0_SIZE * 4, 0);
    memcpy(X, Vs.code, Vs.size);
    memcpy(X + X_FRAG, Fs.code, Fs.size);

    /* the tiler heap: the chunk's size, the head chunk, past its header, its end */
    pan_cast_and_pack(D + D_HEAP, TILER_HEAP, cfg) {
        cfg.size = A0_CHUNK_BYTES;
    }
    RjbAddress(&B, Db, D_HEAP + 8, W64RJ_TARGET_CHUNK, 0);
    RjbAddress(&B, Db, D_HEAP + 16, W64RJ_TARGET_CHUNK, 64);
    RjbAddress(&B, Db, D_HEAP + 24, W64RJ_TARGET_CHUNK, A0_CHUNK_BYTES);
    /* the sample positions: the pixel's centre */
    W = (ULONG *)(D + D_SAMPLES);
    W[0] = 0x00800080;
    W[32] = 0x00800080;
    /* the framebuffer: one sample, tiles of 16, one target of 1 KiB a tile, empty tiles written (the clear) */
    pan_cast_and_pack(D + D_FBD, FRAMEBUFFER_PARAMETERS, cfg) {
        cfg.width = A0_SIZE;
        cfg.height = A0_SIZE;
        cfg.bound_max_x = A0_SIZE - 1;
        cfg.bound_max_y = A0_SIZE - 1;
        cfg.sample_count = 1;
        cfg.sample_pattern = MALI_SAMPLE_PATTERN_SINGLE_SAMPLED;
        cfg.tie_break_rule = MALI_TIE_BREAK_RULE_MINUS_180_IN_0_OUT;
        cfg.effective_tile_size = 16 * 16;
        cfg.first_provoking_vertex = true;
        cfg.render_target_count = 1;
        cfg.color_buffer_allocation = 1024;
        cfg.empty_tile_write_enable = true;
    }
    RjbAddress(&B, Db, D_FBD + 16, Db, D_SAMPLES);
    RjbAddress(&B, Db, D_FBD + 56, Db, D_TILER);
    /* the target: BGRA8 in memory (RGBA8 in the tile buffer, the swizzle puts B first), linear */
    pan_cast_and_pack(D + D_RT, RGB_RENDER_TARGET, cfg) {
        cfg.internal_format = MALI_COLOR_BUFFER_INTERNAL_FORMAT_R8G8B8A8;
        cfg.write_enable = true;
        cfg.writeback_format = MALI_COLOR_FORMAT_R8G8B8A8;
        cfg.writeback_block_format = MALI_BLOCK_FORMAT_LINEAR;
        cfg.swizzle = 2 | 1 << 3 | 0 << 6 | 3 << 9;    /* memory B, G, R, A */
        cfg.clean_tile_write_enable = true;
        cfg.writeback_buffer.row_stride = A0_SIZE * 4;
        cfg.writeback_buffer.surface_stride = A0_SIZE * A0_SIZE * 4;
        cfg.clear.color_0 = cfg.clear.color_1 = cfg.clear.color_2 = cfg.clear.color_3 = A0_CLEAR_RGBA;
    }
    RjbAddress(&B, Db, D_RT + 32, Tb, 0);
    /* blend: opaque replace (src + dest * 0) of an RGBA8 tile */
    pan_cast_and_pack(D + D_BLEND, BLEND, cfg) {
        cfg.equation.rgb.a = MALI_BLEND_OPERAND_A_SRC;
        cfg.equation.rgb.b = MALI_BLEND_OPERAND_B_DEST;
        cfg.equation.rgb.c = MALI_BLEND_OPERAND_C_ZERO;
        cfg.equation.alpha.a = MALI_BLEND_OPERAND_A_SRC;
        cfg.equation.alpha.b = MALI_BLEND_OPERAND_B_DEST;
        cfg.equation.alpha.c = MALI_BLEND_OPERAND_C_ZERO;
        cfg.equation.color_mask = 0xf;
        cfg.internal.mode = MALI_BLEND_MODE_OPAQUE;
        cfg.internal.fixed_function.num_comps = 4;
        cfg.internal.fixed_function.conversion.memory_format = MALI_RGBA8_TB << 12;   /* RGBA order 0 */
    }
    /* depth/stencil: always passes, nothing written; local storage: none */
    pan_cast_and_pack(D + D_ZSD, DEPTH_STENCIL, cfg) {
        cfg.front_compare_function = MALI_FUNC_ALWAYS;
        cfg.back_compare_function = MALI_FUNC_ALWAYS;
        cfg.front_stencil_fail = cfg.front_depth_fail = cfg.front_depth_pass = MALI_STENCIL_OP_KEEP;
        cfg.back_stencil_fail = cfg.back_depth_fail = cfg.back_depth_pass = MALI_STENCIL_OP_KEEP;
        cfg.depth_function = MALI_FUNC_ALWAYS;
        cfg.shader_read_only_z_s = true;
    }
    pan_cast_and_pack(D + D_TLS, LOCAL_STORAGE, cfg) {
        cfg.tls_size = 0;
    }
    /* the shader programs */
    pan_cast_and_pack(D + D_SPD_POS, SHADER_PROGRAM, cfg) {
        cfg.stage = MALI_SHADER_STAGE_VERTEX;
        cfg.register_allocation = Vs.info.work_reg_count <= 32 ? MALI_SHADER_REGISTER_ALLOCATION_32_PER_THREAD
                                                                 : MALI_SHADER_REGISTER_ALLOCATION_64_PER_THREAD;
        cfg.preload.r48_r63 = (uint32_t)(Vs.info.preload >> 48);
    }
    RjbAddress(&B, Db, D_SPD_POS + 8, Xb, 0);
    pan_cast_and_pack(D + D_SPD_FRAG, SHADER_PROGRAM, cfg) {
        cfg.stage = MALI_SHADER_STAGE_FRAGMENT;
        cfg.register_allocation = Fs.info.work_reg_count <= 32 ? MALI_SHADER_REGISTER_ALLOCATION_32_PER_THREAD
                                                                 : MALI_SHADER_REGISTER_ALLOCATION_64_PER_THREAD;
        cfg.preload.r48_r63 = (uint32_t)(Fs.info.preload >> 48);
    }
    RjbAddress(&B, Db, D_SPD_FRAG + 8, Xb, X_FRAG);
    /* the compiler's constants (a pair of words at least, so the pointers are real ones) */
    for (i = 0; i < Vs.info.fau_count; i++) {
        ((ULONG *)(D + D_FAU_VS))[i] = Vs.info.fau[i].value;
    }
    for (i = 0; i < Fs.info.fau_count; i++) {
        ((ULONG *)(D + D_FAU_FS))[i] = Fs.info.fau[i].value;
    }
    VsFau = Vs.info.fau_count < 2 ? 1 : (Vs.info.fau_count + 1) / 2;
    FsFau = Fs.info.fau_count < 2 ? 1 : (Fs.info.fau_count + 1) / 2;
    /* the tiler context: fresh, the job's only pass */
    pan_cast_and_pack(D + D_TILER, TILER_CONTEXT, cfg) {
        cfg.hierarchy_mask = HierarchyMask(A0_SIZE, A0_SIZE, (A0_TILER_FEATURES >> 8) & 0xf);
        cfg.sample_pattern = MALI_SAMPLE_PATTERN_SINGLE_SAMPLED;
        cfg.sample_test_disable = true;
        cfg.first_provoking_vertex = true;
        cfg.fb_width = A0_SIZE;
        cfg.fb_height = A0_SIZE;
        cfg.geometry_buffer_size = 0x10000;
    }
    RjbAddress(&B, Db, D_TILER + 24, Db, D_HEAP);
    RjbReloc(&B, Db, D_TILER + 32, Db, 12, 52, 12, D_GEOMETRY);

    /* the stream: Woa64GpuTest's draw, instruction for instruction */
    c.B = &B;
    c.Buf = Db;
    c.Base = D_STREAM;
    c.W = (ULONG64 *)(D + D_STREAM);
    c.N = 0;
    c.Max = (D_HEAP - D_STREAM) / 8;
    Cs(&c, 34ULL << 56 | 0xf);                              /* REQ_RESOURCE compute, fragment, tiler, IDVS */
    Cs(&c, CS_STATE(0, 3));                                 /* scoreboards */
    Cs(&c, CS_STATE(9, 0x8));
    Cs(&c, CS_STATE(1, 0));
    Cs(&c, CS_STATE(2, 1));
    Cs(&c, CS_STATE(8, 0xf0));
    Cs(&c, CS_MOVE32(74, 0));                               /* caches: L2 and LSC cleaned, the others invalidated */
    Cs(&c, 36ULL << 56 | 74ULL << 40 | 2ULL << 8 | 1ULL << 4 | 1);
    Cs(&c, CS_WAIT_ALL);
    CsAddr(&c, 0, W64RJ_TARGET_HEAP, 0);                    /* the queue's tiler heap */
    Cs(&c, 48ULL << 56);                                    /* HEAP_SET r0 */
    Cs(&c, CS_MOVE48(0, 0));                                /* no resource tables */
    Cs(&c, CS_MOVE48(4, 0));
    CsAddr(&c, 8, Db, D_FAU_VS);
    CsAddrHigh(&c, 9, Db, D_FAU_VS, VsFau << 24);
    CsAddr(&c, 12, Db, D_FAU_FS);
    CsAddrHigh(&c, 13, Db, D_FAU_FS, FsFau << 24);
    CsAddr(&c, 16, Db, D_SPD_POS);
    Cs(&c, CS_MOVE48(18, 0));                               /* no varying shader */
    CsAddr(&c, 20, Db, D_SPD_FRAG);
    CsAddr(&c, 24, Db, D_TLS);
    Cs(&c, CS_MOVE32(32, 0));                               /* global attribute offset */
    Cs(&c, CS_MOVE32(33, 3));                               /* three vertices */
    Cs(&c, CS_MOVE32(34, 1));                               /* one instance */
    Cs(&c, CS_MOVE32(35, 0));
    Cs(&c, CS_MOVE32(36, 0));
    Cs(&c, CS_MOVE32(37, 0));
    Cs(&c, CS_MOVE32(38, 0x03001000));                      /* DCD2: target 0 written */
    Cs(&c, CS_MOVE32(39, 0));
    CsAddr(&c, 40, Db, D_TILER);
    Cs(&c, CS_MOVE32(42, 0));                               /* scissor: all of it */
    Cs(&c, CS_MOVE32(43, (A0_SIZE - 1) | (A0_SIZE - 1) << 16));
    Cs(&c, CS_MOVE32(44, 0x00000000));                      /* depth clamps 0.0 and 1.0 */
    Cs(&c, CS_MOVE32(45, 0x3f800000));
    Cs(&c, CS_MOVE48(46, 0));                               /* no occlusion query */
    Cs(&c, CS_MOVE32(48, 0));                               /* no varyings */
    CsAddr(&c, 50, Db, D_BLEND | 1);                        /* one blend descriptor */
    CsAddr(&c, 52, Db, D_ZSD);
    Cs(&c, CS_MOVE48(54, 0));                               /* no index buffer */
    Cs(&c, CS_MOVE32(56, 0x00400008));                      /* triangles, the basic position FIFO */
    Cs(&c, CS_MOVE32(57, 0x04800000));                      /* DCD0: scissor to bounding box, zero areas culled */
    Cs(&c, CS_MOVE32(58, 0x0001ffff));                      /* DCD1: every sample, target 0 */
    Cs(&c, CS_MOVE32(60, 0x3f800000));                      /* primitive size 1.0 */
    Cs(&c, CS_MOVE32(61, 0));                               /* tiler flags 2 */
    Cs(&c, CS_MOVE32(62, 0));
    Cs(&c, CS_MOVE32(63, 0));
    Cs(&c, 49ULL << 56);                                    /* HEAP_OPERATION vertex/tiler started */
    Cs(&c, 6ULL << 56 | 1ULL << 33 | 1ULL << 38);           /* RUN_IDVS */
    Cs(&c, CS_WAIT_ALL);
    Cs(&c, 9ULL << 56);                                     /* FINISH_TILING */
    Cs(&c, CS_WAIT_ALL);
    Cs(&c, 49ULL << 56 | 1ULL << 32);                       /* HEAP_OPERATION vertex/tiler completed */
    Cs(&c, CS_WAIT_ALL);
    CsAddr(&c, 40, Db, D_FBD | 1);                          /* the framebuffer (one target) */
    Cs(&c, CS_MOVE32(42, 0));
    Cs(&c, CS_MOVE32(43, (A0_SIZE - 1) | (A0_SIZE - 1) << 16));
    Cs(&c, CS_MOVE48(44, 0));                               /* no tile enable map */
    Cs(&c, CS_MOVE32(46, 0));
    Cs(&c, 7ULL << 56);                                     /* RUN_FRAGMENT */
    Cs(&c, CS_WAIT_ALL);
    CsAddr(&c, 74, Db, D_TILER);                            /* the pass's chunks given back */
    Cs(&c, 20ULL << 56 | 70ULL << 48 | 74ULL << 40 | 0xfULL << 16 | 40);
    Cs(&c, CS_WAIT_ALL);
    Cs(&c, 11ULL << 56 | 70ULL << 40 | 72ULL << 32 | 1);   /* FINISH_FRAGMENT */
    Cs(&c, CS_WAIT_ALL);

    RjbData(&B, Db, 0, D, D_IMAGE);
    RjbData(&B, Xb, 0, X, (ULONG)(X_FRAG + Fs.size));
    RjbFill(&B, Tb, 0, A0_SIZE * A0_SIZE * 4, W64RJ_P_WORD, 0, 0, 0, 0x55555555u);  /* neither colour */

    memset(&H, 0, sizeof(H));
    H.Kind = W64RJ_KIND_A0;
    H.Flags = W64RJ_F_EXACT;
    H.StreamBuffer = Db;
    H.StreamOffset = D_STREAM;
    H.StreamBytes = c.N * 8;
    H.TargetBuffer = Tb;
    H.TargetWidth = A0_SIZE;
    H.TargetHeight = A0_SIZE;
    H.TargetStride = A0_SIZE * 4;
    H.HeapChunkBytes = A0_CHUNK_BYTES;
    H.HeapChunks = A0_CHUNKS;
    H.TimeoutMs = 2000;
    H.Draws = 1;
    H.ClearColour = BGRA_OF(A0_CLEAR_RGBA);
    H.ExpectColour = 0xffff8040u;                       /* (1, 0.5, 0.25, 1) as B, G, R, A bytes */
    H.ExpectColour2 = 0xffff7f40u;
    H.ExpectLo = 7900;                                  /* the triangle (64,192) (192,192) (128,64): 8192 */
    H.ExpectHi = 8500;
    H.Sentinel = 0x55555555u;
    H.TilerFeatures = A0_TILER_FEATURES;
    Bytes = RjbFinish(&B, &H, Out, Size);
    if (Bytes == 0) {
        *Why = B.Bad ? 5 : 6;
    }
Done:
    RjbFree(&B);
    free(D);
    free(X);
    w64gpucc_free(&Vs);
    w64gpucc_free(&Fs);
    return Bytes;
}

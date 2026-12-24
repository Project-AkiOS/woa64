/*
 * replay.c: the replay jobs Woa64GpuUmd.dll hands the miniport (stage 3 step A, w64rj.h). The job is built here on
 * the compile thread, from our compiler's output and descriptors packed with Mesa's genxml pack headers (v10
 * layouts, arch 11's scoreboard state and TILER_FLAGS2), and holds everything the GPU needs; the miniport only makes
 * the buffers, copies, relocates and submits it through Woa64Gpu's kernel interface.
 *
 *   A0  a clear and one triangle of the compiler's test shaders, compiled in this process: the draw Woa64GpuTest
 *       proved (r146: 8192 pixels), but into a BGRA8 target as dwm's swap chain is, and run from the kernel
 *   A1  a frame dwm drew (observe.c's capture), every draw into the target it presents (and into the other targets
 *       it samples, each in a pass of its own before), twice (below)
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Portable (no Windows calls): the host test builds the same jobs natively (tests/replay_test.c).
 */
#include <stdlib.h>
#include <string.h>

#include "w64umd.h"
#include "w64cap.h"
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

/* a record with Data bytes of data after it: zeroed, the data too unless Fill is 0 (the caller writes all Data bytes
   then; the padding to 8 is zeroed here) */
static W64RJ_RECORD *RjbRecordEx(RJB *B, ULONG Type, ULONG Buf, ULONG Off, ULONG Bytes, ULONG Data, int Fill)
{
    W64RJ_RECORD *R;
    ULONG Need = (ULONG)sizeof(*R) + ((Data + 7) & ~7u);

    if (B->NRec == W64RJ_RECORDS_MOST || B->RecMax - B->RecAt < Need) {
        B->Bad = 1;
        return NULL;
    }
    R = (W64RJ_RECORD *)(B->Rec + B->RecAt);
    if (Fill) {
        memset(R, 0, Need);
    } else {
        memset(R, 0, sizeof(*R));
        memset((UCHAR *)(R + 1) + Data, 0, Need - sizeof(*R) - Data);
    }
    R->Type = Type;
    R->Buffer = Buf;
    R->Offset = Off;
    R->Bytes = Bytes;
    B->RecAt += Need;
    B->NRec++;
    return R;
}

static W64RJ_RECORD *RjbRecord(RJB *B, ULONG Type, ULONG Buf, ULONG Off, ULONG Bytes, ULONG Data)
{
    return RjbRecordEx(B, Type, Buf, Off, Bytes, Data, 1);
}

/* the builder on memory kept by the caller (Rel: W64RJ_RELOCS_MOST entries, Rec: RecMax bytes) */
static void RjbOn(RJB *B, W64RJ_RELOC *Rel, UCHAR *Rec, ULONG RecMax)
{
    memset(B, 0, sizeof(*B));
    B->Rel = Rel;
    B->Rec = Rec;
    B->RecMax = RecMax;
}

static void RjbData(RJB *B, ULONG Buf, ULONG Off, const void *Data, ULONG Bytes)
{
    W64RJ_RECORD *R = RjbRecordEx(B, W64RJ_R_DATA, Buf, Off, Bytes, Bytes, 0);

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

/* ---------------------------------------------------------------------------------------------------------------- */
/* A1: a captured dwm frame (w64cap.h)                                                                               */
/*                                                                                                                   */
/* Every draw of the frame into the target the frame presents, as it was drawn: its shaders compiled as a pair (the  */
/* pixel shader's varyings laid out by the vertex shader's), its state translated into Mali descriptors, the content */
/* of its buffers and textures from the capture's snapshots. Twice: pass 1 into T1 over clear colour 1, textures of  */
/* unknown content given pattern 1, pass 2 into T2 over clear colour 2 with pattern 2. Where the two agree, the      */
/* pixel depends only on what the job knew (the frame's earlier content and textures of other processes do not      */
/* reach it), and the miniport compares it with the image the frame presented. Draws into other targets the frame    */
/* samples: in passes of their own before each pass's (OFF, below).                                                  */

#define A1_D_BYTES      0x200000u       /* D: descriptors and stream (the data record), then the geometry buffers */
#define A1_D_IMAGE_MOST 0x60000u
#define A1_D_GEOM1      0x80000u
#define A1_D_GEOM2      0x90000u
#define A1_X_BYTES      0x20000u        /* X: the shaders' code */
#define A1_S_BYTES      0x400000u       /* S: patterns, a zeroed area, the snapshots' content (the data record) */
#define A1_S_PAT1       0x00000u
#define A1_S_PAT2       0x40000u
#define A1_S_ZEROES     0x80000u
#define A1_S_ZEROES_BYTES 0x10000u
#define A1_S_DATA       0x90000u
#define A1_S_DATA_MOST  0x340000u
#define A1_PAT          256u            /* the patterns: 256 x 256 BGRA8 */
#define A1_CHUNK_BYTES  0x200000u
#define A1_CHUNKS       4u
#define A1_TABLES       8u              /* resource tables (Mesa's 7, rounded up to 4) */
#define A1_CLEAR1       0xff402010u     /* the tile buffer's layout: R in the low byte */
#define A1_CLEAR2       0x00bfdfefu     /* every channel of it different, alpha too */
#define A1_SENTINEL     0x55555555u
#define A1_DRAW_ROOM    0x3000u         /* D bytes a draw may need at most */
#define A1_RELOC_ROOM   160u
#define A1_SURFS        8u              /* surfaces of other processes a job reads (A2), each a buffer per pass */

/* D3D10_DDI_BLEND / D3D10_DDI_BLEND_OP numbering */
enum { BL_ZERO = 1, BL_ONE, BL_SRC_COLOR, BL_INV_SRC_COLOR, BL_SRC_ALPHA, BL_INV_SRC_ALPHA, BL_DEST_ALPHA,
       BL_INV_DEST_ALPHA, BL_DEST_COLOR, BL_INV_DEST_COLOR, BL_SRC_ALPHA_SAT, BL_FACTOR = 14, BL_INV_FACTOR };
enum { OP_ADD = 1, OP_SUB, OP_REVSUB, OP_MIN, OP_MAX };

static ULONG Fui(float f)
{
    ULONG u;

    memcpy(&u, &f, sizeof(u));
    return u;
}

/* a factor as the C operand (and whether inverted); -1: not one the fixed function has */
static int FactorC(ULONG F, int *Invert)
{
    *Invert = 0;
    switch (F) {
    case BL_ZERO: return MALI_BLEND_OPERAND_C_ZERO;
    case BL_ONE: *Invert = 1; return MALI_BLEND_OPERAND_C_ZERO;
    case BL_SRC_COLOR: return MALI_BLEND_OPERAND_C_SRC;
    case BL_INV_SRC_COLOR: *Invert = 1; return MALI_BLEND_OPERAND_C_SRC;
    case BL_SRC_ALPHA: return MALI_BLEND_OPERAND_C_SRC_ALPHA;
    case BL_INV_SRC_ALPHA: *Invert = 1; return MALI_BLEND_OPERAND_C_SRC_ALPHA;
    case BL_DEST_ALPHA: return MALI_BLEND_OPERAND_C_DEST_ALPHA;
    case BL_INV_DEST_ALPHA: *Invert = 1; return MALI_BLEND_OPERAND_C_DEST_ALPHA;
    case BL_DEST_COLOR: return MALI_BLEND_OPERAND_C_DEST;
    case BL_INV_DEST_COLOR: *Invert = 1; return MALI_BLEND_OPERAND_C_DEST;
    case BL_FACTOR: return MALI_BLEND_OPERAND_C_CONSTANT;
    case BL_INV_FACTOR: *Invert = 1; return MALI_BLEND_OPERAND_C_CONSTANT;
    default: return -1;
    }
}

/* result = A + B * C (each of A and B negated or not, C inverted or not): S * Fs (op) D * Fd as one of those */
static int BlendFunction(ULONG S, ULONG Dst, ULONG Op, struct MALI_BLEND_FUNCTION *f)
{
    int Cs, Cd, Is, Id;

    memset(f, 0, sizeof(*f));
    if (Op < OP_ADD || Op > OP_REVSUB) {
        return -1;
    }
    Cs = FactorC(S, &Is);
    Cd = FactorC(Dst, &Id);
    if (Cs < 0 || Cd < 0) {
        return -1;
    }
    if (S == BL_ZERO) {                                     /* (op) D * Fd */
        f->a = MALI_BLEND_OPERAND_A_ZERO;
        f->b = MALI_BLEND_OPERAND_B_DEST;
        f->c = Cd;
        f->invert_c = Id;
        f->negate_b = Op == OP_SUB;
    } else if (S == BL_ONE) {                               /* S (op) D * Fd */
        f->a = MALI_BLEND_OPERAND_A_SRC;
        f->b = MALI_BLEND_OPERAND_B_DEST;
        f->c = Cd;
        f->invert_c = Id;
        f->negate_b = Op == OP_SUB;
        f->negate_a = Op == OP_REVSUB;
    } else if (Dst == BL_ZERO) {                            /* S * Fs (op) 0 */
        f->a = MALI_BLEND_OPERAND_A_ZERO;
        f->b = MALI_BLEND_OPERAND_B_SRC;
        f->c = Cs;
        f->invert_c = Is;
        f->negate_b = Op == OP_REVSUB;
    } else if (Dst == BL_ONE) {                             /* S * Fs (op) D */
        f->a = MALI_BLEND_OPERAND_A_DEST;
        f->b = MALI_BLEND_OPERAND_B_SRC;
        f->c = Cs;
        f->invert_c = Is;
        f->negate_a = Op == OP_SUB;
        f->negate_b = Op == OP_REVSUB;
    } else if (S == Dst) {                                  /* (S (op) D) * F */
        f->a = MALI_BLEND_OPERAND_A_ZERO;
        f->b = Op == OP_ADD ? MALI_BLEND_OPERAND_B_SRC_PLUS_DEST : MALI_BLEND_OPERAND_B_SRC_MINUS_DEST;
        f->c = Cs;
        f->invert_c = Is;
        f->negate_b = Op == OP_REVSUB;
    } else if (Cs == Cd && Is != Id) {                      /* S * F (op) D * (1 - F) = D + (S -/+ D) * F */
        f->a = MALI_BLEND_OPERAND_A_DEST;
        f->b = Op == OP_ADD ? MALI_BLEND_OPERAND_B_SRC_MINUS_DEST : MALI_BLEND_OPERAND_B_SRC_PLUS_DEST;
        f->c = Cs;
        f->invert_c = Is;
        f->negate_a = Op == OP_SUB;
        f->negate_b = Op == OP_REVSUB;
    } else {
        return -1;
    }
    return 0;
}

static int UsesConstant(ULONG F)
{
    return F == BL_FACTOR || F == BL_INV_FACTOR;
}

static int ReadsDest(ULONG S, ULONG D)
{
    return D != BL_ZERO || S == BL_DEST_ALPHA || S == BL_INV_DEST_ALPHA || S == BL_DEST_COLOR ||
           S == BL_INV_DEST_COLOR;
}

int w64u_a1_blend(const W64UMD_BLEND *Blend, const float Factor[4], void *Out)
{
    static const W64UMD_BLEND Default = { 0, 0, 0, 0, { 0, 0, BL_ONE, BL_ZERO, OP_ADD, BL_ONE, BL_ZERO, OP_ADD, 0,
                                                       0xF, { 0, 0 } }, 0, 0 };
    const W64UMD_RTBLEND *r;
    struct MALI_BLEND_FUNCTION Rgb, Alpha;
    int Constant;
    float k = 0;

    if (Blend == NULL) {
        Blend = &Default;
    }
    r = &Blend->Rt0;
    if (Blend->AlphaToCoverage || r->LogicEnable) {
        return W64RJ_W_BLEND;
    }
    memset(Out, 0, 16);
    if ((r->Mask & 0xF) == 0) {
        pan_cast_and_pack(Out, BLEND, cfg) {
            cfg.enable = false;
            cfg.internal.mode = MALI_BLEND_MODE_OFF;
        }
        return 0;
    }
    if (!r->Enable) {
        /* a replace: opaque when every channel is written, else the fixed function keeps the others */
        pan_cast_and_pack(Out, BLEND, cfg) {
            cfg.round_to_fb_precision = true;
            cfg.load_destination = (r->Mask & 0xF) != 0xF;
            cfg.equation.rgb.a = cfg.equation.alpha.a = MALI_BLEND_OPERAND_A_SRC;
            cfg.equation.rgb.b = cfg.equation.alpha.b = MALI_BLEND_OPERAND_B_SRC;
            cfg.equation.rgb.c = cfg.equation.alpha.c = MALI_BLEND_OPERAND_C_ZERO;
            cfg.equation.color_mask = r->Mask & 0xF;
            cfg.internal.mode = (r->Mask & 0xF) == 0xF ? MALI_BLEND_MODE_OPAQUE : MALI_BLEND_MODE_FIXED_FUNCTION;
            cfg.internal.fixed_function.num_comps = 4;
            cfg.internal.fixed_function.conversion.memory_format = MALI_RGBA8_TB << 12;
        }
        return 0;
    }
    if (BlendFunction(r->Src, r->Dst, r->Op, &Rgb) != 0 || BlendFunction(r->SrcA, r->DstA, r->OpA, &Alpha) != 0) {
        return W64RJ_W_BLEND;
    }
    Constant = UsesConstant(r->Src) || UsesConstant(r->Dst) || UsesConstant(r->SrcA) || UsesConstant(r->DstA);
    if (Constant) {
        /* one constant for all four channels (the fixed function's) */
        k = Factor != NULL ? Factor[0] : 0;
        if (Factor == NULL || Factor[1] != k || Factor[2] != k || Factor[3] != k) {
            return W64RJ_W_BLEND;
        }
        k = k < 0 ? 0 : k > 1 ? 1 : k;
    }
    pan_cast_and_pack(Out, BLEND, cfg) {
        cfg.round_to_fb_precision = true;
        cfg.load_destination = ReadsDest(r->Src, r->Dst) || ReadsDest(r->SrcA, r->DstA) || (r->Mask & 0xF) != 0xF;
        if (Constant) {
            cfg.blend_constant = (uint32_t)(k * 255.0f + 0.5f) << 8;
        }
        cfg.equation.rgb = Rgb;
        cfg.equation.alpha = Alpha;
        cfg.equation.color_mask = r->Mask & 0xF;
        cfg.internal.mode = MALI_BLEND_MODE_FIXED_FUNCTION;
        cfg.internal.fixed_function.num_comps = 4;
        cfg.internal.fixed_function.conversion.memory_format = MALI_RGBA8_TB << 12;
    }
    return 0;
}

static enum mali_wrap_mode Wrap(ULONG a)
{
    switch (a) {
    case 1: return MALI_WRAP_MODE_REPEAT;
    case 2: return MALI_WRAP_MODE_MIRRORED_REPEAT;
    case 4: return MALI_WRAP_MODE_CLAMP_TO_BORDER;
    case 5: return MALI_WRAP_MODE_MIRRORED_CLAMP_TO_EDGE;
    default: return MALI_WRAP_MODE_CLAMP_TO_EDGE;     /* 3 CLAMP */
    }
}

void w64u_a1_sampler(const W64UMD_SAMPLER *s, void *Out, int *Approx)
{
    /* D3D's default sampler: linear filtering, clamped, no comparison */
    static const W64UMD_SAMPLER Default = { 0x15, 3, 3, 3, 8, 1, 0.0f, -3.402823466e+38f, 3.402823466e+38f,
                                            { 1, 1, 1, 1 }, 0, 0 };

    if (s == NULL) {
        s = &Default;
    }
    *Approx = (s->Filter & 0x40) != 0;                  /* anisotropic: filtered as linear */
    pan_cast_and_pack(Out, SAMPLER, cfg) {
        cfg.wrap_mode_s = Wrap(s->U);
        cfg.wrap_mode_t = Wrap(s->V);
        cfg.wrap_mode_r = Wrap(s->W);
        cfg.minify_nearest = !(s->Filter & 0x40) && !(s->Filter & 0x10);
        cfg.magnify_nearest = !(s->Filter & 0x40) && !(s->Filter & 0x04);
        cfg.mipmap_mode = (s->Filter & 0x41) ? MALI_MIPMAP_MODE_TRILINEAR : MALI_MIPMAP_MODE_NEAREST;
        cfg.normalized_coordinates = true;
        cfg.minimum_lod = s->MinLod < 0 ? 0 : s->MinLod > 15.99f ? 15.99f : s->MinLod;
        cfg.maximum_lod = s->MaxLod < 0 ? 0 : s->MaxLod > 15.99f ? 15.99f : s->MaxLod;
        cfg.lod_bias = s->MipBias < -15.99f ? -15.99f : s->MipBias > 15.99f ? 15.99f : s->MipBias;
        cfg.compare_function = (s->Filter & 0x80) && s->Compare >= 1 && s->Compare <= 8 ?
                               (enum mali_func)(s->Compare - 1) : MALI_FUNC_NEVER;
        cfg.border_color_r = Fui(s->Border[0]);
        cfg.border_color_g = Fui(s->Border[1]);
        cfg.border_color_b = Fui(s->Border[2]);
        cfg.border_color_a = Fui(s->Border[3]);
    }
}

#define FMT(m, o, srgb) ((ULONG)(m) << 12 | (ULONG)(o) | (ULONG)(srgb) << 20)

ULONG w64u_a1_texture_format(ULONG Dxgi, ULONG *Bytes)
{
    *Bytes = 4;
    switch (Dxgi) {
    case 87: return FMT(MALI_RGBA8_UNORM, MALI_RGB_COMPONENT_ORDER_BGRA, 0);      /* B8G8R8A8_UNORM */
    case 91: return FMT(MALI_RGBA8_UNORM, MALI_RGB_COMPONENT_ORDER_BGRA, 1);      /* ..._SRGB */
    case 88: return FMT(MALI_RGBA8_UNORM, MALI_RGB_COMPONENT_ORDER_BGR1, 0);      /* B8G8R8X8_UNORM */
    case 93: return FMT(MALI_RGBA8_UNORM, MALI_RGB_COMPONENT_ORDER_BGR1, 1);
    case 28: return FMT(MALI_RGBA8_UNORM, MALI_RGB_COMPONENT_ORDER_RGBA, 0);      /* R8G8B8A8_UNORM */
    case 29: return FMT(MALI_RGBA8_UNORM, MALI_RGB_COMPONENT_ORDER_RGBA, 1);
    case 61: *Bytes = 1; return FMT(MALI_R8_UNORM, MALI_RGB_COMPONENT_ORDER_RGB1, 0);     /* R8_UNORM */
    case 49: *Bytes = 2; return FMT(MALI_RG8_UNORM, MALI_RGB_COMPONENT_ORDER_RGB1, 0);    /* R8G8_UNORM */
    case 41: return FMT(MALI_R32F, MALI_RGB_COMPONENT_ORDER_RGB1, 0);                     /* R32_FLOAT */
    case 54: *Bytes = 2; return FMT(MALI_R16F, MALI_RGB_COMPONENT_ORDER_RGB1, 0);         /* R16_FLOAT */
    case 10: *Bytes = 8; return FMT(MALI_RGBA16F, MALI_RGB_COMPONENT_ORDER_RGBA, 0);      /* R16G16B16A16_FLOAT */
    case 2: *Bytes = 16; return FMT(MALI_RGBA32F, MALI_RGB_COMPONENT_ORDER_RGBA, 0);      /* R32G32B32A32_FLOAT */
    default: *Bytes = 0; return 0;
    }
}

/* the texture a view of a surface the miniport reads is: an A8_UNORM surface comes as B8G8R8A8 pixels 0, 0, 0, A (what
   an A8 view samples), anything else as it is */
static ULONG SurfTexFormat(const W64C_SNAP *s, ULONG View, ULONG *Bytes)
{
    if (s != NULL && s->Status == W64C_S_SURFACE && s->Format == 65 && (View == 65 || View == 0)) {
        *Bytes = 4;
        return FMT(MALI_RGBA8_UNORM, MALI_RGB_COMPONENT_ORDER_BGRA, 0);
    }
    return w64u_a1_texture_format(View, Bytes);
}

ULONG w64u_a1_attribute_format(ULONG Dxgi, ULONG *Bytes)
{
    switch (Dxgi) {
    case 2:  *Bytes = 16; return FMT(MALI_RGBA32F, MALI_RGB_COMPONENT_ORDER_RGBA, 0);
    case 6:  *Bytes = 12; return FMT(MALI_RGB32F, MALI_RGB_COMPONENT_ORDER_RGB1, 0);
    case 16: *Bytes = 8; return FMT(MALI_RG32F, MALI_RGB_COMPONENT_ORDER_RGB1, 0);
    case 41: *Bytes = 4; return FMT(MALI_R32F, MALI_RGB_COMPONENT_ORDER_RGB1, 0);
    case 28: *Bytes = 4; return FMT(MALI_RGBA8_UNORM, MALI_RGB_COMPONENT_ORDER_RGBA, 0);
    case 87: *Bytes = 4; return FMT(MALI_RGBA8_UNORM, MALI_RGB_COMPONENT_ORDER_BGRA, 0);
    case 31: *Bytes = 4; return FMT(MALI_RGBA8_SNORM, MALI_RGB_COMPONENT_ORDER_RGBA, 0);
    case 30: *Bytes = 4; return FMT(MALI_RGBA8UI, MALI_RGB_COMPONENT_ORDER_RGBA, 0);
    case 10: *Bytes = 8; return FMT(MALI_RGBA16F, MALI_RGB_COMPONENT_ORDER_RGBA, 0);
    case 11: *Bytes = 8; return FMT(MALI_RGBA16_UNORM, MALI_RGB_COMPONENT_ORDER_RGBA, 0);
    case 34: *Bytes = 4; return FMT(MALI_RG16F, MALI_RGB_COMPONENT_ORDER_RGB1, 0);
    case 35: *Bytes = 4; return FMT(MALI_RG16_UNORM, MALI_RGB_COMPONENT_ORDER_RGB1, 0);
    case 36: *Bytes = 4; return FMT(MALI_RG16UI, MALI_RGB_COMPONENT_ORDER_RGB1, 0);      /* R16G16_UINT */
    case 38: *Bytes = 4; return FMT(MALI_RG16I, MALI_RGB_COMPONENT_ORDER_RGB1, 0);       /* R16G16_SINT */
    case 42: *Bytes = 4; return FMT(MALI_R32UI, MALI_RGB_COMPONENT_ORDER_RGB1, 0);
    case 49: *Bytes = 2; return FMT(MALI_RG8_UNORM, MALI_RGB_COMPONENT_ORDER_RGB1, 0);
    default: *Bytes = 0; return 0;
    }
}

/* ---------------------------------------------------------------------------------------------------------------- */

typedef struct ARENA {
    UCHAR  *P;
    ULONG   At, Max;
    int     Bad;
} ARENA;

static ULONG Take(ARENA *a, ULONG Bytes, ULONG Align)
{
    ULONG o = (a->At + Align - 1) & ~(Align - 1);

    if (o > a->Max || Bytes > a->Max - o) {
        a->Bad = 1;
        return 0;
    }
    a->At = o + Bytes;
    return o;
}

/* a shader pair, compiled once for every draw that uses it */
typedef struct PAIR {
    USHORT  Vs, Ps;
    int     Status;                     /* 0 ok, else W64RJ_W_* */
    struct w64gpucc_result V, F;        /* (Cached: copies of the cache's, its code not ours to free) */
    int     Cached;
    ULONG   XV, XF;                     /* their code in X */
} PAIR;

/*
 * The pairs compiled, kept across builds (dwm draws its frames with a handful of shaders: the build compiled each of
 * its pairs three times every frame, about half of its time). Keyed by the two shaders' containers (the bytecode
 * and signatures the compile reads, and nothing else does): a CRC of each picks the entry, the containers' bytes
 * decide. A pair that did not compile is kept too (as its status). At most A1_PAIRS_KEPT; when full, the entry used
 * longest ago by an earlier build is replaced; when every entry is this build's, the pair is compiled for this build
 * only. Used by the compile thread alone (one at a time; a build that raised an exception left no half entry: an
 * entry is filled first and counted last).
 */
#define A1_PAIRS_KEPT   32u
typedef struct PAIRKEPT {
    ULONG   CrcV, CrcP;
    size_t  BytesV, BytesP;
    UCHAR  *BlobV, *BlobP;              /* the containers */
    int     Status;                     /* 0 compiled, W64RJ_W_COMPILE */
    struct w64gpucc_result V, F;
    ULONG64 Used;                       /* the build that used it last */
} PAIRKEPT;

static PAIRKEPT gKept[A1_PAIRS_KEPT];
static ULONG    gKeptN;
static ULONG64  gBuildNo;
static W64U_PAIR_STATS gPairStats;

void w64u_replay_pair_stats(W64U_PAIR_STATS *Out)
{
    *Out = gPairStats;
}

static UCHAR *ContainerOf(const W64U_JOB *J, size_t *Bytes)
{
    size_t n = w64u_container(J, NULL, 0);
    UCHAR *Blob = n != 0 ? (UCHAR *)malloc(n) : NULL;

    if (Blob != NULL && w64u_container(J, Blob, n) != n) {
        free(Blob);
        Blob = NULL;
    }
    *Bytes = Blob != NULL ? n : 0;
    return Blob;
}

/* the pair compiled from the containers: 0, or W64RJ_W_COMPILE */
static int CompilePair(const UCHAR *BlobV, size_t BytesV, const UCHAR *BlobP, size_t BytesP,
                       struct w64gpucc_result *V, struct w64gpucc_result *F)
{
    struct w64gpucc_dxbc_options O;
    struct w64gpucc_result Alone;
    char Err[96];

    memset(V, 0, sizeof(*V));
    memset(F, 0, sizeof(*F));
    memset(&O, 0, sizeof(O));
    O.gpu_id = W64GPUCC_GPU_ID_G715;
    memset(&Alone, 0, sizeof(Alone));
    if (w64gpucc_compile_dxbc(BlobP, BytesP, &O, &Alone, Err, sizeof(Err)) == 0) {
        O.noperspective_varyings = Alone.info.noperspective_varyings;
        w64gpucc_free(&Alone);
    }
    if (w64gpucc_compile_dxbc(BlobV, BytesV, &O, V, Err, sizeof(Err)) != 0) {
        return W64RJ_W_COMPILE;
    }
    memset(&O, 0, sizeof(O));
    O.gpu_id = W64GPUCC_GPU_ID_G715;
    O.vs_varyings = &V->varyings;
    if (w64gpucc_compile_dxbc(BlobP, BytesP, &O, F, Err, sizeof(Err)) != 0) {
        w64gpucc_free(V);
        memset(V, 0, sizeof(*V));
        return W64RJ_W_COMPILE;
    }
    return 0;
}

/* what a snapshot's content needs in S: [Lo, Hi) of its bytes (buffers), all of it (textures) */
typedef struct NEED {
    ULONG   Lo, Hi;
    ULONG   At;                         /* where byte Lo is in S (0: not placed) */
    ULONG   Pitch;                      /* textures: the rows' pitch in S */
} NEED;

/*
 * Another target of the frame (dwm draws a few quads into a small texture of its own, then that texture into the
 * target it presents): drawn in a pass of its own, into a buffer of the job (one per pass: what it holds may read a
 * pass's pattern), before the passes that sample it. The order the job keeps: the target's first content a clear or
 * a discard, then the draws into it, then the draws that sample it; each pass of the stream draws a target whole, so
 * what a draw samples must be all the frame had drawn into the target by then. A draw into it after it was sampled,
 * a write the job does not replay (a late clear, a copy, a draw that is not drawn), content from before the frame:
 * the draws that sample it from there get the pattern, as when it was not drawn at all. Rows of Stride bytes (64-byte
 * aligned, as the texture plane wants them; the render target's writeback takes the same).
 */
#define A1_OFFS         8u
#define A1_D_GEOM_OFF   0xA0000u        /* the other targets' geometry buffers in D: 64 KiB a target and pass */

/*
 * A target whose content lives on between jobs (W64RJ_R_KEPT, W64U_CAPTURE.Kept): the miniport gives the job the very
 * buffer an earlier job drew it into. Its first event may then be a draw (Init 3: its pass preloads its own earlier
 * content, as step B's preload does the frame's target in place, and its fragment job runs only the box of whole tile
 * blocks its draws touch), or the frame may only sample it (Init 4: no pass). Only in the direct path's jobs: one
 * pass, and a miniport that keeps the buffers.
 */
typedef struct OFF {
    ULONG   Id, W, H, Format, Stride;   /* the resource, its size, DXGI format (87 or 28), row bytes */
    int     Bgra;                       /* memory order B, G, R, A (87), else R, G, B, A */
    int     Init;                       /* its first content: 0 not known, 1 the clear (Clear), 2 discarded (0),
                                           3 what an earlier job left (kept), 4 the same, only sampled */
    ULONG   Clear;                      /* the tile buffer's layout: R in the low byte */
    int     Bound, Dead;                /* a draw sampled it; no longer what the frame drew into it */
    ULONG   Writes, Reads;              /* draws into it planned, draws that sample it */
    ULONG   DeadAt;                     /* phase 3: a draw into it that fell out (W64C_NONE: none) */
    int     Ok;                         /* its buffers made */
    ULONG   Buf[2], Fbd[2], Tiler[2];
    const W64C_KEEP *Keep;              /* what names it to the miniport (NULL: not to be kept) */
    int     Sampled;                    /* the frame does not write it (Init 4) */
    int     Touched, Taint;             /* written before its first content was known; a draw into it reads a
                                           stand-in (a pattern, a buffer not known) */
    ULONG   Kept;                       /* the flags of its W64RJ_R_KEPT record (W64RJ_K_*), 0: none */
} OFF;
_Static_assert(A1_OFFS <= W64RJ_KEPT_MOST, "a W64RJ_R_KEPT record for each other target");

/* the preloads of the kept targets: draws after the frame's own (Emit, Stream: index A1_PRE + k for target k), their
   shaders and textures named past the capture's */
#define A1_PRE          W64RJ_A1_DRAWS
#define A1_ALL_DRAWS    (W64RJ_A1_DRAWS + A1_OFFS)
#define A1_PRE_VS       0xFFFEu
#define A1_PRE_PS       0xFFFFu

typedef struct A1 {
    const W64U_CAPTURE *Cap;
    RJB     B;
    ARENA   D, X, S;
    ULONG   Db, Xb, Sb, T1, T2;
    PAIR    Pair[W64RJ_A1_DRAWS];
    ULONG   NPair;
    NEED    Need[W64C_SNAPS];
    ULONG   DPair[A1_ALL_DRAWS];        /* each draw's pair, or W64C_NONE */
    W64RJ_A1INFO Info;
    ULONG   W, H, Rt;
    ULONG   Missing, Patterns;
    ULONG   Unplaced;                   /* content a draw wanted that found no room in S: zeroes or the pattern there */
    ULONG   Bb, Preload;                /* step B: the base buffer; the first draw is the preload */
    ULONG   InPlace;                    /* W64RJ_F_INPLACE (with a preload, Info.Draw[0] is the box of whole tile
                                           blocks the frame draws in) */
    /* A2: the surfaces of other processes, read by the miniport into a buffer of each pass (W64RJ_R_SURFACE) */
    struct { ULONG Km, W, H, Pitch, Buf[2]; } Surf[A1_SURFS];
    ULONG   NSurf;
    /* the other targets: each draw's (0 the frame's or none, k + 1 Off[k]), the textures that sample one */
    OFF     Off[A1_OFFS];
    ULONG   NOff;
    UCHAR   DOff[W64RJ_A1_DRAWS];
    USHORT  ORead[A1_ALL_DRAWS];
    /* the kept targets' preloads: the draw, its rectangle (the box of tile blocks), its texture (the target) */
    W64C_DRAW Pre[A1_OFFS];
    W64RJ_A1DRAW PreRect[A1_OFFS];
    W64C_SNAP PreSnap[A1_OFFS];
} A1;

static const W64C_DRAW *DrawAt(const A1 *a, ULONG i)
{
    return i < A1_PRE ? &a->Cap->Draw[i] : &a->Pre[i - A1_PRE];
}

/* shader s (index + 1) of the capture, or one of the preload's own; NULL: none */
static const W64U_JOB *ShaderAt(const W64U_CAPTURE *c, ULONG s)
{
    if (s == A1_PRE_VS || s == A1_PRE_PS) {
        return w64u_preload_shader(s == A1_PRE_PS);
    }
    return s != 0 && s <= c->NShader ? c->Shader[s - 1] : NULL;
}

/* the pair (vertex shader Vs, pixel shader Ps: shader index + 1) compiled as a pair: the pixel shader alone first for
   its noperspective varyings, the vertex shader with them, the pixel shader against the vertex shader's layout */
static ULONG PairOf(A1 *a, USHORT Vs, USHORT Ps)
{
    const W64U_CAPTURE *c = a->Cap;
    PAIR *p;
    const W64U_JOB *Jv = ShaderAt(c, Vs), *Jp = ShaderAt(c, Ps);
    ULONG i, k, CrcV, CrcP;
    UCHAR *BlobV, *BlobP;
    size_t BytesV, BytesP;
    PAIRKEPT *K;

    for (i = 0; i < a->NPair; i++) {
        if (a->Pair[i].Vs == Vs && a->Pair[i].Ps == Ps) {
            return i;
        }
    }
    if (a->NPair == W64RJ_A1_DRAWS) {
        return W64C_NONE;
    }
    p = &a->Pair[a->NPair++];
    memset(p, 0, sizeof(*p));
    p->Vs = Vs;
    p->Ps = Ps;
    if (Jv == NULL || Jp == NULL || Jv->Stage != 1 || Jp->Stage != 0) {
        p->Status = Vs == 0 || Ps == 0 ? W64RJ_W_STAGE : W64RJ_W_COMPILE;
        return i;
    }
    BlobV = ContainerOf(Jv, &BytesV);
    BlobP = ContainerOf(Jp, &BytesP);
    if (BlobV == NULL || BlobP == NULL) {
        free(BlobV);
        free(BlobP);
        p->Status = W64RJ_W_COMPILE;
        return i;
    }
    CrcV = w64rj_crc32(0, BlobV, BytesV);
    CrcP = w64rj_crc32(0, BlobP, BytesP);
    for (k = 0; k < gKeptN; k++) {
        K = &gKept[k];
        if (K->CrcV == CrcV && K->CrcP == CrcP && K->BytesV == BytesV && K->BytesP == BytesP &&
            memcmp(K->BlobV, BlobV, BytesV) == 0 && memcmp(K->BlobP, BlobP, BytesP) == 0) {
            break;
        }
    }
    if (k < gKeptN) {
        gPairStats.Hits++;
        free(BlobV);
        free(BlobP);
    } else {
        /* a new pair: an empty entry, else the one an earlier build used longest ago, else this build's own */
        gPairStats.Misses++;
        K = NULL;
        if (gKeptN < A1_PAIRS_KEPT) {
            K = &gKept[gKeptN];
            memset(K, 0, sizeof(*K));
        } else {
            for (k = 0; k < A1_PAIRS_KEPT; k++) {
                if (gKept[k].Used != gBuildNo && (K == NULL || gKept[k].Used < K->Used)) {
                    K = &gKept[k];
                }
            }
        }
        if (K == NULL) {
            gPairStats.Uncached++;
            p->Status = CompilePair(BlobV, BytesV, BlobP, BytesP, &p->V, &p->F);
            free(BlobV);
            free(BlobP);
            if (p->Status != 0) {
                return i;
            }
            goto Compiled;
        }
        if (K < &gKept[gKeptN]) {
            gPairStats.Replaced++;
            free(K->BlobV);
            free(K->BlobP);
            w64gpucc_free(&K->V);
            w64gpucc_free(&K->F);
            memset(&K->V, 0, sizeof(K->V));
            memset(&K->F, 0, sizeof(K->F));
            K->BlobV = K->BlobP = NULL;
            K->BytesV = K->BytesP = 0;       /* (no match until it is whole again) */
        }
        K->Status = CompilePair(BlobV, BytesV, BlobP, BytesP, &K->V, &K->F);
        K->CrcV = CrcV;
        K->CrcP = CrcP;
        K->BlobV = BlobV;
        K->BlobP = BlobP;
        K->BytesP = BytesP;
        K->BytesV = BytesV;                 /* (last: the entry matches only now) */
        if (K == &gKept[gKeptN]) {
            gKeptN++;
        }
    }
    K->Used = gBuildNo;
    if (K->Status != 0) {
        p->Status = K->Status;
        return i;
    }
    p->V = K->V;
    p->F = K->F;
    p->Cached = 1;
Compiled:
    if (p->V.info.tls_size != 0 || p->F.info.tls_size != 0 || p->V.info.wls_size != 0) {
        p->Status = W64RJ_W_TLS;
    } else if (p->V.info.textures_used[0] != 0 || p->V.info.textures_used[1] != 0 || p->V.info.samplers_used != 0 ||
               p->V.info.fau_count > 128 || p->F.info.fau_count > 128 || p->F.info.fs_writes_depth ||
               p->F.info.fs_writes_stencil) {
        p->Status = W64RJ_W_STAGE;
    } else {
        p->XV = Take(&a->X, (ULONG)p->V.size, 256);
        p->XF = Take(&a->X, (ULONG)p->F.size, 256);
        if (a->X.Bad) {
            p->Status = W64RJ_W_ROOM;
        } else {
            memcpy(a->X.P + p->XV, p->V.code, p->V.size);
            memcpy(a->X.P + p->XF, p->F.code, p->F.size);
        }
    }
    return i;
}

static const W64C_SNAP *SnapOf(const A1 *a, ULONG s)
{
    if (s >= W64C_SNAPS && s < W64C_SNAPS + A1_OFFS) {
        return &a->PreSnap[s - W64C_SNAPS];             /* (a kept target, for its own preload) */
    }
    return s < a->Cap->Snaps ? &a->Cap->Snap[s] : NULL;
}

/* room for N more buffers of Bytes each: the count, and their bytes with the others' as the miniport's address space
   holds them (2 MiB each at least), the heap's chunks too */
static int Room(const A1 *a, ULONG64 Bytes, ULONG N)
{
    ULONG64 All = 0;
    ULONG i;

    for (i = 0; i < a->B.NBuf; i++) {
        All += (a->B.Buf[i].Bytes + 0x1FFFFFull) & ~0x1FFFFFull;
    }
    return Bytes <= W64RJ_BUFFER_MOST && a->B.NBuf + N <= W64RJ_BUFFERS_MOST &&
           All + N * ((Bytes + 0x1FFFFF) & ~0x1FFFFFull) + A1_CHUNKS * A1_CHUNK_BYTES <= W64RJ_ALL_MOST;
}

/* the surface slot of a W64C_S_SURFACE snapshot (made at its first read: a buffer per pass), -1: none (no room) */
static int SurfOf(A1 *a, const W64C_SNAP *s)
{
    ULONG64 Pitch, Bytes;
    ULONG i;

    if (s == NULL || s->Status != W64C_S_SURFACE || s->Km == 0 || s->W == 0 || s->H == 0 || s->W > 4096 ||
        s->H > 4096) {
        return -1;
    }
    for (i = 0; i < a->NSurf; i++) {
        if (a->Surf[i].Km == s->Km) {
            return a->Surf[i].W == s->W && a->Surf[i].H == s->H ? (int)i : -1;
        }
    }
    /* the surface's own row pitch when a texture may use it (the miniport can then map it in place), else packed */
    Pitch = s->Pitch >= s->W * 4 && (s->Pitch & 63) == 0 && s->Pitch <= 4 * 8192 ? s->Pitch :
            ((ULONG64)s->W * 4 + 63) & ~63ull;
    Bytes = Pitch * s->H;
    if (a->NSurf == A1_SURFS || !Room(a, Bytes, 2)) {
        return -1;
    }
    i = a->NSurf++;
    a->Surf[i].Km = s->Km;
    a->Surf[i].W = s->W;
    a->Surf[i].H = s->H;
    a->Surf[i].Pitch = (ULONG)Pitch;
    a->Surf[i].Buf[0] = RjbBuffer(&a->B, (ULONG)Bytes, 0);
    a->Surf[i].Buf[1] = a->Cap->StepB ? a->Surf[i].Buf[0] : RjbBuffer(&a->B, (ULONG)Bytes, 0);
    return (int)i;
}

/* SurfOf failed for want of a slot only: 1 */
static int SurfFull(const A1 *a, const W64C_SNAP *s)
{
    ULONG i;

    if (a->NSurf != A1_SURFS || s->Km == 0 || s->W == 0 || s->H == 0 || s->W > 4096 || s->H > 4096) {
        return 0;
    }
    for (i = 0; i < a->NSurf; i++) {
        if (a->Surf[i].Km == s->Km) {
            return 0;
        }
    }
    return 1;
}

static OFF *OffOf(A1 *a, ULONG Id)
{
    ULONG k;

    for (k = 0; Id != 0 && k < a->NOff; k++) {
        if (a->Off[k].Id == Id) {
            return &a->Off[k];
        }
    }
    return NULL;
}

/* a view format that reads what target t's rows hold */
static int OffView(const OFF *t, ULONG F)
{
    return t->Bgra ? F == 87 || F == 88 || F == 91 || F == 93 : F == 28 || F == 29;
}

/* a write into t the job does not replay: what it held is lost (unless nothing was known of it yet) */
static void OffLost(OFF *t)
{
    if (t->Init != 0) {
        t->Dead = 1;
    } else {
        t->Touched = 1;
    }
}

/* the capture's entry of a target that may be kept; NULL: not one, or not a job that may name any (one pass on the
   direct path, every event of the frame listed) */
static const W64C_KEEP *KeepOf(const A1 *a, ULONG Id)
{
    const W64U_CAPTURE *c = a->Cap;
    ULONG k;

    if (!c->StepB || !c->Direct || c->Cut != 0 || a->Info.Draws != c->Draws) {
        return NULL;
    }
    for (k = 0; k < c->NKept && k < W64C_KEPT; k++) {
        if (c->Kept[k].Id == Id && Id != 0) {
            return &c->Kept[k];
        }
    }
    return NULL;
}

/* phase 0: the other targets worth a buffer: drawn into, cleared or discarded, then bound as a pixel shader's texture
   by a later draw; 2D, one mip, one sample, one slice (as created), B8G8R8A8 or R8G8B8A8 UNORM, 4096 x 4096 at most */
static void OffFind(A1 *a)
{
    const W64U_CAPTURE *c = a->Cap;
    ULONG i, j, k, n = a->Info.Draws, Stride;

    for (i = 0; i < n && a->NOff < A1_OFFS; i++) {
        const W64C_DRAW *d = &c->Draw[i];
        const W64C_SNAP *s = NULL;
        OFF *t;
        if ((d->Kind <= W64UMD_E_DRAW_INSTANCED ? d->Rtvs == 0 : d->Kind != W64UMD_E_CLEAR_RTV &&
             d->Kind != W64UMD_E_DISCARD) || d->RtId == 0 || d->RtId == a->Rt || OffOf(a, d->RtId) != NULL) {
            continue;
        }
        for (j = i + 1; j < n && s == NULL; j++) {
            for (k = 0; k < 16 && s == NULL && c->Draw[j].Kind <= W64UMD_E_DRAW_INSTANCED; k++) {
                const W64C_SNAP *p = SnapOf(a, c->Draw[j].Srv[1][k].Snap);
                s = p != NULL && p->Id == d->RtId ? p : NULL;
            }
        }
        Stride = (d->RtW * 4u + 63u) & ~63u;
        if (s == NULL || s->Status != W64C_S_UNKNOWN || s->Dim != 3 || s->Shape != W64C_SHAPE_ONE ||
            s->W != d->RtW || s->H != d->RtH || (d->RtFormat != 87 && d->RtFormat != 28) || d->RtW == 0 ||
            d->RtH == 0 || d->RtW > 4096 || d->RtH > 4096 || (ULONG64)Stride * d->RtH > W64RJ_BUFFER_MOST) {
            continue;
        }
        t = &a->Off[a->NOff++];
        memset(t, 0, sizeof(*t));
        t->Id = d->RtId;
        t->W = d->RtW;
        t->H = d->RtH;
        t->Format = d->RtFormat;
        t->Stride = Stride;
        t->Bgra = d->RtFormat == 87;
        t->DeadAt = W64C_NONE;
        t->Keep = KeepOf(a, t->Id);
    }
}

/* phase 0, after OffFind: the targets of earlier frames this one samples and does not write, in what room is left */
static void KeepFind(A1 *a)
{
    const W64U_CAPTURE *c = a->Cap;
    ULONG i, k, m, n = a->Info.Draws, Stride;

    for (i = 0; i < n; i++) {
        for (k = 0; k < 16 && a->NOff < A1_OFFS && c->Draw[i].Kind <= W64UMD_E_DRAW_INSTANCED; k++) {
            const W64C_SNAP *s = SnapOf(a, c->Draw[i].Srv[1][k].Snap);
            const W64C_KEEP *q;
            OFF *t;
            if (s == NULL || s->Status != W64C_S_UNKNOWN || s->Dim != 3 || s->Shape != W64C_SHAPE_ONE ||
                (s->Format != 87 && s->Format != 28) || s->W == 0 || s->H == 0 || s->W > 4096 || s->H > 4096 ||
                s->Id == a->Rt || OffOf(a, s->Id) != NULL || (q = KeepOf(a, s->Id)) == NULL || q->Gen == 0) {
                continue;
            }
            Stride = (s->W * 4u + 63u) & ~63u;
            for (m = 0; m < n && c->Draw[m].RtId != s->Id; m++) {
            }
            if (m != n || (ULONG64)Stride * s->H > W64RJ_BUFFER_MOST) {
                continue;
            }
            t = &a->Off[a->NOff++];
            memset(t, 0, sizeof(*t));
            t->Id = s->Id;
            t->W = s->W;
            t->H = s->H;
            t->Format = s->Format;
            t->Stride = Stride;
            t->Bgra = s->Format == 87;
            t->DeadAt = W64C_NONE;
            t->Keep = q;
            t->Sampled = 1;
        }
    }
}

/* 1: the preload's shaders compiled */
static int KeepPreload(A1 *a)
{
    ULONG p = PairOf(a, A1_PRE_VS, A1_PRE_PS);

    return p != W64C_NONE && a->Pair[p].Status == 0;
}

/* the flags of target t's W64RJ_R_KEPT record: NEEDS when the job reads what was there, WRITES when it carries every
   write of the frame into it as the frame made it; 0: no record */
static ULONG KeepFlags(const OFF *t)
{
    if (!t->Ok || t->Keep == NULL) {
        return 0;
    }
    if (t->Init == 4) {
        return W64RJ_K_NEEDS;
    }
    if (t->Dead || t->Taint || t->DeadAt != W64C_NONE) {
        return 0;
    }
    if (t->Init == 3) {
        return W64RJ_K_NEEDS | W64RJ_K_WRITES;
    }
    return t->Writes != 0 ? W64RJ_K_WRITES : 0;         /* (no pass: a fill makes its content) */
}

/* the other target texture k of draw i samples (its ORead bit set) */
static OFF *OffRead(A1 *a, ULONG i, ULONG k)
{
    const W64C_SNAP *s = k < 16 ? SnapOf(a, DrawAt(a, i)->Srv[1][k].Snap) : NULL;

    return s != NULL && ((a->ORead[i] >> k) & 1) ? OffOf(a, s->Id) : NULL;
}

static int Known(const W64C_SNAP *s)
{
    return s != NULL && s->Status != W64C_S_UNKNOWN && s->Data != NULL && s->Bytes != 0;
}

static void Want(A1 *a, ULONG s, ULONG Lo, ULONG Hi)
{
    const W64C_SNAP *p = SnapOf(a, s);
    NEED *n;

    if (!Known(p)) {
        return;
    }
    if (Hi > p->Bytes) {
        Hi = p->Bytes;
    }
    if (Lo >= Hi) {
        return;
    }
    n = &a->Need[s];
    if (n->Hi == 0) {
        n->Lo = Lo;
        n->Hi = Hi;
    } else {
        n->Lo = Lo < n->Lo ? Lo : n->Lo;
        n->Hi = Hi > n->Hi ? Hi : n->Hi;
    }
}

static ULONG IndexBytes(ULONG Format)
{
    return Format == 42 ? 4 : 2;                        /* DXGI_FORMAT_R32_UINT, else R16_UINT */
}

static int Indexed(const W64C_DRAW *d)
{
    return d->Kind == W64UMD_E_DRAW_INDEXED || d->Kind == W64UMD_E_DRAW_INDEXED_INSTANCED;
}

/* the vertices a draw reads: [*First, *Last]; 0: unknown (its index buffer is) */
static int VertexRange(const A1 *a, const W64C_DRAW *d, ULONG *First, ULONG *Last)
{
    const W64C_SNAP *ib;
    ULONG i, isz, lo = 0xFFFFFFFFu, hi = 0, v, At;

    if (d->A == 0) {
        return 0;
    }
    if (!Indexed(d)) {
        *First = d->B;
        *Last = d->B + d->A - 1;
        return 1;
    }
    ib = SnapOf(a, d->Ib);
    isz = IndexBytes(d->IbFormat);
    if (!Known(ib)) {
        return 0;
    }
    for (i = 0; i < d->A; i++) {
        At = d->IbOffset + (d->B + i) * isz;
        if (At + isz > ib->Bytes) {
            return 0;
        }
        v = isz == 4 ? *(const ULONG *)(ib->Data + At) : *(const USHORT *)(ib->Data + At);
        if ((isz == 2 && v == 0xFFFF) || (isz == 4 && v == 0xFFFFFFFFu)) {
            continue;                                   /* a strip's cut */
        }
        lo = v < lo ? v : lo;
        hi = v > hi ? v : hi;
    }
    if (lo > hi) {
        return 0;
    }
    *First = lo + d->C;
    *Last = hi + d->C;
    return 1;
}

/* the layout's elements with their offsets resolved (D3D11_APPEND_ALIGNED_ELEMENT: after the previous one of the slot) */
static ULONG Elements(const W64UMD_LAYOUT *L, ULONG Offset[W64UMD_MAX_ELEMENTS], ULONG Size[W64UMD_MAX_ELEMENTS])
{
    ULONG Next[16], i, n = L->Elements < W64UMD_MAX_ELEMENTS ? L->Elements : W64UMD_MAX_ELEMENTS;

    memset(Next, 0, sizeof(Next));
    for (i = 0; i < n; i++) {
        const W64UMD_ELEMENT *e = &L->E[i];
        ULONG Bytes = 0;
        (void)w64u_a1_attribute_format(e->Format, &Bytes);
        Offset[i] = e->Offset == 0xFFFF ? Next[e->Slot & 15] : e->Offset;
        Size[i] = Bytes;
        Next[e->Slot & 15] = Offset[i] + Bytes;
    }
    return n;
}

static int Intersect(LONG *x0, LONG *y0, LONG *x1, LONG *y1, LONG a0, LONG b0, LONG a1, LONG b1)
{
    *x0 = *x0 > a0 ? *x0 : a0;
    *y0 = *y0 > b0 ? *y0 : b0;
    *x1 = *x1 < a1 ? *x1 : a1;
    *y1 = *y1 < b1 ? *y1 : b1;
    return *x0 < *x1 && *y0 < *y1;
}

/* phase 1: whether a draw can be replayed (into the frame's target, or into other target t), its rectangle, and what
   content it needs (the textures that sample another target: ORead). Returns 0 or W64RJ_W_* */
static ULONG Plan(A1 *a, ULONG i, ULONG *Flags, const OFF *t)
{
    const W64U_CAPTURE *c = a->Cap;
    const W64C_DRAW *d = &c->Draw[i];
    W64RJ_A1DRAW *e = &a->Info.Draw[i];
    const W64UMD_LAYOUT *L;
    const PAIR *p;
    ULONG Off[W64UMD_MAX_ELEMENTS], Sz[W64UMD_MAX_ELEMENTS], n, k, First, Last, Read;
    LONG x0 = 0, y0 = 0, x1 = (LONG)(t != NULL ? t->W : a->W), y1 = (LONG)(t != NULL ? t->H : a->H);
    int HaveRange;

    a->ORead[i] = 0;
    if (d->Rtvs == 0 || (t == NULL && d->RtId != a->Rt) ||
        (t != NULL && (d->Rtvs != 1 || d->RtFormat != t->Format || d->RtW != t->W || d->RtH != t->H))) {
        return W64RJ_W_TARGET;
    }
    if (d->Depth != 0 && d->Depth <= c->NDepth &&
        (c->Depth[d->Depth - 1].DepthEnable || c->Depth[d->Depth - 1].StencilEnable)) {
        return W64RJ_W_DEPTH;
    }
    if (d->Raster != 0 && d->Raster <= c->NRaster && c->Raster[d->Raster - 1].Fill != 3) {
        return W64RJ_W_RASTER;
    }
    if (d->Topology != 4 && d->Topology != 5) {
        return W64RJ_W_TOPOLOGY;
    }
    if (d->Blend != 0 && d->Blend > c->NBlend) {
        return W64RJ_W_BLEND;
    }
    {
        UCHAR Tmp[16];
        if (w64u_a1_blend(d->Blend != 0 ? &c->Blend[d->Blend - 1] : NULL, d->BlendFactor, Tmp) != 0) {
            return W64RJ_W_BLEND;
        }
    }
    /* the rectangle: viewport, scissor (when on), target */
    if (d->Vps == 0) {
        return W64RJ_W_EMPTY;
    }
    if (!Intersect(&x0, &y0, &x1, &y1, (LONG)d->Vp[0].TopLeftX, (LONG)d->Vp[0].TopLeftY,
                   (LONG)(d->Vp[0].TopLeftX + d->Vp[0].Width + 0.999f),
                   (LONG)(d->Vp[0].TopLeftY + d->Vp[0].Height + 0.999f))) {
        return W64RJ_W_EMPTY;
    }
    if (d->Raster != 0 && d->Raster <= c->NRaster && c->Raster[d->Raster - 1].Scissor &&
        (d->Scs == 0 || !Intersect(&x0, &y0, &x1, &y1, d->Sc[0].left, d->Sc[0].top, d->Sc[0].right,
                                   d->Sc[0].bottom))) {
        return W64RJ_W_EMPTY;
    }
    e->X0 = (USHORT)x0;
    e->Y0 = (USHORT)y0;
    e->X1 = (USHORT)x1;
    e->Y1 = (USHORT)y1;
    a->DPair[i] = PairOf(a, d->Vs, d->Ps);
    if (a->DPair[i] == W64C_NONE) {
        return W64RJ_W_ROOM;
    }
    p = &a->Pair[a->DPair[i]];
    if (p->Status != 0) {
        return p->Status;
    }
    /* the vertices: the elements the shader reads, from the buffers they name */
    Read = p->V.info.attributes_read;
    L = d->Layout != 0 && d->Layout <= c->NLayout ? &c->Layout[d->Layout - 1] : NULL;
    if (Read != 0 && L == NULL) {
        return W64RJ_W_LAYOUT;
    }
    n = L != NULL ? Elements(L, Off, Sz) : 0;
    for (k = 0; k < 32; k++) {
        ULONG m, Found = 0;
        if (!(Read & (1u << k))) {
            continue;
        }
        for (m = 0; m < n; m++) {
            if (L->E[m].Register == k) {
                Found = 1;
                if (Sz[m] == 0 || (L->E[m].Class != 0 && L->E[m].StepRate != 1) || L->E[m].Slot >= 16) {
                    return W64RJ_W_LAYOUT;
                }
            }
        }
        if (!Found) {
            return W64RJ_W_LAYOUT;
        }
    }
    if (Indexed(d)) {
        const W64C_SNAP *ib = SnapOf(a, d->Ib);
        if (!Known(ib)) {
            *Flags |= W64RJ_D_MISSING;
        } else {
            Want(a, d->Ib, d->IbOffset + d->B * IndexBytes(d->IbFormat),
                 d->IbOffset + (d->B + d->A) * IndexBytes(d->IbFormat));
            if (ib->Status == W64C_S_ZEROED) {
                *Flags |= W64RJ_D_ZEROED;
            }
        }
    }
    HaveRange = VertexRange(a, d, &First, &Last);
    for (k = 0; k < n; k++) {
        const W64C_BUF *vb;
        const W64C_SNAP *s;
        if (!(Read & (1u << L->E[k].Register))) {
            continue;
        }
        vb = &d->Vb[L->E[k].Slot];
        s = SnapOf(a, vb->Snap);
        if (!Known(s)) {
            *Flags |= W64RJ_D_MISSING;
            continue;
        }
        if (s->Status == W64C_S_ZEROED) {
            *Flags |= W64RJ_D_ZEROED;
        }
        if (L->E[k].Class != 0) {
            Want(a, vb->Snap, vb->B, vb->B + (d->D != 0 ? d->D : 1) * vb->A + Off[k] + Sz[k]);
        } else if (HaveRange) {
            Want(a, vb->Snap, vb->B + First * vb->A + Off[k], vb->B + Last * vb->A + Off[k] + Sz[k]);
        } else {
            Want(a, vb->Snap, vb->B, s->Bytes);
        }
    }
    /* constant buffers (the bound range) */
    for (k = 0; k < 2; k++) {
        ULONG Used = k == 0 ? p->V.info.ubos_used : p->F.info.ubos_used, b;
        for (b = 0; b < 14; b++) {
            const W64C_BUF *cb = &d->Cb[k][b];
            const W64C_SNAP *s;
            if (!(Used & (1u << b))) {
                continue;
            }
            s = SnapOf(a, cb->Snap);
            if (!Known(s)) {
                *Flags |= W64RJ_D_MISSING;
                continue;
            }
            if (s->Status == W64C_S_ZEROED) {
                *Flags |= W64RJ_D_ZEROED;
            }
            Want(a, cb->Snap, cb->A * 16, cb->A * 16 + (cb->B != 0 ? cb->B : 4096) * 16);
        }
    }
    /* textures (whole: they are drawn from anywhere) */
    for (k = 0; k < 64; k++) {
        const W64C_VIEW *v;
        const W64C_SNAP *s;
        const OFF *o;
        ULONG Bytes;
        if (!(p->F.info.textures_used[k / 64] & (1ull << (k % 64)))) {
            continue;
        }
        if (k >= 16) {
            return W64RJ_W_STAGE;
        }
        v = &d->Srv[1][k];
        s = SnapOf(a, v->Snap);
        if (s != NULL && s->Status == W64C_S_BASE) {
            if (!a->Preload || w64u_a1_texture_format(v->Format, &Bytes) == 0 || Bytes != 4 ||
                s->W != a->W || s->H != a->H) {
                return W64RJ_W_STAGE;
            }
            continue;
        }
        if (s != NULL && s->Status == W64C_S_UNKNOWN && (o = OffOf(a, s->Id)) != NULL) {
            /* another target the frame drew: its buffer while it holds all the frame had drawn into it, else a
               pattern */
            if (o != t && o->Init != 0 && !o->Dead && OffView(o, v->Format)) {
                a->ORead[i] |= (USHORT)(1u << k);
            } else {
                *Flags |= W64RJ_D_PATTERN;
                a->Info.PatternWhy |= o == t ? W64RJ_PW_SELF : o->Init == 0 ? W64RJ_PW_OFF_INIT : W64RJ_PW_OFF_DEAD;
            }
            continue;
        }
        if (s != NULL && s->Status == W64C_S_SURFACE) {
            /* another process's surface: the miniport reads it (A2), else a pattern */
            if (SurfTexFormat(s, v->Format, &Bytes) == 0 || Bytes != 4) {
                *Flags |= W64RJ_D_PATTERN;
                a->Info.PatternWhy |= W64RJ_PW_SURF_FORMAT;
            } else if (SurfOf(a, s) >= 0) {
                *Flags |= W64RJ_D_SURFACE;
            } else {
                *Flags |= W64RJ_D_PATTERN;
                a->Info.PatternWhy |= SurfFull(a, s) ? W64RJ_PW_SURFS : W64RJ_PW_SURF;
            }
            continue;
        }
        if (!Known(s) || s->Dim != 3 || w64u_a1_texture_format(v->Format, &Bytes) == 0 ||
            Bytes * s->W != s->Pitch || s->Pitch * s->H != s->Bytes) {
            *Flags |= W64RJ_D_PATTERN;
            a->Info.PatternWhy |= s == NULL ? W64RJ_PW_NOSNAP : !Known(s) ? W64RJ_PW_UNKNOWN : W64RJ_PW_SHAPE;
            continue;
        }
        Want(a, v->Snap, 0, s->Bytes);
    }
    for (k = 0; k < 16; k++) {
        if ((p->F.info.samplers_used & (1u << k)) && d->Smp[1][k] != 0 && d->Smp[1][k] <= c->NSampler &&
            (c->Sampler[d->Smp[1][k] - 1].Filter & 0x40)) {
            *Flags |= W64RJ_D_APPROX;
        }
    }
    return 0;
}

/* phase 2: the content placed in S, in the order of the snapshots (the first ones the frame read first) */
/* where each snapshot's content goes in S (its bytes go into the job straight from the snapshot: SnapRecords) */
static void Place(A1 *a)
{
    ULONG s, Bytes, At;

    for (s = 0; s < a->Cap->Snaps; s++) {
        NEED *n = &a->Need[s];
        const W64C_SNAP *p = SnapOf(a, s);
        if (n->Hi == 0) {
            continue;
        }
        if (p->Dim == 3) {
            /* a texture: rows 64-byte aligned, the base 256 */
            n->Pitch = (p->Pitch + 63) & ~63u;
            Bytes = n->Pitch * p->H;
            if (a->S.At + Bytes + 256 > A1_S_DATA + A1_S_DATA_MOST) {
                continue;                                   /* no room: a pattern stands in */
            }
            At = Take(&a->S, Bytes, 256);
            n->At = At;
            n->Lo = 0;
        } else {
            /* a buffer: [Lo, Hi), placed where its address keeps Lo's alignment (mod 256) */
            Bytes = n->Hi - n->Lo;
            if (a->S.At + Bytes + 512 > A1_S_DATA + A1_S_DATA_MOST) {
                continue;
            }
            At = Take(&a->S, Bytes + 256, 256) + (n->Lo & 255);
            n->At = At;
        }
    }
}

/* the placed snapshots' content, a data record each, straight from the snapshots (textures: rows at the S pitch,
   the rest of each row zeroed), each with its CRC: a kept buffer that still holds it is left as it is */
static void SnapRecords(A1 *a)
{
    ULONG s, y, Bytes;

    for (s = 0; s < a->Cap->Snaps; s++) {
        const NEED *n = &a->Need[s];
        const W64C_SNAP *p = SnapOf(a, s);
        W64RJ_RECORD *R;
        UCHAR *Dst;

        if (n->At == 0) {
            continue;
        }
        Bytes = p->Dim == 3 ? n->Pitch * p->H : n->Hi - n->Lo;
        R = RjbRecordEx(&a->B, W64RJ_R_DATA, a->Sb, n->At, Bytes, Bytes, 0);
        if (R == NULL) {
            return;
        }
        Dst = (UCHAR *)(R + 1);
        if (p->Dim == 3) {
            for (y = 0; y < p->H; y++) {
                memcpy(Dst + (size_t)y * n->Pitch, p->Data + (size_t)y * p->Pitch, p->Pitch);
                memset(Dst + (size_t)y * n->Pitch + p->Pitch, 0, n->Pitch - p->Pitch);
            }
        } else {
            memcpy(Dst, p->Data + n->Lo, Bytes);
        }
        R->A = w64rj_crc32(0, Dst, Bytes);
        R->E = W64RJ_DATA_SAME;
    }
}

/* the S address of byte Off of snapshot s, if placed and covering [Off, Off + Bytes): 1 */
static int Where(const A1 *a, ULONG s, ULONG Off, ULONG Bytes, ULONG *At)
{
    const NEED *n = s < W64C_SNAPS ? &a->Need[s] : NULL;

    if (n == NULL || n->At == 0 || Off < n->Lo || Off + Bytes > n->Hi || Off + Bytes < Off) {
        return 0;
    }
    *At = n->At + (Off - n->Lo);
    return 1;
}

/* a BUFFER descriptor at D + Off: S + At (or the zeroed area: Zero), Size bytes */
static void BufferDesc(A1 *a, ULONG Off, int Known_, ULONG64 At, ULONG Size)
{
    pan_cast_and_pack(a->D.P + Off, BUFFER, cfg) {
        cfg.size = Known_ ? Size : A1_S_ZEROES_BYTES;
    }
    RjbAddress(&a->B, a->Db, Off + 8, a->Sb, Known_ ? At : A1_S_ZEROES);
}

/* a resource table entry: Count descriptors of 32 bytes at D + At */
static void Table(A1 *a, ULONG Srt, ULONG Index, ULONG At, ULONG Count)
{
    if (Count == 0) {
        return;
    }
    pan_cast_and_pack(a->D.P + Srt + 16 * Index, RESOURCE, cfg) {
        cfg.size = Count * 32;
    }
    RjbReloc(&a->B, a->Db, Srt + 16 * Index, a->Db, 0, 56, 0, At);
}

static ULONG Highest(ULONG64 Mask)
{
    ULONG n = 0;

    while (Mask != 0) {
        n++;
        Mask >>= 1;
    }
    return n;
}

static enum mali_flush_to_zero_mode Ftz(const struct w64gpucc_info *i)
{
    return i->ftz_fp32 ? (i->ftz_fp16 ? MALI_FLUSH_TO_ZERO_MODE_ALWAYS : MALI_FLUSH_TO_ZERO_MODE_DX11)
                       : MALI_FLUSH_TO_ZERO_MODE_PRESERVE_SUBNORMALS;
}

/* the FAU words of a stage: the driver's (vertex: viewport, bases), the compiler's constants, constant buffer words */
static ULONG Fau(A1 *a, const W64C_DRAW *d, ULONG Stage, const struct w64gpucc_info *i, const ULONG *Sys,
                 ULONG *Flags)
{
    ULONG Words = i->fau_count > i->fau_reserved ? i->fau_count : i->fau_reserved, At, w, *W;

    if (Words < 2) {
        Words = 2;
    }
    At = Take(&a->D, Words * 4, 64);
    W = (ULONG *)(a->D.P + At);
    for (w = 0; w < i->fau_reserved && w < Words && Sys != NULL; w++) {
        W[w] = Sys[w];
    }
    for (w = i->fau_reserved; w < i->fau_count && w < 128; w++) {
        if (i->fau[w].is_const) {
            W[w] = i->fau[w].value;
        } else {
            /* a constant buffer word: UBO ubo (cbN), byte offset; a pixel shader's words 0-3 are cb1's first
               vector whether it reads cb1 or not (the compiler keeps them for blend constants): zeroes then */
            ULONG Ubo = i->fau[w].ubo;
            const W64C_BUF *cb = Ubo < 14 ? &d->Cb[Stage][Ubo] : NULL;
            const W64C_SNAP *s = cb != NULL ? SnapOf(a, cb->Snap) : NULL;
            ULONG Off = cb != NULL ? cb->A * 16 + i->fau[w].offset : 0;
            if (Known(s) && Off + 4 <= s->Bytes) {
                memcpy(&W[w], s->Data + Off, 4);
            } else {
                W[w] = 0;
                if (Ubo >= 14 || (i->ubos_used & (1u << Ubo))) {
                    *Flags |= W64RJ_D_MISSING;
                }
            }
        }
    }
    return At;
}

/* phase 3: a draw's descriptors (both passes) and its stream words for pass P into c */
typedef struct DRAWOUT {
    ULONG   Vsrt, Fsrt[2], VsFau, FsFau, VsWords, FsWords, SpdPos, SpdVar, SpdFrag, Blend;
    ULONG   IbAt, IbKnown;
} DRAWOUT;

static void Emit(A1 *a, ULONG i, ULONG *Flags, DRAWOUT *o)
{
    const W64U_CAPTURE *c = a->Cap;
    const W64C_DRAW *d = DrawAt(a, i);
    const PAIR *p = &a->Pair[a->DPair[i]];
    const W64UMD_LAYOUT *L = d->Layout != 0 && d->Layout <= c->NLayout ? &c->Layout[d->Layout - 1] : NULL;
    ULONG Off[W64UMD_MAX_ELEMENTS], Sz[W64UMD_MAX_ELEMENTS], n = L != NULL ? Elements(L, Off, Sz) : 0;
    ULONG Sys[8], k, Na, Nb, Nu, Ns, Nt, Attr, AttrBuf, Ubo, Smp, Tex[2], Plane[2], At, Pass;
    float Vx = d->Vp[0].TopLeftX, Vy = d->Vp[0].TopLeftY, Vw = d->Vp[0].Width, Vh = d->Vp[0].Height;
    int Approx;

    memset(o, 0, sizeof(*o));
    /* the vertex stage */
    Sys[0] = Fui(Vw / 2);
    Sys[1] = Fui(-Vh / 2);
    Sys[2] = Fui(d->Vp[0].MaxDepth - d->Vp[0].MinDepth);
    Sys[3] = Fui(Vx + Vw / 2);
    Sys[4] = Fui(Vy + Vh / 2);
    Sys[5] = Fui(d->Vp[0].MinDepth);
    Sys[6] = Indexed(d) ? d->C : d->B;
    Sys[7] = 0;
    o->VsFau = Fau(a, d, 0, &p->V.info, Sys, Flags);
    o->VsWords = p->V.info.fau_count > 8 ? p->V.info.fau_count : 8;
    o->FsFau = Fau(a, d, 1, &p->F.info, NULL, Flags);
    o->FsWords = p->F.info.fau_count > 2 ? p->F.info.fau_count : 2;

    o->Vsrt = Take(&a->D, A1_TABLES * 16, 64);
    o->Fsrt[0] = Take(&a->D, A1_TABLES * 16, 64);
    o->Fsrt[1] = Take(&a->D, A1_TABLES * 16, 64);
    /* attributes: one per vN the shader reads (index = register), its buffer the element's slot */
    Na = Highest(p->V.info.attributes_read);
    Nb = 0;
    for (k = 0; k < n; k++) {
        if ((p->V.info.attributes_read >> L->E[k].Register) & 1) {
            Nb = L->E[k].Slot + 1u > Nb ? L->E[k].Slot + 1u : Nb;
        }
    }
    Attr = Take(&a->D, (Na ? Na : 1) * 32, 64);
    AttrBuf = Take(&a->D, (Nb ? Nb : 1) * 32, 64);
    for (k = 0; k < n; k++) {
        const W64UMD_ELEMENT *e = &L->E[k];
        ULONG Bytes, Fmt = w64u_a1_attribute_format(e->Format, &Bytes);
        if (!((p->V.info.attributes_read >> e->Register) & 1)) {
            continue;
        }
        pan_cast_and_pack(a->D.P + Attr + 32 * e->Register, ATTRIBUTE, cfg) {
            cfg.table = W64GPUCC_TABLE_ATTRIBUTE_BUFFER;
            cfg.format = Fmt;
            cfg.offset = Off[k];
            cfg.buffer_index = e->Slot;
            cfg.stride = d->Vb[e->Slot].A;
            if (e->Class == 0) {
                cfg.attribute_type = MALI_ATTRIBUTE_TYPE_1D;
                cfg.frequency = MALI_ATTRIBUTE_FREQUENCY_VERTEX;
                cfg.offset_enable = true;
            } else {
                cfg.attribute_type = MALI_ATTRIBUTE_TYPE_1D_POT_DIVISOR;
                cfg.frequency = MALI_ATTRIBUTE_FREQUENCY_INSTANCE;
                cfg.divisor_r = 0;
            }
        }
    }
    for (k = 0; k < Nb; k++) {
        const W64C_BUF *vb = &d->Vb[k];
        const W64C_SNAP *s = SnapOf(a, vb->Snap);
        const NEED *ne = vb->Snap < W64C_SNAPS ? &a->Need[vb->Snap] : NULL;
        int Ok = Known(s) && ne != NULL && ne->At != 0 && vb->B <= s->Bytes;
        a->Unplaced += Known(s) && ne != NULL && ne->Hi != 0 && ne->At == 0;
        /* the buffer's address is that of its byte vb->B (the bound offset); only [Lo, Hi) of it is there (the
           address may lie before S: two's complement) */
        BufferDesc(a, AttrBuf + 32 * k, Ok, Ok ? (ULONG64)((int64_t)ne->At - (int64_t)ne->Lo + vb->B) : 0,
                   Ok ? s->Bytes - vb->B : 0);
    }
    Table(a, o->Vsrt, W64GPUCC_TABLE_ATTRIBUTE, Attr, Na);
    Table(a, o->Vsrt, W64GPUCC_TABLE_ATTRIBUTE_BUFFER, AttrBuf, Nb);
    /* constant buffers of both stages */
    for (Pass = 0; Pass < 2; Pass++) {
        ULONG Used = Pass == 0 ? p->V.info.ubos_used : p->F.info.ubos_used;
        Nu = Highest(Used);
        if (Nu == 0) {
            continue;
        }
        Ubo = Take(&a->D, Nu * 32, 64);
        for (k = 0; k < Nu; k++) {
            const W64C_BUF *cb = &d->Cb[Pass][k];
            const W64C_SNAP *s = SnapOf(a, cb->Snap);
            ULONG Lo = cb->A * 16, Size = (cb->B != 0 ? cb->B : 4096) * 16;
            int Ok = Known(s) && Lo < s->Bytes && Where(a, cb->Snap, Lo, 1, &At);
            a->Unplaced += Known(s) && Lo < s->Bytes && !Ok;
            if (Ok && Size > s->Bytes - Lo) {
                Size = s->Bytes - Lo;
            }
            BufferDesc(a, Ubo + 32 * k, Ok, At, Size);
        }
        if (Pass == 0) {
            Table(a, o->Vsrt, W64GPUCC_TABLE_UBO, Ubo, Nu);
        } else {
            Table(a, o->Fsrt[0], W64GPUCC_TABLE_UBO, Ubo, Nu);
            Table(a, o->Fsrt[1], W64GPUCC_TABLE_UBO, Ubo, Nu);
        }
    }
    /* samplers (at least one: a texel fetch needs one at index 0) */
    Ns = Highest(p->F.info.samplers_used);
    Ns = Ns ? Ns : 1;
    Smp = Take(&a->D, Ns * 32, 64);
    for (k = 0; k < Ns; k++) {
        USHORT Cls = k < 16 ? d->Smp[1][k] : 0;
        w64u_a1_sampler(Cls != 0 && Cls <= c->NSampler ? &c->Sampler[Cls - 1] : NULL, a->D.P + Smp + 32 * k,
                        &Approx);
    }
    Table(a, o->Fsrt[0], W64GPUCC_TABLE_SAMPLER, Smp, Ns);
    Table(a, o->Fsrt[1], W64GPUCC_TABLE_SAMPLER, Smp, Ns);
    /* textures: the snapshot's content, else the pass's pattern */
    Nt = Highest(p->F.info.textures_used[0]);
    if (Nt != 0) {
        for (Pass = 0; Pass < 2; Pass++) {
            Tex[Pass] = Take(&a->D, Nt * 32, 64);
            Plane[Pass] = Take(&a->D, Nt * 32, 64);
        }
        for (k = 0; k < Nt; k++) {
            const W64C_VIEW *v = &d->Srv[1][k];
            const W64C_SNAP *s = SnapOf(a, v->Snap);
            ULONG Bytes = 0, Fmt = s != NULL ? SurfTexFormat(s, v->Format, &Bytes) : 0, Tw, Th, Pitch, Clump;
            int Real = Known(s) && Fmt != 0 && s->Dim == 3 && Where(a, v->Snap, 0, 1, &At);
            int Sf = Fmt != 0 && Bytes == 4 ? SurfOf(a, s) : -1;
            const OFF *Ot = OffRead(a, i, k);
            /* another target: its pass's buffer, unless it has none or a draw into it before this one fell out */
            int Ob = Ot != NULL && Ot->Ok && (i >= A1_PRE || i < Ot->DeadAt) && Fmt != 0 && Bytes == 4;
            ULONG Target = a->Sb;
            if (!((p->F.info.textures_used[0] >> k) & 1)) {
                continue;
            }
            for (Pass = 0; Pass < 2; Pass++) {
                Target = a->Sb;
                if (Ob) {
                    Tw = Ot->W;
                    Th = Ot->H;
                    Pitch = Ot->Stride;
                    Target = Ot->Buf[Pass];
                    At = 0;
                } else if (s != NULL && s->Status == W64C_S_BASE && Fmt != 0) {
                    Tw = a->W;                          /* the base buffer, as the target */
                    Th = a->H;
                    Pitch = W64RJ_BASE_STRIDE(a->W);    /* (in place: the target's rows are of that too) */
                    Target = a->InPlace ? a->T1 : a->Bb;
                    At = 0;
                } else if (Sf >= 0) {
                    Tw = a->Surf[Sf].W;
                    Th = a->Surf[Sf].H;
                    Pitch = a->Surf[Sf].Pitch;
                    Target = a->Surf[Sf].Buf[Pass];
                    At = 0;
                } else if (Real) {
                    Tw = s->W;
                    Th = s->H;
                    Pitch = a->Need[v->Snap].Pitch;
                } else {
                    Tw = Th = A1_PAT;
                    Pitch = A1_PAT * 4;
                    Fmt = FMT(MALI_RGBA8_UNORM, MALI_RGB_COMPONENT_ORDER_BGRA, 0);
                    Bytes = 4;
                    At = Pass == 0 ? A1_S_PAT1 : A1_S_PAT2;
                }
                Clump = Bytes == 1 ? MALI_CLUMP_FORMAT_RAW8 : Bytes == 2 ? MALI_CLUMP_FORMAT_RAW16 :
                        Bytes == 8 ? MALI_CLUMP_FORMAT_RAW64 : Bytes == 16 ? MALI_CLUMP_FORMAT_RAW128 :
                        MALI_CLUMP_FORMAT_RAW32;
                pan_cast_and_pack(a->D.P + Tex[Pass] + 32 * k, TEXTURE, cfg) {
                    cfg.dimension = MALI_TEXTURE_DIMENSION_2D;
                    cfg.format = Fmt;
                    cfg.width = Tw;
                    cfg.height = Th;
                    cfg.swizzle = 0 | 1 << 3 | 2 << 6 | 3 << 9;
                    cfg.levels = 1;
                }
                RjbAddress(&a->B, a->Db, Tex[Pass] + 32 * k + 16, a->Db, Plane[Pass] + 32 * k);
                pan_cast_and_pack(a->D.P + Plane[Pass] + 32 * k, GENERIC_PLANE, cfg) {
                    cfg.clump_ordering = MALI_CLUMP_ORDERING_LINEAR;
                    cfg.clump_format = (enum mali_clump_format)Clump;
                    cfg.size = Pitch * Th;
                    cfg.row_stride = Pitch;
                    cfg.slice_stride = Pitch * Th;
                    cfg.width = Tw;
                    cfg.height = Th;
                }
                RjbAddress(&a->B, a->Db, Plane[Pass] + 32 * k + 8, Target, At);
            }
            if (!Real && Sf < 0 && !Ob) {
                a->Patterns++;
                if ((a->ORead[i] >> k) & 1) {
                    *Flags |= W64RJ_D_PATTERN;
                    a->Info.PatternWhy |= Ot != NULL && Ot->Ok && i >= Ot->DeadAt ? W64RJ_PW_OFF_LOST :
                                          W64RJ_PW_OFF_ROOM;
                } else if (s != NULL && a->Need[v->Snap].Hi != 0 && a->Need[v->Snap].At == 0) {
                    a->Info.PatternWhy |= W64RJ_PW_S_FULL;     /* (wanted, not placed: Place) */
                    a->Unplaced++;
                }
            }
        }
        Table(a, o->Fsrt[0], W64GPUCC_TABLE_TEXTURE, Tex[0], Nt);
        Table(a, o->Fsrt[1], W64GPUCC_TABLE_TEXTURE, Tex[1], Nt);
    }
    /* the shader programs */
    o->SpdPos = Take(&a->D, 32, 64);
    pan_cast_and_pack(a->D.P + o->SpdPos, SHADER_PROGRAM, cfg) {
        cfg.stage = MALI_SHADER_STAGE_VERTEX;
        cfg.vertex_warp_limit = MALI_WARP_LIMIT_HALF;
        cfg.register_allocation = p->V.info.work_reg_count <= 32 ? MALI_SHADER_REGISTER_ALLOCATION_32_PER_THREAD
                                                                  : MALI_SHADER_REGISTER_ALLOCATION_64_PER_THREAD;
        cfg.preload.r48_r63 = (uint32_t)(p->V.info.preload >> 48);
        cfg.flush_to_zero_mode = Ftz(&p->V.info);
    }
    RjbAddress(&a->B, a->Db, o->SpdPos + 8, a->Xb, p->XV);
    if (p->V.info.vs_secondary_enable) {
        o->SpdVar = Take(&a->D, 32, 64);
        pan_cast_and_pack(a->D.P + o->SpdVar, SHADER_PROGRAM, cfg) {
            cfg.stage = MALI_SHADER_STAGE_VERTEX;
            cfg.vertex_warp_limit = MALI_WARP_LIMIT_FULL;
            cfg.register_allocation = p->V.info.vs_secondary_work_reg_count <= 32 ?
                                      MALI_SHADER_REGISTER_ALLOCATION_32_PER_THREAD :
                                      MALI_SHADER_REGISTER_ALLOCATION_64_PER_THREAD;
            cfg.preload.r48_r63 = (uint32_t)(p->V.info.vs_secondary_preload >> 48);
            cfg.flush_to_zero_mode = Ftz(&p->V.info);
        }
        RjbAddress(&a->B, a->Db, o->SpdVar + 8, a->Xb, p->XV + p->V.info.vs_secondary_offset);
    }
    o->SpdFrag = Take(&a->D, 32, 64);
    pan_cast_and_pack(a->D.P + o->SpdFrag, SHADER_PROGRAM, cfg) {
        cfg.stage = MALI_SHADER_STAGE_FRAGMENT;
        cfg.register_allocation = p->F.info.work_reg_count <= 32 ? MALI_SHADER_REGISTER_ALLOCATION_32_PER_THREAD
                                                                  : MALI_SHADER_REGISTER_ALLOCATION_64_PER_THREAD;
        cfg.preload.r48_r63 = (uint32_t)(p->F.info.preload >> 48);
        cfg.flush_to_zero_mode = Ftz(&p->F.info);
    }
    RjbAddress(&a->B, a->Db, o->SpdFrag + 8, a->Xb, p->XF);
    /* blend */
    o->Blend = Take(&a->D, 16, 64);
    (void)w64u_a1_blend(d->Blend != 0 ? &c->Blend[d->Blend - 1] : NULL, d->BlendFactor, a->D.P + o->Blend);
    /* the index buffer: the first index drawn */
    if (Indexed(d)) {
        ULONG isz = IndexBytes(d->IbFormat);
        o->IbKnown = Where(a, d->Ib, d->IbOffset + d->B * isz, d->A * isz, &o->IbAt);
        if (!o->IbKnown) {
            *Flags |= W64RJ_D_MISSING;
        }
    }
}

/* a draw's stream for pass Pass: the registers RUN_IDVS reads */
static void Stream(A1 *a, CS *c, ULONG i, ULONG Pass, const DRAWOUT *o, ULONG Tiler, ULONG Zsd, ULONG Tls)
{
    const W64U_CAPTURE *cap = a->Cap;
    const W64C_DRAW *d = DrawAt(a, i);
    const PAIR *p = &a->Pair[a->DPair[i]];
    const W64RJ_A1DRAW *e = i < A1_PRE ? &a->Info.Draw[i] : &a->PreRect[i - A1_PRE];
    const W64UMD_RASTER *r = d->Raster != 0 && d->Raster <= cap->NRaster ? &cap->Raster[d->Raster - 1] : NULL;
    ULONG Flags, Dcd0, isz = IndexBytes(d->IbFormat);

    CsAddr(c, 0, a->Db, o->Vsrt | A1_TABLES);
    CsAddr(c, 4, a->Db, o->Fsrt[Pass] | A1_TABLES);
    CsAddr(c, 8, a->Db, o->VsFau);
    CsAddrHigh(c, 9, a->Db, o->VsFau, ((o->VsWords + 1) / 2) << 24);
    CsAddr(c, 12, a->Db, o->FsFau);
    CsAddrHigh(c, 13, a->Db, o->FsFau, ((o->FsWords + 1) / 2) << 24);
    CsAddr(c, 16, a->Db, o->SpdPos);
    if (o->SpdVar != 0) {
        CsAddr(c, 18, a->Db, o->SpdVar);
    } else {
        Cs(c, CS_MOVE48(18, 0));
    }
    CsAddr(c, 20, a->Db, o->SpdFrag);
    CsAddr(c, 24, a->Db, Tls);
    Cs(c, CS_MOVE32(32, 0));
    Cs(c, CS_MOVE32(33, d->A));
    Cs(c, CS_MOVE32(34, d->Kind == W64UMD_E_DRAW_INDEXED_INSTANCED || d->Kind == W64UMD_E_DRAW_INSTANCED ?
                        (d->D != 0 ? d->D : 1) : 1));
    Cs(c, CS_MOVE32(35, 0));
    Cs(c, CS_MOVE32(36, Indexed(d) ? d->C : d->B));
    Cs(c, CS_MOVE32(37, 0));
    Cs(c, CS_MOVE32(38, 0x03001000));
    Cs(c, CS_MOVE32(39, Indexed(d) ? d->A * isz : 0));
    CsAddr(c, 40, a->Db, Tiler);
    Cs(c, CS_MOVE32(42, (ULONG)e->X0 | (ULONG)e->Y0 << 16));
    Cs(c, CS_MOVE32(43, (ULONG)(e->X1 - 1) | (ULONG)(e->Y1 - 1) << 16));
    Cs(c, CS_MOVE32(44, Fui(d->Vp[0].MinDepth)));
    Cs(c, CS_MOVE32(45, Fui(d->Vp[0].MaxDepth)));
    Cs(c, CS_MOVE48(46, 0));
    Cs(c, CS_MOVE32(48, p->V.info.varying_bytes));
    CsAddr(c, 50, a->Db, o->Blend | 1);
    CsAddr(c, 52, a->Db, Zsd);
    if (Indexed(d) && o->IbKnown) {
        CsAddr(c, 54, a->Sb, o->IbAt);
    } else if (Indexed(d)) {
        CsAddr(c, 54, a->Sb, A1_S_ZEROES);
    } else {
        Cs(c, CS_MOVE48(54, 0));
    }
    Flags = (d->Topology == 5 ? MALI_DRAW_MODE_TRIANGLE_STRIP : MALI_DRAW_MODE_TRIANGLES) |
            (p->V.info.vs_needs_extended_fifo ? 2u : 1u) << 22 |
            (Indexed(d) ? (isz == 4 ? MALI_INDEX_TYPE_UINT32 : MALI_INDEX_TYPE_UINT16) << 8 : 0) |
            (Indexed(d) && d->Topology == 5 ? 1u << 19 : 0) | (o->SpdVar != 0 ? 1u << 18 : 0);
    Cs(c, CS_MOVE32(56, Flags));
    Dcd0 = 1u << 23 | 1u << 26;
    if (r != NULL && r->FrontCCW) {
        Dcd0 |= 1u << 16;               /* the front face's winding, as D3D names it */
    }
    if ((a->Preload && i == 0) || i >= A1_PRE) {
        /* the preload covers the target whichever way its triangle winds: nothing culled */
    } else if (r == NULL || r->Cull == 3) {
        Dcd0 |= 1u << 18;               /* the default state culls the back */
    } else if (r->Cull == 2) {
        Dcd0 |= 1u << 17;
    }
    Cs(c, CS_MOVE32(57, Dcd0));
    Cs(c, CS_MOVE32(58, 0x0001ffff));
    Cs(c, CS_MOVE32(60, 0x3f800000));
    Cs(c, CS_MOVE32(61, 0));
    Cs(c, CS_MOVE32(62, 0));
    Cs(c, CS_MOVE32(63, 0));
    Cs(c, 6ULL << 56 | 1ULL << 33 | 1ULL << 38);            /* RUN_IDVS */
    Cs(c, CS_WAIT_ALL);
}

/* the caches: L2 and LSC cleaned, the others invalidated (the job's start; after another target's pass, so the draws
   that sample it read what its fragment job wrote) */
static void CsFlush(CS *c)
{
    Cs(c, CS_MOVE32(74, 0));
    Cs(c, 36ULL << 56 | 74ULL << 40 | 2ULL << 8 | 1ULL << 4 | 1);
    Cs(c, CS_WAIT_ALL);
}

/* one pass of the stream: pass Pa's draws into target Which (0 the frame's, k + 1 other target k) in their order,
   tiled into Tiler, then the fragment job of the W x H framebuffer Fbd, and the pass's chunks given back */
static void StreamPass(A1 *a, CS *c, ULONG Which, ULONG Pa, const DRAWOUT *Do, ULONG Tiler, ULONG Fbd, ULONG W,
                       ULONG H, ULONG Zsd, ULONG Tls)
{
    const W64RJ_A1DRAW *Box = NULL;                         /* what the fragment job runs (NULL: all of it) */
    ULONG i;

    Cs(c, 49ULL << 56);                                     /* HEAP_OPERATION vertex/tiler started */
    if (Which == 0 && a->InPlace && a->Preload) {
        Box = &a->Info.Draw[0];
    } else if (Which != 0 && a->Off[Which - 1].Init == 3) {
        Box = &a->PreRect[Which - 1];                       /* (a kept target: its earlier content first) */
        Stream(a, c, A1_PRE + Which - 1, Pa, &Do[A1_PRE + Which - 1], Tiler, Zsd, Tls);
    }
    for (i = 0; i < a->Info.Draws; i++) {
        if ((a->Info.Draw[i].Flags & W64RJ_D_DRAWN) && a->DOff[i] == Which) {
            Stream(a, c, i, Pa, &Do[i], Tiler, Zsd, Tls);
        }
    }
    Cs(c, 9ULL << 56);                                      /* FINISH_TILING */
    Cs(c, CS_WAIT_ALL);
    Cs(c, 49ULL << 56 | 1ULL << 32);                        /* HEAP_OPERATION vertex/tiler completed */
    Cs(c, CS_WAIT_ALL);
    CsAddr(c, 40, a->Db, Fbd | 1);
    if (Box != NULL) {
        /* (the fragment job runs the box's tiles only: the others stay as they are in the target) */
        Cs(c, CS_MOVE32(42, (ULONG)Box->X0 | (ULONG)Box->Y0 << 16));
        Cs(c, CS_MOVE32(43, (ULONG)(Box->X1 - 1) | (ULONG)(Box->Y1 - 1) << 16));
    } else {
        Cs(c, CS_MOVE32(42, 0));
        Cs(c, CS_MOVE32(43, (W - 1) | (H - 1) << 16));
    }
    Cs(c, CS_MOVE48(44, 0));
    Cs(c, CS_MOVE32(46, 0));
    Cs(c, 7ULL << 56);                                      /* RUN_FRAGMENT */
    Cs(c, CS_WAIT_ALL);
    CsAddr(c, 74, a->Db, Tiler);                            /* the pass's chunks given back */
    Cs(c, 20ULL << 56 | 70ULL << 48 | 74ULL << 40 | 0xfULL << 16 | 40);
    Cs(c, CS_WAIT_ALL);
    Cs(c, 11ULL << 56 | 70ULL << 40 | 72ULL << 32 | 1);    /* FINISH_FRAGMENT */
    Cs(c, CS_WAIT_ALL);
}

/* the box around the draws from event From on into target Which (as StreamPass), W x H, into e. To 32 pixels: the
   fragment job writes blocks of 2 x 2 tiles (w11-176: a box to 16 left a ring of the clear colour) */
static void DrawsBox(const A1 *a, ULONG Which, ULONG From, ULONG W, ULONG H, W64RJ_A1DRAW *e)
{
    ULONG x0 = W, y0 = H, x1 = 0, y1 = 0, i;

    for (i = From; i < a->Info.Draws; i++) {
        const W64RJ_A1DRAW *d = &a->Info.Draw[i];

        if ((d->Flags & W64RJ_D_DRAWN) && a->DOff[i] == Which && d->X1 > d->X0 && d->Y1 > d->Y0) {
            x0 = d->X0 < x0 ? d->X0 : x0;
            y0 = d->Y0 < y0 ? d->Y0 : y0;
            x1 = d->X1 > x1 ? d->X1 : x1;
            y1 = d->Y1 > y1 ? d->Y1 : y1;
        }
    }
    if (x1 <= x0 || y1 <= y0) {
        x0 = y0 = 0;
        x1 = y1 = 32;
    }
    x1 = (x1 + 31) & ~31u;
    y1 = (y1 + 31) & ~31u;
    e->X0 = (USHORT)(x0 & ~31u);
    e->Y0 = (USHORT)(y0 & ~31u);
    e->X1 = (USHORT)(x1 > W ? W : x1);
    e->Y1 = (USHORT)(y1 > H ? H : y1);
}

/* draw d := the preload of a W x H target of DXGI format Format from texture Snap (its two shaders Vs, Ps) */
static void PreloadDraw(W64C_DRAW *d, ULONG Vs, ULONG Ps, ULONG Snap, ULONG Id, ULONG Format, ULONG W, ULONG H)
{
    ULONG i;

    memset(d, 0, sizeof(*d));
    d->Kind = W64UMD_E_DRAW;
    d->Topology = 4;                                        /* triangle list */
    d->A = 3;
    d->Vs = (USHORT)Vs;
    d->Ps = (USHORT)Ps;
    d->SampleMask = 0xFFFFFFFFu;
    d->Ib = W64C_NONE;
    for (i = 0; i < 16; i++) {
        d->Vb[i].Snap = W64C_NONE;
        d->Srv[0][i].Snap = W64C_NONE;
        d->Srv[1][i].Snap = W64C_NONE;
    }
    for (i = 0; i < 14; i++) {
        d->Cb[0][i].Snap = W64C_NONE;
        d->Cb[1][i].Snap = W64C_NONE;
    }
    d->Srv[1][0].Snap = Snap;
    d->Srv[1][0].Format = (USHORT)Format;
    d->Srv[1][0].Dim = 3;
    d->Rtvs = 1;
    d->RtId = Id;
    d->RtFormat = (USHORT)Format;
    d->RtW = (USHORT)W;
    d->RtH = (USHORT)H;
    d->Vps = 1;
    d->Vp[0].Width = (float)W;
    d->Vp[0].Height = (float)H;
    d->Vp[0].MaxDepth = 1.0f;
}

/* the preload of kept target k (Init 3) from its own buffer, each tile its own pixels (as step B's in place) */
static void KeepDraw(A1 *a, ULONG k)
{
    const OFF *t = &a->Off[k];
    W64C_SNAP *s = &a->PreSnap[k];

    memset(s, 0, sizeof(*s));
    s->Id = t->Id;
    s->Status = W64C_S_UNKNOWN;
    s->Dim = 3;
    s->Format = (USHORT)t->Format;
    s->W = t->W;
    s->H = t->H;
    s->Shape = W64C_SHAPE_ONE;
    PreloadDraw(&a->Pre[k], A1_PRE_VS, A1_PRE_PS, W64C_SNAPS + k, t->Id, t->Format, t->W, t->H);
    a->DPair[A1_PRE + k] = PairOf(a, A1_PRE_VS, A1_PRE_PS);
    a->ORead[A1_PRE + k] = 1;
}

static ULONG Rgba8(const float *f)
{
    ULONG v = 0, k;

    for (k = 0; k < 4; k++) {
        float x = f[k] < 0 ? 0 : f[k] > 1 ? 1 : f[k];
        v |= (ULONG)(x * 255.0f + 0.5f) << (8 * k);
    }
    return v;
}

/* phase 1's draws, in the frame's order: what is drawn, the clear (a clear of the target before its first draw is
   the passes' clear), the other targets' first content, draws and samplers (OFF). From the start each time: it runs
   again without a kept target whose draws it could not carry */
static void PlanFrame(A1 *a, ULONG Clear[2], int *Cleared)
{
    ULONG i, k, Seen = 0;

    memset(a->Info.Draw, 0, sizeof(a->Info.Draw));
    memset(a->Need, 0, sizeof(a->Need));
    memset(a->DOff, 0, sizeof(a->DOff));
    memset(a->ORead, 0, sizeof(a->ORead));
    a->Info.PatternWhy = 0;
    Clear[0] = A1_CLEAR1;
    Clear[1] = A1_CLEAR2;
    *Cleared = 0;
    for (k = 0; k < a->NOff; k++) {
        OFF *t = &a->Off[k];

        t->Init = t->Sampled ? 4 : 0;
        t->Clear = t->Writes = t->Reads = 0;
        t->Bound = t->Dead = t->Touched = t->Taint = 0;
    }
    for (i = 0; i < a->Info.Draws; i++) {
        const W64C_DRAW *d = &a->Cap->Draw[i];
        W64RJ_A1DRAW *e = &a->Info.Draw[i];
        OFF *t = d->RtId != a->Rt ? OffOf(a, d->RtId) : NULL;
        ULONG Fl = 0, W_;
        e->Index = (USHORT)i;
        a->DOff[i] = t != NULL ? (UCHAR)(t - a->Off + 1) : 0;
        if (t != NULL && (d->Kind == W64UMD_E_CLEAR_RTV || (d->Kind == W64UMD_E_DISCARD && d->A == 0))) {
            /* another target cleared or discarded whole: its first content, before anything drew into it or
               sampled it */
            if (t->Writes == 0 && !t->Bound && !t->Dead) {
                t->Init = d->Kind == W64UMD_E_CLEAR_RTV ? 1 : 2;
                t->Clear = t->Init == 1 ? Rgba8(d->BlendFactor) : 0;
                t->Taint = t->Init == 1 && d->RtFormat != t->Format;    /* (an sRGB view's colour is not converted) */
                Fl = W64RJ_D_CLEAR | W64RJ_D_OFFSCREEN;
                W_ = 0;
                e->X1 = (USHORT)t->W;
                e->Y1 = (USHORT)t->H;
            } else {
                OffLost(t);
                W_ = d->Kind == W64UMD_E_CLEAR_RTV ? W64RJ_W_LATE_CLEAR : W64RJ_W_WRITE;
            }
            e->Flags = (USHORT)(Fl | W_ << 8);
            continue;
        }
        if (d->Kind == W64UMD_E_CLEAR_RTV) {
            if (d->RtId != a->Rt) {
                W_ = W64RJ_W_TARGET;
            } else if (Seen == 0) {
                Clear[0] = Clear[1] = Rgba8(d->BlendFactor);
                *Cleared = 1;
                Fl = W64RJ_D_CLEAR;
                W_ = 0;
                e->X1 = (USHORT)a->W;
                e->Y1 = (USHORT)a->H;
            } else {
                W_ = W64RJ_W_LATE_CLEAR;
            }
            e->Flags = (USHORT)(Fl | W_ << 8);
            continue;
        }
        if (d->Kind > W64UMD_E_DRAW_INSTANCED) {
            /* a copy, an update, a discard: not replayed (another target's content not known from here) */
            if (t != NULL) {
                OffLost(t);
            }
            a->DOff[i] = 0;
            e->Flags = (USHORT)(W64RJ_W_WRITE << 8);
            continue;
        }
        if (t != NULL && t->Init == 0 && t->Keep != NULL && !t->Touched && KeepPreload(a)) {
            t->Init = 3;                                /* its first event: over what earlier frames drew */
        }
        if (t != NULL && (t->Init == 0 || t->Bound || t->Dead)) {
            /* into another target out of the order its pass keeps */
            OffLost(t);
            W_ = W64RJ_W_ORDER;
        } else {
            W_ = Plan(a, i, &Fl, t);
            if (t != NULL && W_ == 0) {
                t->Writes++;
                t->Taint |= (Fl & (W64RJ_D_PATTERN | W64RJ_D_MISSING)) != 0;
                Fl |= W64RJ_D_OFFSCREEN;
            } else if (t != NULL && W_ != W64RJ_W_EMPTY) {
                OffLost(t);
            }
        }
        if (W_ == 0) {
            Fl |= W64RJ_D_DRAWN;
            Seen += t == NULL;
            for (k = 0; k < 16; k++) {
                OFF *o = OffRead(a, i, k);
                if (o != NULL) {
                    o->Bound = 1;
                    o->Reads++;
                }
            }
        } else {
            a->ORead[i] = 0;
        }
        e->Flags = (USHORT)(Fl | W_ << 8);
    }
}

/* a pass's framebuffer, render target and tiler context at D + Fbd / + 0x80 / Tiler: W x H pixels into Target, rows
   of Stride bytes, in memory B, G, R, A (Bgra) or R, G, B, A */
static void FramePass(A1 *a, ULONG Fbd, ULONG Tiler, ULONG Geometry, ULONG Heap, ULONG Samples, ULONG Target, ULONG Clear,
                      int Srgb, ULONG W, ULONG H, ULONG Stride, int Bgra)
{
    pan_cast_and_pack(a->D.P + Fbd, FRAMEBUFFER_PARAMETERS, cfg) {
        cfg.width = W;
        cfg.height = H;
        cfg.bound_max_x = W - 1;
        cfg.bound_max_y = H - 1;
        cfg.sample_count = 1;
        cfg.sample_pattern = MALI_SAMPLE_PATTERN_SINGLE_SAMPLED;
        cfg.tie_break_rule = MALI_TIE_BREAK_RULE_MINUS_180_IN_0_OUT;
        cfg.effective_tile_size = 16 * 16;
        cfg.first_provoking_vertex = true;
        cfg.render_target_count = 1;
        cfg.color_buffer_allocation = 1024;
        cfg.empty_tile_write_enable = true;
    }
    RjbAddress(&a->B, a->Db, Fbd + 16, a->Db, Samples);
    RjbAddress(&a->B, a->Db, Fbd + 56, a->Db, Tiler);
    pan_cast_and_pack(a->D.P + Fbd + 0x80, RGB_RENDER_TARGET, cfg) {
        cfg.internal_format = MALI_COLOR_BUFFER_INTERNAL_FORMAT_R8G8B8A8;
        cfg.write_enable = true;
        cfg.writeback_format = MALI_COLOR_FORMAT_R8G8B8A8;
        cfg.writeback_block_format = MALI_BLOCK_FORMAT_LINEAR;
        cfg.swizzle = Bgra ? 2 | 1 << 3 | 0 << 6 | 3 << 9 : 0 | 1 << 3 | 2 << 6 | 3 << 9;
        cfg.srgb = Srgb;
        cfg.clean_tile_write_enable = true;
        cfg.writeback_buffer.row_stride = Stride;
        cfg.writeback_buffer.surface_stride = Stride * H;
        cfg.clear.color_0 = cfg.clear.color_1 = cfg.clear.color_2 = cfg.clear.color_3 = Clear;
    }
    RjbAddress(&a->B, a->Db, Fbd + 0x80 + 32, Target, 0);
    pan_cast_and_pack(a->D.P + Tiler, TILER_CONTEXT, cfg) {
        cfg.hierarchy_mask = HierarchyMask(W, H, (A0_TILER_FEATURES >> 8) & 0xf);
        cfg.sample_pattern = MALI_SAMPLE_PATTERN_SINGLE_SAMPLED;
        cfg.sample_test_disable = true;
        cfg.first_provoking_vertex = true;
        cfg.fb_width = W;
        cfg.fb_height = H;
        cfg.geometry_buffer_size = 0x10000;
    }
    RjbAddress(&a->B, a->Db, Tiler + 24, a->Db, Heap);
    RjbReloc(&a->B, a->Db, Tiler + 32, a->Db, 12, 52, 12, Geometry);
}

/*
 * Step B (W64UMD_CFG_STEPB): the target's earlier content is preloaded, not cleared. The frame's first draw becomes a
 * full-screen copy of the base buffer (W64RJ_B_BASE: the miniport binds there what the frame's flip buffer held at
 * its previous flip) into the target, one pixel to the same pixel: each tile reads exactly its own pixels before any
 * of the frame's draws, so nothing the frame does not draw changes. Two shaders of our own, tokens assembled here
 * (shader model 4.0) and compiled like the frame's:
 *
 *   vs_4_0                                         ps_4_0
 *   dcl_input_sgv v0.x, vertex_id                  dcl_resource_texture2d (float,float,float,float) t0
 *   dcl_output_siv o0.xyzw, position               dcl_input_ps_siv linear noperspective v0.xy, position
 *   dcl_temps 1                                    dcl_output o0.xyzw
 *   ieq r0.xy, v0.xxxx, l(1, 2, 0, 0)              dcl_temps 1
 *   movc o0.x, r0.x, l(3.0), l(-1.0)               ftoi r0.xy, v0.xyxx
 *   movc o0.y, r0.y, l(-3.0), l(1.0)               mov r0.zw, l(0, 0, 0, 0)
 *   mov o0.zw, l(0, 0, 0, 1.0)                     ld r0.xyzw, r0.xyzw, t0.xyzw
 *   ret                                            mov o0.xyzw, r0.xyzw
 *                                                  ret
 * The triangle (-1, 1), (3, 1), (-1, -3) covers the viewport, clockwise on the screen (front with the default
 * rasterizer state); the texture view and the target have the same format, so the copy is exact.
 */
#define SB_OPND(n, sel, bits, type, dim) ((n) | (sel) << 2 | (bits) << 4 | (type) << 12 | (dim) << 20)
#define SB_TEMP     0u
#define SB_IN       1u
#define SB_OUT      2u
#define SB_IMM      4u
#define SB_RES      7u
#define SB_MASK(m, t)   SB_OPND(2u, 0u, (m), (t), 1u)
#define SB_SWZ(z, t)    SB_OPND(2u, 1u, (z), (t), 1u)
#define SB_IMM4         SB_OPND(2u, 0u, 0u, SB_IMM, 0u)
#define SB_IMM1         SB_OPND(1u, 0u, 0u, SB_IMM, 0u)
#define SB_OP(op, len)  ((op) | (len) << 24)
#define SB_XYZW         0xE4u
#define SB_F(x)         (x)

static const ULONG gPreVsCode[] = {
    0x00010040u, 0,                                         /* vs_4_0, length */
    SB_OP(96u, 4u), SB_MASK(1u, SB_IN), 0, 6,               /* dcl_input_sgv v0.x, vertex_id */
    SB_OP(103u, 4u), SB_MASK(15u, SB_OUT), 0, 1,            /* dcl_output_siv o0.xyzw, position */
    SB_OP(104u, 2u), 1,                                     /* dcl_temps 1 */
    SB_OP(32u, 10u), SB_MASK(3u, SB_TEMP), 0, SB_SWZ(0u, SB_IN), 0, SB_IMM4, 1, 2, 0, 0,
    SB_OP(55u, 9u), SB_MASK(1u, SB_OUT), 0, SB_SWZ(0x00u, SB_TEMP), 0, SB_IMM1, 0x40400000u, SB_IMM1, 0xBF800000u,
    SB_OP(55u, 9u), SB_MASK(2u, SB_OUT), 0, SB_SWZ(0x55u, SB_TEMP), 0, SB_IMM1, 0xC0400000u, SB_IMM1, 0x3F800000u,
    SB_OP(54u, 8u), SB_MASK(12u, SB_OUT), 0, SB_IMM4, 0, 0, 0, 0x3F800000u,
    SB_OP(62u, 1u),
};

static const ULONG gPrePsCode[] = {
    0x00000040u, 0,                                         /* ps_4_0, length */
    SB_OP(88u, 4u) | 3u << 11, SB_OPND(0u, 0u, 0u, SB_RES, 1u), 0, 0x5555u,   /* dcl_resource_texture2d t0 */
    SB_OP(100u, 4u) | 4u << 11, SB_MASK(3u, SB_IN), 0, 1,  /* dcl_input_ps_siv linear noperspective v0.xy */
    SB_OP(101u, 3u), SB_MASK(15u, SB_OUT), 0,               /* dcl_output o0.xyzw */
    SB_OP(104u, 2u), 1,                                     /* dcl_temps 1 */
    SB_OP(27u, 5u), SB_MASK(3u, SB_TEMP), 0, SB_SWZ(0x04u, SB_IN), 0,
    SB_OP(54u, 8u), SB_MASK(12u, SB_TEMP), 0, SB_IMM4, 0, 0, 0, 0,
    SB_OP(45u, 7u), SB_MASK(15u, SB_TEMP), 0, SB_SWZ(SB_XYZW, SB_TEMP), 0, SB_SWZ(SB_XYZW, SB_RES), 0,
    SB_OP(54u, 5u), SB_MASK(15u, SB_OUT), 0, SB_SWZ(SB_XYZW, SB_TEMP), 0,
    SB_OP(62u, 1u),
};

static W64U_JOB *gPreJob[2];                                /* [0] vertex, [1] pixel (never freed) */

static W64U_JOB *PreJob(ULONG Stage, const ULONG *Code, ULONG Tokens, const W64D_SIGENTRY *In,
                        const W64D_SIGENTRY *Out)
{
    W64U_JOB *J = (W64U_JOB *)calloc(1, sizeof(*J) + Tokens * sizeof(ULONG));

    if (J == NULL) {
        return NULL;
    }
    J->Shader = 0xFFFFFFFFu;
    J->Stage = Stage;
    J->Tokens = Tokens;
    J->Inputs = 1;
    J->Outputs = 1;
    J->In[0] = *In;
    J->Out[0] = *Out;
    memcpy(J->Code, Code, Tokens * sizeof(ULONG));
    J->Code[1] = Tokens;
    return J;
}

/* the preload's two shaders (compile thread) */
const W64U_JOB *w64u_preload_shader(ULONG Pixel)
{
    static const W64D_SIGENTRY VsIn = { 6, 0, 1, 0, 1, 0 }, Pos = { 1, 0, 15, 0, 3, 0 };
    static const W64D_SIGENTRY PsIn = { 1, 0, 15, 0, 3, 0 }, PsOut = { 0, 0, 15, 0, 3, 0 };

    if (gPreJob[0] == NULL) {
        gPreJob[0] = PreJob(1, gPreVsCode, sizeof(gPreVsCode) / 4, &VsIn, &Pos);
    }
    if (gPreJob[1] == NULL) {
        gPreJob[1] = PreJob(0, gPrePsCode, sizeof(gPrePsCode) / 4, &PsIn, &PsOut);
    }
    return gPreJob[Pixel != 0];
}

/* the capture with the preload as its first draw (in gWs.Cap: the compile thread's), or as it is when the frame
   clears its target first; NULL: no room for it */
static W64U_CAPTURE gSbCap;

static const W64U_CAPTURE *StepBCapture(const W64U_CAPTURE *In, ULONG *Preload)
{
    W64U_CAPTURE *c = &gSbCap;
    W64C_SNAP *s;
    ULONG i, Last = W64C_NONE, Rt;
    const W64U_JOB *Vs = w64u_preload_shader(0), *Ps = w64u_preload_shader(1);

    *Preload = 0;
    for (i = 0; i < In->Draws && i < W64C_DRAWS; i++) {
        if (In->Draw[i].Kind <= W64UMD_E_DRAW_INSTANCED && In->Draw[i].Rtvs != 0) {
            Last = i;
        }
    }
    if (Last == W64C_NONE) {
        return In;                                          /* (no target: the build says why) */
    }
    Rt = In->Draw[Last].RtId;
    for (i = 0; i < In->Draws && i < W64C_DRAWS; i++) {
        if (In->Draw[i].Kind == W64UMD_E_CLEAR_RTV && In->Draw[i].RtId == Rt) {
            return In;                                      /* cleared before anything drew into it */
        }
        if (In->Draw[i].Kind <= W64UMD_E_DRAW_INSTANCED && In->Draw[i].RtId == Rt) {
            break;
        }
    }
    if (Vs == NULL || Ps == NULL || In->NShader + 2 > W64C_SHADERS || In->Snaps + 1 > W64C_SNAPS) {
        return NULL;
    }
    memcpy(c, In, sizeof(*c));
    if (c->Draws >= W64C_DRAWS) {
        c->Draws = W64C_DRAWS - 1;                          /* (the last one falls out: cut) */
        c->Cut++;
    }
    memmove(&c->Draw[1], &c->Draw[0], c->Draws * sizeof(c->Draw[0]));
    c->Draws++;
    c->Shader[c->NShader] = Vs;
    c->Shader[c->NShader + 1] = Ps;
    s = &c->Snap[c->Snaps];
    memset(s, 0, sizeof(*s));
    s->Status = W64C_S_BASE;
    s->Dim = 3;
    s->Format = In->Draw[Last].RtFormat;
    s->W = In->Draw[Last].RtW;
    s->H = In->Draw[Last].RtH;
    s->Pitch = s->W * 4;
    PreloadDraw(&c->Draw[0], c->NShader + 1, c->NShader + 2, c->Snaps, Rt, s->Format, s->W, s->H);
    c->NShader += 2;
    c->Snaps++;
    *Preload = 1;
    return c;
}

/* (the host test walks the job against the capture the build used) */
const W64U_CAPTURE *w64u_stepb_capture(const W64U_CAPTURE *In, ULONG *Preload)
{
    return StepBCapture(In, Preload);
}

/* the build's memory, kept across builds (the compile thread's alone): made at the first build; each build zeroes
   what the one before used (all of it after one that did not end: an exception) */
static struct {
    A1         *A;
    DRAWOUT    *Do;
    UCHAR      *D, *X, *Rec;
    W64RJ_RELOC *Rel;
    ULONG       DUsed, XUsed;
    int         Open;
} gWs;

static int Workspace(void)
{
    if (gWs.A != NULL) {
        return 0;
    }
    gWs.A = (A1 *)calloc(1, sizeof(*gWs.A));
    gWs.Do = (DRAWOUT *)calloc(A1_ALL_DRAWS, sizeof(*gWs.Do));
    gWs.D = (UCHAR *)calloc(1, A1_D_IMAGE_MOST);
    gWs.X = (UCHAR *)calloc(1, A1_X_BYTES);
    gWs.Rec = (UCHAR *)malloc(W64RJ_MOST);
    gWs.Rel = (W64RJ_RELOC *)calloc(W64RJ_RELOCS_MOST, sizeof(W64RJ_RELOC));
    if (gWs.A == NULL || gWs.Do == NULL || gWs.D == NULL || gWs.X == NULL || gWs.Rec == NULL || gWs.Rel == NULL) {
        free(gWs.A);
        free(gWs.Do);
        free(gWs.D);
        free(gWs.X);
        free(gWs.Rec);
        free(gWs.Rel);
        memset(&gWs, 0, sizeof(gWs));
        return -1;
    }
    return 0;
}

ULONG w64u_replay_a1(const W64U_CAPTURE *Cap, void *Out, ULONG Size, ULONG *Why)
{
    A1 *a = NULL;
    W64RJ_HEADER H;
    CS c;
    DRAWOUT *Do = NULL;
    ULONG Whole, TargetDrawn = 0;
    ULONG Bytes = 0, i, k, Fbd[2], Tiler[2], Heap, Samples, Zsd, Tls, Stream_, Clear[2], Last = W64C_NONE, Pa;
    ULONG Fmt = 0, Drawn = 0, Main = 0, *Wd, NPass = 2, Order[A1_OFFS], Inits = 0;
    int Srgb = 0, Cleared = 0, Again;
    ULONG Preload = 0;

    *Why = 0;
    gBuildNo++;
    if (Cap == NULL) {
        *Why = 10;
        return 0;
    }
    if (w64u_cc_ready() != 0) {
        *Why = 1;
        return 0;
    }
    if (Cap->StepB) {
        Cap = StepBCapture(Cap, &Preload);
        if (Cap == NULL) {
            *Why = 11;
            return 0;
        }
    }
    if (Workspace() != 0) {
        *Why = 4;
        return 0;
    }
    a = gWs.A;
    Do = gWs.Do;
    memset(a, 0, sizeof(*a));
    memset(Do, 0, A1_ALL_DRAWS * sizeof(*Do));
    memset(gWs.D, 0, gWs.Open ? A1_D_IMAGE_MOST : gWs.DUsed);
    memset(gWs.X, 0, gWs.Open ? A1_X_BYTES : gWs.XUsed);
    gWs.Open = 1;
    a->Cap = Cap;
    a->Preload = Preload;
    a->InPlace = Cap->StepB && Cap->InPlace;
    a->D.P = gWs.D;
    a->X.P = gWs.X;
    a->S.P = NULL;                                          /* (S: positions only, SnapRecords) */
    a->D.Max = A1_D_IMAGE_MOST;
    a->X.Max = A1_X_BYTES;
    a->S.Max = A1_S_DATA + A1_S_DATA_MOST;
    a->S.At = A1_S_DATA;
    RjbOn(&a->B, gWs.Rel, gWs.Rec, W64RJ_MOST);
    /* the target: the last draw's (the frame presents it) */
    for (i = 0; i < Cap->Draws && i < W64RJ_A1_DRAWS; i++) {
        if (Cap->Draw[i].Kind <= W64UMD_E_DRAW_INSTANCED && Cap->Draw[i].Rtvs != 0) {
            Last = i;
        }
        a->DPair[i] = W64C_NONE;
    }
    if (Last == W64C_NONE) {
        *Why = 10;
        goto Done;
    }
    a->Rt = Cap->Draw[Last].RtId;
    a->W = Cap->Draw[Last].RtW;
    a->H = Cap->Draw[Last].RtH;
    Fmt = Cap->Draw[Last].RtFormat;
    Srgb = Fmt == 91 || Fmt == 93 || Fmt == 29;
    if (a->W == 0 || a->H == 0 || a->W > 4096 || a->H > 4096 || (ULONG64)a->W * a->H * 4 > W64RJ_BUFFER_MOST ||
        !(Fmt == 87 || Fmt == 88 || Fmt == 28 || Srgb)) {
        *Why = 10;
        goto Done;
    }
    a->Db = RjbBuffer(&a->B, A1_D_BYTES, 0);
    a->Xb = RjbBuffer(&a->B, A1_X_BYTES, W64RJ_B_EXECUTE);
    a->Sb = RjbBuffer(&a->B, A1_S_BYTES, 0);
    /* (in place the target is read as a texture too: rows as the base buffer's, of 64 bytes; w11-178: with rows
       of W * 4 the preload read other pixels than its own) */
    a->T1 = RjbBuffer(&a->B, a->InPlace ? W64RJ_BASE_STRIDE(a->W) * a->H : a->W * a->H * 4, 0);
    /* step B: one pass (no second target); the base buffer when the first draw preloads */
    a->T2 = Cap->StepB ? a->T1 : RjbBuffer(&a->B, a->W * a->H * 4, 0);
    if (a->Preload && !a->InPlace) {
        a->Bb = RjbBuffer(&a->B, W64RJ_BASE_STRIDE(a->W) * a->H, W64RJ_B_BASE);
    }

    /* phase 1 */
    a->Info.FrameDraws = Cap->Draws + Cap->Cut;
    a->Info.Draws = Cap->Draws < W64RJ_A1_DRAWS ? Cap->Draws : W64RJ_A1_DRAWS;
    OffFind(a);
    KeepFind(a);
    do {
        /* a kept target drawn over must have every write of the frame drawn, each from what it read in the frame:
           else the frame is planned as if nothing were kept of it (its draws out, the pattern for its samplers) */
        Again = 0;
        PlanFrame(a, Clear, &Cleared);
        for (k = 0; k < a->NOff; k++) {
            if (a->Off[k].Init == 3 && (a->Off[k].Dead || a->Off[k].Taint)) {
                a->Off[k].Keep = NULL;
                Again = 1;
            }
        }
    } while (Again);
    /* a target no draw samples is not drawn: what its draws sample is not sampled by them */
    do {
        Again = 0;
        for (k = 0; k < a->NOff; k++) {
            if (a->Off[k].Reads != 0 || a->Off[k].Writes == 0) {
                continue;
            }
            a->Off[k].Writes = 0;
            for (i = 0; i < a->Info.Draws; i++) {
                for (Pa = 0; Pa < 16 && a->DOff[i] == k + 1; Pa++) {
                    OFF *o = OffRead(a, i, Pa);
                    if (o != NULL) {
                        o->Reads--;
                        Again = 1;
                    }
                }
                a->ORead[i] = a->DOff[i] == k + 1 ? 0 : a->ORead[i];
            }
        }
    } while (Again);
    /* the other targets a draw samples: a buffer each (per pass); those no draw samples are not drawn, nor those
       without room */
    for (k = 0; k < a->NOff; k++) {
        OFF *t = &a->Off[k];
        ULONG W_ = 0;
        if (t->Reads == 0) {
            W_ = W64RJ_W_TARGET;
        } else if (!Room(a, (ULONG64)t->Stride * t->H, Cap->StepB ? 1 : 2)) {
            W_ = W64RJ_W_ROOM;
        } else {
            t->Ok = 1;
            t->Buf[0] = RjbBuffer(&a->B, t->Stride * t->H, 0);
            t->Buf[1] = Cap->StepB ? t->Buf[0] : RjbBuffer(&a->B, t->Stride * t->H, 0);
            a->Info.Offscreens++;
            continue;
        }
        for (i = 0; i < a->Info.Draws; i++) {
            if (a->DOff[i] == k + 1 && (a->Info.Draw[i].Flags & (W64RJ_D_DRAWN | W64RJ_D_CLEAR))) {
                a->Info.Draw[i].Flags = (USHORT)(W_ << 8);
            }
        }
        t->Writes = 0;
    }
    /* phase 2: content */
    Place(a);
    /* shared descriptors: the heap, the sample positions, depth/stencil (off), local storage (none), the passes */
    Heap = Take(&a->D, 64, 64);
    pan_cast_and_pack(a->D.P + Heap, TILER_HEAP, cfg) {
        cfg.size = A1_CHUNK_BYTES;
    }
    RjbAddress(&a->B, a->Db, Heap + 8, W64RJ_TARGET_CHUNK, 0);
    RjbAddress(&a->B, a->Db, Heap + 16, W64RJ_TARGET_CHUNK, 64);
    RjbAddress(&a->B, a->Db, Heap + 24, W64RJ_TARGET_CHUNK, A1_CHUNK_BYTES);
    Samples = Take(&a->D, 0x100, 64);
    Wd = (ULONG *)(a->D.P + Samples);
    Wd[0] = 0x00800080;
    Wd[32] = 0x00800080;
    Zsd = Take(&a->D, 64, 64);
    pan_cast_and_pack(a->D.P + Zsd, DEPTH_STENCIL, cfg) {
        cfg.front_compare_function = MALI_FUNC_ALWAYS;
        cfg.back_compare_function = MALI_FUNC_ALWAYS;
        cfg.front_stencil_fail = cfg.front_depth_fail = cfg.front_depth_pass = MALI_STENCIL_OP_KEEP;
        cfg.back_stencil_fail = cfg.back_depth_fail = cfg.back_depth_pass = MALI_STENCIL_OP_KEEP;
        cfg.depth_function = MALI_FUNC_ALWAYS;
        cfg.shader_read_only_z_s = true;
    }
    Tls = Take(&a->D, 64, 64);
    pan_cast_and_pack(a->D.P + Tls, LOCAL_STORAGE, cfg) {
        cfg.tls_size = 0;
    }
    for (k = 0; k < 2; k++) {
        Tiler[k] = Take(&a->D, 128, 64);
        Fbd[k] = Take(&a->D, 0x100, 64);
        FramePass(a, Fbd[k], Tiler[k], k == 0 ? A1_D_GEOM1 : A1_D_GEOM2, Heap, Samples, k == 0 ? a->T1 : a->T2, Clear[k],
                  Srgb, a->W, a->H, a->InPlace ? W64RJ_BASE_STRIDE(a->W) : a->W * 4, 1);
    }
    /* the other targets drawn into: their passes' framebuffers (their first content the clear colour, zeroes when
       discarded), geometry buffers of their own */
    for (k = 0; k < a->NOff; k++) {
        OFF *t = &a->Off[k];
        for (Pa = 0; Pa < 2 && t->Ok && t->Writes != 0; Pa++) {
            t->Tiler[Pa] = Take(&a->D, 128, 64);
            t->Fbd[Pa] = Take(&a->D, 0x100, 64);
            FramePass(a, t->Fbd[Pa], t->Tiler[Pa], A1_D_GEOM_OFF + (2 * k + Pa) * 0x10000u, Heap, Samples, t->Buf[Pa],
                      t->Clear, 0, t->W, t->H, t->Stride, t->Bgra);
        }
    }
    /* phase 3: the kept targets' preloads, then each draw's descriptors (while there is room; a draw into another
       target that falls out: the draws after it that sample that target get the pattern) */
    for (k = 0; k < a->NOff; k++) {
        ULONG Fl = 0;
        if (a->Off[k].Init == 3 && a->Off[k].Ok && a->Off[k].Writes != 0) {
            KeepDraw(a, k);
            Emit(a, A1_PRE + k, &Fl, &Do[A1_PRE + k]);
        }
    }
    for (i = 0; i < a->Info.Draws; i++) {
        W64RJ_A1DRAW *e = &a->Info.Draw[i];
        ULONG Fl = e->Flags;
        if (!(Fl & W64RJ_D_DRAWN)) {
            continue;
        }
        if (a->D.At + A1_DRAW_ROOM > A1_D_IMAGE_MOST ||
            a->B.NRel + A1_RELOC_ROOM + 16 * a->NOff > W64RJ_RELOCS_MOST) {
            e->Flags = (USHORT)((Fl & ~(W64RJ_D_DRAWN | W64RJ_D_OFFSCREEN)) | W64RJ_W_ROOM << 8);
            if (a->DOff[i] != 0 && i < a->Off[a->DOff[i] - 1].DeadAt) {
                a->Off[a->DOff[i] - 1].DeadAt = i;
            }
            continue;
        }
        Emit(a, i, &Fl, &Do[i]);
        e->Flags = (USHORT)Fl;
        a->Missing += (Fl & W64RJ_D_MISSING) != 0;
        if (a->DOff[i] != 0 && (Fl & (W64RJ_D_PATTERN | W64RJ_D_MISSING))) {
            /* (a stand-in the plan did not know of: a kept target is given up here too, before anything samples it) */
            OFF *t = &a->Off[a->DOff[i] - 1];
            t->Taint = 1;
            t->DeadAt = t->Init == 3 && i < t->DeadAt ? i : t->DeadAt;
        }
        Drawn++;
        Main += a->DOff[i] == 0;
    }
    if (Main == 0) {
        *Why = 10;
        goto Done;
    }
    /* the stream: both passes; one where nothing stands in and the capture allows it (the surfaces are read by
       the miniport, as they are) */
    if (a->InPlace && a->Preload) {
        /* the box around the frame's draws into the target, the preload (draw 0) fills it */
        DrawsBox(a, 0, 1, a->W, a->H, &a->Info.Draw[0]);
    }
    for (k = 0; k < a->NOff; k++) {
        if (a->Off[k].Init == 3 && a->Off[k].Ok) {
            DrawsBox(a, k + 1, 0, a->Off[k].W, a->Off[k].H, &a->PreRect[k]);
        }
    }
    NPass = Cap->StepB || (Cap->OnePass && a->Patterns == 0 && Cleared) ? 1 : 2;
    Stream_ = Take(&a->D, 0x10000, 64);
    if (a->D.Bad || a->X.Bad || a->S.Bad) {
        *Why = 5;
        goto Done;
    }
    c.B = &a->B;
    c.Buf = a->Db;
    c.Base = Stream_;
    c.W = (ULONG64 *)(a->D.P + Stream_);
    c.N = 0;
    c.Max = 0x10000 / 8;
    Cs(&c, 34ULL << 56 | 0xf);                              /* REQ_RESOURCE compute, fragment, tiler, IDVS */
    Cs(&c, CS_STATE(0, 3));
    Cs(&c, CS_STATE(9, 0x8));
    Cs(&c, CS_STATE(1, 0));
    Cs(&c, CS_STATE(2, 1));
    Cs(&c, CS_STATE(8, 0xf0));
    CsFlush(&c);
    CsAddr(&c, 0, W64RJ_TARGET_HEAP, 0);
    Cs(&c, 48ULL << 56);                                    /* HEAP_SET */
    /* the other targets' passes in the order of their last draws (a target's draws that sample another come after
       all of that one's), each with its draws, then the target's */
    for (k = 0; k < a->NOff; k++) {
        Order[k] = W64C_NONE;
        for (i = 0; i < a->Info.Draws; i++) {
            if ((a->Info.Draw[i].Flags & W64RJ_D_DRAWN) && a->DOff[i] == k + 1) {
                Order[k] = i;
            }
        }
    }
    for (Pa = 0; Pa < NPass; Pa++) {
        for (i = 0; i < a->Info.Draws; i++) {
            OFF *t = a->DOff[i] != 0 ? &a->Off[a->DOff[i] - 1] : NULL;
            if (t != NULL && t->Ok && Order[t - a->Off] == i) {
                StreamPass(a, &c, a->DOff[i], Pa, Do, t->Tiler[Pa], t->Fbd[Pa], t->W, t->H, Zsd, Tls);
                CsFlush(&c);
            }
        }
        StreamPass(a, &c, 0, Pa, Do, Tiler[Pa], Fbd[Pa], a->W, a->H, Zsd, Tls);
    }
    if (a->B.Bad) {
        *Why = 5;
        goto Done;
    }
    a->D.At = Stream_ + c.N * 8;

    if (a->Unplaced != 0) {
        /* content that found no room: the draws that wanted it drew something else, whichever target they went
           into (no kept target takes this frame's writes as the frame's, and the frame is not whole) */
        for (i = 0; i < a->NOff; i++) {
            a->Off[i].Taint = 1;
        }
    }
    /* the whole frame: every draw and clear into the target is the job's, and nothing stood in */
    Whole = (Cap->Cut != 0 ? W64RJ_NW_CUT : 0) | (a->Missing != 0 || a->Unplaced != 0 ? W64RJ_NW_MISSING : 0) |
            (a->Info.Draws != Cap->Draws ? W64RJ_NW_LISTED : 0);
    for (i = 0; i < a->Info.Draws; i++) {
        /* (a->Patterns also counts the slots a shader names and nothing is bound to: not a stand-in) */
        if (a->Info.Draw[i].Flags & W64RJ_D_PATTERN) {
            Whole |= W64RJ_NW_PATTERN;
        }
    }
    for (i = 0; i < a->Info.Draws && i < Cap->Draws && !(Whole & W64RJ_NW_DRAW); i++) {
        const W64C_DRAW *d = &Cap->Draw[i];

        if (d->RtId == a->Rt && d->Kind >= W64UMD_E_MAP_DISCARD) {
            Whole |= W64RJ_NW_DISCARD;
        } else if (d->RtId == a->Rt && d->Kind >= W64UMD_E_COPY) {
            /* a copy before the target's first draw, from an allocation the miniport may know (another flip buffer):
               the miniport does it on the base buffer; anything else is not in the job */
            W64RJ_A1COPY *q = a->Info.Copies < W64RJ_A1_COPIES ? &a->Info.Copy[a->Info.Copies] : NULL;
            LONG X0 = 0, Y0 = 0, X1 = (LONG)a->W, Y1 = (LONG)a->H;

            if (d->D & 2) {
                X0 = d->Sc[0].left;
                Y0 = d->Sc[0].top;
                X1 = d->Sc[0].right;
                Y1 = d->Sc[0].bottom;
            }
            /* (after a draw into the target too: the compositor copies what it did not draw anew in this frame, so
               the copy done first, on the base, gives the same picture; the comparison is the judge of that) */
            ULONG No = (q == NULL ? 1u : 0) | (!Cap->StepB ? 2u : 0) |
                       (d->Kind == W64UMD_E_UPDATE ? 8u : 0) | (d->A != 1 ? 0x10u : 0) | (d->B == 0 ? 0x20u : 0) |
                       ((d->D & 1) ? 0x40u : 0) |
                       (X0 < 0 || Y0 < 0 || X1 <= X0 || Y1 <= Y0 || X1 > 0xFFFF || Y1 > 0xFFFF ||
                        (d->C & 0xFFFF) + (ULONG)(X1 - X0) > a->W || (d->C >> 16) + (ULONG)(Y1 - Y0) > a->H ? 0x80u : 0);

            a->Info.Pad |= TargetDrawn ? 4u : 0;
            if (No != 0) {
                a->Info.Pad |= No;              /* (why, for the miniport's summary) */
                Whole |= W64RJ_NW_WRITE;
            } else {
                q->Km = d->B;
                q->X0 = (USHORT)X0;
                q->Y0 = (USHORT)Y0;
                q->X1 = (USHORT)X1;
                q->Y1 = (USHORT)Y1;
                q->Dx = (USHORT)(d->C & 0xFFFF);
                q->Dy = (USHORT)(d->C >> 16);
                a->Info.Copies++;
            }
        }
        if (d->RtId == a->Rt && d->Kind <= W64UMD_E_CLEAR_RTV) {
            TargetDrawn = 1;
        }
        if (d->RtId == a->Rt && d->Kind <= W64UMD_E_CLEAR_RTV &&
            !(a->Info.Draw[i].Flags & (W64RJ_D_DRAWN | W64RJ_D_CLEAR))) {
            Whole |= W64RJ_NW_DRAW | (ULONG)(a->Info.Draw[i].Flags >> 8) << 8;     /* (with its reason) */
        }
    }
    a->Info.Reserved = Whole;
    Whole = (Whole & ~W64RJ_NW_DISCARD) == 0;
    a->Info.Magic = W64RJ_A1_MAGIC;
    a->Info.Size = sizeof(a->Info);
    a->Info.Target2Buffer = NPass == 2 ? a->T2 : a->T1;
    a->Info.Passes = NPass;
    a->Info.Clear2 = BGRA_OF(Clear[1]);
    a->Info.Drawn = Drawn;
    a->Info.Format = Fmt;
    a->Info.Snaps = Cap->Snaps;
    a->Info.SnapBytes = Cap->SnapBytes;
    for (i = 0; i < Cap->Snaps; i++) {
        a->Info.SnapsUnknown += Cap->Snap[i].Status == W64C_S_UNKNOWN;
    }
    a->Info.Shadows = Cap->Shadows;
    a->Info.SnapsDropped = Cap->SnapsDropped;
    a->Info.ShadowsRefused = Cap->ShadowsRefused;
    a->Info.Surfaces = a->NSurf;
    for (k = 0; k < a->NOff; k++) {
        a->Off[k].Kept = NPass == 1 ? KeepFlags(&a->Off[k]) : 0;
        a->Info.Kept += a->Off[k].Kept != 0;
        a->Info.KeptNeeds += (a->Off[k].Kept & W64RJ_K_NEEDS) != 0;
        a->Info.KeptWrites += (a->Off[k].Kept & W64RJ_K_WRITES) != 0;
    }
    {
        W64RJ_RECORD *R = RjbRecord(&a->B, W64RJ_R_INFO, 0, 0, sizeof(a->Info), sizeof(a->Info));
        if (R != NULL) {
            memcpy(R + 1, &a->Info, sizeof(a->Info));
        }
    }
    RjbData(&a->B, a->Db, 0, a->D.P, a->D.At);
    RjbData(&a->B, a->Xb, 0, a->X.P, a->X.At ? a->X.At : 8);
    SnapRecords(a);
    RjbFill(&a->B, a->Sb, A1_S_PAT1, A1_PAT * A1_PAT * 4, W64RJ_P_CHECKER, A1_PAT, A1_PAT, A1_PAT * 4,
            W64RJ_A1_SEED1);
    RjbFill(&a->B, a->Sb, A1_S_PAT2, A1_PAT * A1_PAT * 4, W64RJ_P_CHECKER, A1_PAT, A1_PAT, A1_PAT * 4,
            W64RJ_A1_SEED2);
    for (i = 0; i < a->NSurf; i++) {
        /* A2: the miniport's copy of each surface, in both passes (each pass's pattern where it has none) */
        ULONG Pass;
        for (Pass = 0; Pass < NPass && (Pass == 0 || a->Surf[i].Buf[1] != a->Surf[i].Buf[0]); Pass++) {
            W64RJ_RECORD *R = RjbRecord(&a->B, W64RJ_R_SURFACE, a->Surf[i].Buf[Pass], 0,
                                        a->Surf[i].Pitch * a->Surf[i].H, 0);
            if (R != NULL) {
                R->A = a->Surf[i].Km;
                R->B = a->Surf[i].W;
                R->C = a->Surf[i].H;
                R->D = a->Surf[i].Pitch;
                R->E = Pass == 0 ? W64RJ_A1_SEED1 : W64RJ_A1_SEED2;
            }
        }
    }
    /* (step B too: a pixel neither preloaded nor drawn stays the sentinel, and the comparison refuses the frame) */
    if (!Cap->Direct && !a->InPlace) {
        RjbFill(&a->B, a->T1, 0, a->W * a->H * 4, W64RJ_P_WORD, 0, 0, 0, A1_SENTINEL);
    }
    if (NPass == 2) {
        RjbFill(&a->B, a->T2, 0, a->W * a->H * 4, W64RJ_P_WORD, 0, 0, 0, A1_SENTINEL);
    }
    /* the other targets: their first content (all of it, when no draw goes into them; a buffer no record fills is
       taken as unused by a one-pass job's loader), the second pass's when it runs. A kept one: the miniport's
       buffer as it is */
    for (k = 0; k < a->NOff; k++) {
        const OFF *t = &a->Off[k];
        ULONG Word = t->Init == 1 ? (t->Bgra ? BGRA_OF(t->Clear) : t->Clear) : 0;
        if (t->Kept != 0) {
            W64RJ_RECORD *R = RjbRecord(&a->B, W64RJ_R_KEPT, t->Buf[0], 0, t->Stride * t->H, 0);
            if (R != NULL) {
                R->A = t->Keep->Id;
                R->B = t->Keep->Serial;
                R->C = t->Keep->Gen;
                R->D = t->Kept;
                R->E = t->W | t->H << 16;
            }
            continue;
        }
        for (Pa = 0; Pa < NPass && t->Ok && (Pa == 0 || t->Buf[1] != t->Buf[0]); Pa++) {
            RjbFill(&a->B, t->Buf[Pa], 0, t->Stride * t->H, W64RJ_P_WORD, 0, 0, 0, Word);
        }
    }
    for (i = 0; i < a->Info.Draws; i++) {
        Inits += (a->Info.Draw[i].Flags & W64RJ_D_CLEAR) != 0;
    }

    memset(&H, 0, sizeof(H));
    H.Kind = W64RJ_KIND_A1;
    H.Flags = (Whole ? W64RJ_F_WHOLE : 0) |
              (a->Patterns ? W64RJ_F_PATTERN : 0) | (a->Missing ? W64RJ_F_MISSING : 0) |
              (Drawn < Cap->Draws + Cap->Cut ? W64RJ_F_CUT : 0) | (Cap->StepB ? W64RJ_F_STEPB : 0) |
              (Cap->StepB && !a->Preload ? W64RJ_F_CLEARS : 0) | (a->InPlace ? W64RJ_F_INPLACE : 0);
    H.StreamBuffer = a->Db;
    H.StreamOffset = Stream_;
    H.StreamBytes = c.N * 8;
    H.TargetBuffer = a->T1;
    H.TargetWidth = a->W;
    H.TargetHeight = a->H;
    H.TargetStride = a->InPlace ? W64RJ_BASE_STRIDE(a->W) : a->W * 4;
    H.HeapChunkBytes = A1_CHUNK_BYTES;
    H.HeapChunks = A1_CHUNKS;
    H.TimeoutMs = 4000;
    H.Draws = Drawn;
    H.Skipped = a->Info.FrameDraws - Drawn - Inits;
    H.ClearColour = BGRA_OF(Clear[0]);
    H.Missing = a->Missing;
    H.Patterns = a->Patterns;
    H.Frame = Cap->Frame;
    H.Sentinel = A1_SENTINEL;
    H.TilerFeatures = A0_TILER_FEATURES;
    Bytes = RjbFinish(&a->B, &H, Out, Size);
    if (Bytes == 0) {
        *Why = a->B.Bad ? 5 : 6;
    }
Done:
    if (a != NULL) {
        for (i = 0; i < a->NPair; i++) {
            if (!a->Pair[i].Cached) {
                w64gpucc_free(&a->Pair[i].V);
                w64gpucc_free(&a->Pair[i].F);
            }
        }
        gWs.DUsed = a->D.Bad ? A1_D_IMAGE_MOST : (a->D.At < A1_D_IMAGE_MOST ? a->D.At : A1_D_IMAGE_MOST);
        gWs.XUsed = a->X.Bad ? A1_X_BYTES : (a->X.At < A1_X_BYTES ? a->X.At : A1_X_BYTES);
        gWs.Open = 0;
    }
    return Bytes;
}

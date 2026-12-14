/*
 * replay_test.c: the replay job (stage 3 step A) on the host. Builds the A0 job as the DLL does (replay.c, the
 * contained compiler), checks it (w64rj_check), loads it into buffers at made-up GPU addresses as the miniport does
 * (w64rj_load) and compares every descriptor and stream word with the draw Woa64GpuTest proved on the phone (r146:
 * 8192 pixels, test/Woa64GpuTest.c TestDraw, rebuilt here word for word; the target BGRA8 instead of RGBA8 is the
 * one intended difference). The descriptors are also unpacked and packed again through Mesa's genxml headers (the
 * same words must come back), the checker refuses broken jobs, and a model of the picture gives the CRC and pixel
 * counts the miniport should report.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "w64umd.h"
#include "w64rj.h"
#include "w64rj_apply.h"
#include "w64gpucc.h"
#include "genxml/v10_pack.h"

static int gFails;

/* the contained compiler's exit (the DLL raises an exception there; nothing here should reach it) */
void w64gpucc_fatal(const char *file, int line, int kind);
void w64gpucc_fatal(const char *file, int line, int kind)
{
    fprintf(stderr, "FAIL: the compiler gave up at %s:%d (kind %d)\n", file, line, kind);
    exit(2);
}

#define CHECK(c, ...) do { if (!(c)) { gFails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__);   \
                                       printf("\n"); } } while (0)

/* Woa64GpuTest's draw layout */
#define SIZE        256u
#define D_TILER     0x000u
#define D_FBD       0x080u
#define D_RT        0x100u
#define D_BLEND     0x140u
#define D_ZSD       0x180u
#define D_TLS       0x1c0u
#define D_SAMPLES   0x200u
#define D_SPD_POS   0x300u
#define D_SPD_FRAG  0x380u
#define D_FAU_VS    0x400u
#define D_FAU_FS    0x500u
#define D_STREAM    0x800u
#define D_HEAP      0x1000u
#define D_GEOMETRY  0x2000u
#define X_FRAG      0x800u

/* the addresses the "driver" gives: as Woa64Gpu does (2 MiB steps from 0x100000000; heap after the objects) */
#define VA(i)       (0x100000000ull + (ULONG64)(i) * 0x200000)
#define HEAP_VA     0x100600000ull
#define CHUNK_VA    0x100a00000ull

/* the reference: TestDraw's words for the same addresses (Vs, Fs: the compiled shaders' info) */
static ULONG Reference(UCHAR *Dp, ULONG64 Dv, ULONG64 Xv, ULONG64 Tv, const struct w64gpucc_info *Vs,
                       const struct w64gpucc_info *Fs)
{
    const ULONG Clear = 0xff402010;
    ULONG *W, N = 0, VsFau, FsFau, i;
    ULONG64 *Cmd;

    W = (ULONG *)(Dp + D_HEAP);
    W[0] = 0x29;
    W[1] = 0x200000;
    *(ULONG64 *)&W[2] = CHUNK_VA;
    *(ULONG64 *)&W[4] = CHUNK_VA + 64;
    *(ULONG64 *)&W[6] = CHUNK_VA + 0x200000;
    W = (ULONG *)(Dp + D_SAMPLES);
    W[0] = 0x00800080;
    W[32] = 0x00800080;
    W = (ULONG *)(Dp + D_FBD);
    *(ULONG64 *)&W[4] = Dv + D_SAMPLES;
    W[8] = (SIZE - 1) | (SIZE - 1) << 16;
    W[10] = (SIZE - 1) | (SIZE - 1) << 16;
    W[11] = 0x0100d080;
    W[12] = 0x20000000;
    *(ULONG64 *)&W[14] = Dv + D_TILER;
    W = (ULONG *)(Dp + D_RT);
    W[0] = 0x04000000;
    W[1] = 0x860a0299;              /* (TestDraw: 0x86880299, RGBA in memory; here B, G, R, A: swizzle 0x60a) */
    *(ULONG64 *)&W[8] = Tv;
    W[10] = SIZE * 4;
    W[11] = SIZE * SIZE * 4;
    W[12] = W[13] = W[14] = W[15] = Clear;
    W = (ULONG *)(Dp + D_BLEND);
    W[0] = 0x00000200;
    W[1] = 0xf0132132;
    W[2] = 0x00000019;
    W[3] = 0x000ed000;
    W = (ULONG *)(Dp + D_ZSD);
    W[0] = 0x00070077;
    W[4] = 0xe4e00000;
    W = (ULONG *)(Dp + D_TLS);
    W[1] = 31;
    W = (ULONG *)(Dp + D_SPD_POS);
    W[0] = 8 | 3u << 4 | (Vs->work_reg_count <= 32 ? 2u << 30 : 0);
    W[1] = (ULONG)(Vs->preload >> 48);
    *(ULONG64 *)&W[2] = Xv;
    W = (ULONG *)(Dp + D_SPD_FRAG);
    W[0] = 8 | 2u << 4 | (Fs->work_reg_count <= 32 ? 2u << 30 : 0);
    W[1] = (ULONG)(Fs->preload >> 48);
    *(ULONG64 *)&W[2] = Xv + X_FRAG;
    for (i = 0; i < Vs->fau_count; i++) {
        ((ULONG *)(Dp + D_FAU_VS))[i] = Vs->fau[i].value;
    }
    for (i = 0; i < Fs->fau_count; i++) {
        ((ULONG *)(Dp + D_FAU_FS))[i] = Fs->fau[i].value;
    }
    VsFau = Vs->fau_count < 2 ? 1 : (Vs->fau_count + 1) / 2;
    FsFau = Fs->fau_count < 2 ? 1 : (Fs->fau_count + 1) / 2;
#define MOVE48(r, v) (1ULL << 56 | (ULONG64)(r) << 48 | ((ULONG64)(v) & 0xffffffffffffULL))
#define MOVE32(r, v) (2ULL << 56 | (ULONG64)(r) << 48 | (ULONG)(v))
#define STATE(s, v)  (28ULL << 56 | (ULONG64)(s) << 32 | (ULONG)(v))
#define WAIT_ALL     (3ULL << 56 | 0xffffULL << 16)
    Cmd = (ULONG64 *)(Dp + D_STREAM);
    Cmd[N++] = 34ULL << 56 | 0xf;
    Cmd[N++] = STATE(0, 3);
    Cmd[N++] = STATE(9, 0x8);
    Cmd[N++] = STATE(1, 0);
    Cmd[N++] = STATE(2, 1);
    Cmd[N++] = STATE(8, 0xf0);
    Cmd[N++] = MOVE32(74, 0);
    Cmd[N++] = 36ULL << 56 | 74ULL << 40 | 2ULL << 8 | 1ULL << 4 | 1;
    Cmd[N++] = WAIT_ALL;
    Cmd[N++] = MOVE48(0, HEAP_VA);
    Cmd[N++] = 48ULL << 56;
    Cmd[N++] = MOVE48(0, 0);
    Cmd[N++] = MOVE48(4, 0);
    Cmd[N++] = MOVE48(8, Dv + D_FAU_VS);
    Cmd[N++] = MOVE32(9, (ULONG)((Dv + D_FAU_VS) >> 32) | VsFau << 24);
    Cmd[N++] = MOVE48(12, Dv + D_FAU_FS);
    Cmd[N++] = MOVE32(13, (ULONG)((Dv + D_FAU_FS) >> 32) | FsFau << 24);
    Cmd[N++] = MOVE48(16, Dv + D_SPD_POS);
    Cmd[N++] = MOVE48(18, 0);
    Cmd[N++] = MOVE48(20, Dv + D_SPD_FRAG);
    Cmd[N++] = MOVE48(24, Dv + D_TLS);
    Cmd[N++] = MOVE32(32, 0);
    Cmd[N++] = MOVE32(33, 3);
    Cmd[N++] = MOVE32(34, 1);
    Cmd[N++] = MOVE32(35, 0);
    Cmd[N++] = MOVE32(36, 0);
    Cmd[N++] = MOVE32(37, 0);
    Cmd[N++] = MOVE32(38, 0x03001000);
    Cmd[N++] = MOVE32(39, 0);
    Cmd[N++] = MOVE48(40, Dv + D_TILER);
    Cmd[N++] = MOVE32(42, 0);
    Cmd[N++] = MOVE32(43, (SIZE - 1) | (SIZE - 1) << 16);
    Cmd[N++] = MOVE32(44, 0x00000000);
    Cmd[N++] = MOVE32(45, 0x3f800000);
    Cmd[N++] = MOVE48(46, 0);
    Cmd[N++] = MOVE32(48, 0);
    Cmd[N++] = MOVE48(50, (Dv + D_BLEND) | 1);
    Cmd[N++] = MOVE48(52, Dv + D_ZSD);
    Cmd[N++] = MOVE48(54, 0);
    Cmd[N++] = MOVE32(56, 0x00400008);
    Cmd[N++] = MOVE32(57, 0x04800000);
    Cmd[N++] = MOVE32(58, 0x0001ffff);
    Cmd[N++] = MOVE32(60, 0x3f800000);
    Cmd[N++] = MOVE32(61, 0);
    Cmd[N++] = MOVE32(62, 0);
    Cmd[N++] = MOVE32(63, 0);
    Cmd[N++] = 49ULL << 56;
    Cmd[N++] = 6ULL << 56 | 1ULL << 33 | 1ULL << 38;
    Cmd[N++] = WAIT_ALL;
    Cmd[N++] = 9ULL << 56;
    Cmd[N++] = WAIT_ALL;
    Cmd[N++] = 49ULL << 56 | 1ULL << 32;
    Cmd[N++] = WAIT_ALL;
    Cmd[N++] = MOVE48(40, (Dv + D_FBD) | 1);
    Cmd[N++] = MOVE32(42, 0);
    Cmd[N++] = MOVE32(43, (SIZE - 1) | (SIZE - 1) << 16);
    Cmd[N++] = MOVE48(44, 0);
    Cmd[N++] = MOVE32(46, 0);
    Cmd[N++] = 7ULL << 56;
    Cmd[N++] = WAIT_ALL;
    Cmd[N++] = MOVE48(74, Dv + D_TILER);
    Cmd[N++] = 20ULL << 56 | 70ULL << 48 | 74ULL << 40 | 0xfULL << 16 | 40;
    Cmd[N++] = WAIT_ALL;
    Cmd[N++] = 11ULL << 56 | 70ULL << 40 | 72ULL << 32 | 1;
    Cmd[N++] = WAIT_ALL;
    /* the tiler context of each pass (8 hierarchy levels: TILER_FEATURES 0x809) */
    W = (ULONG *)(Dp + D_TILER);
    W[2] = 0xff | 1u << 17 | 1u << 18;
    W[3] = (SIZE - 1) | (SIZE - 1) << 16;
    *(ULONG64 *)&W[6] = Dv + D_HEAP;
    *(ULONG64 *)&W[8] = (Dv + D_GEOMETRY) | (0x10000 >> 12);
    return N;
}

static void Compare(const char *What, const UCHAR *Got, const UCHAR *Want, ULONG Off, ULONG Bytes)
{
    ULONG i, Bad = 0;

    for (i = 0; i < Bytes; i += 4) {
        ULONG g, w;
        memcpy(&g, Got + Off + i, 4);
        memcpy(&w, Want + Off + i, 4);
        if (g != w && Bad++ < 4) {
            printf("  %s word %u: %08x, TestDraw's %08x\n", What, i / 4, g, w);
        }
    }
    CHECK(Bad == 0, "%s: %u words differ from TestDraw's", What, Bad);
}

/* genxml round trip: unpacked and packed again, the same words */
#define ROUND(T, Off)                                                                                              \
    do {                                                                                                           \
        MALI_##T##_PACKED_T Again;                                                                                 \
        pan_unpack((const MALI_##T##_PACKED_T *)(D + (Off)), T, u);                                                \
        MALI_##T##_pack(&Again, &u);                                                                               \
        CHECK(memcmp(&Again, D + (Off), sizeof(Again)) == 0, "genxml round trip of " #T);                          \
        Rounds++;                                                                                                  \
    } while (0)

/* the picture the GPU should make: the clear colour, the triangle (64,192) (192,192) (128,64) at pixel centres
 * (no centre lies on an edge, so the fill rule does not matter) */
static void Model(ULONG *Pix, ULONG Clear, ULONG Inside)
{
    static const long X[3] = { 64, 192, 128 }, Y[3] = { 192, 192, 64 };
    ULONG x, y, e;

    for (y = 0; y < SIZE; y++) {
        for (x = 0; x < SIZE; x++) {
            /* edge functions at (x + 1/2, y + 1/2), in units of 1/2 */
            long px = 2 * (long)x + 1, py = 2 * (long)y + 1, s[3];
            for (e = 0; e < 3; e++) {
                long ax = 2 * X[e], ay = 2 * Y[e], bx = 2 * X[(e + 1) % 3], by = 2 * Y[(e + 1) % 3];
                s[e] = (bx - ax) * (py - ay) - (by - ay) * (px - ax);
            }
            Pix[y * SIZE + x] = ((s[0] > 0 && s[1] > 0 && s[2] > 0) || (s[0] < 0 && s[1] < 0 && s[2] < 0)) ? Inside
                                                                                                           : Clear;
        }
    }
}

/* a job broken one way must be refused the way named */
static void Broken(const UCHAR *Job, ULONG Bytes, const char *What, ULONG At, ULONG Value, int Want, int Recrc)
{
    UCHAR *Copy = (UCHAR *)malloc(Bytes);
    W64RJ_HEADER *H = (W64RJ_HEADER *)Copy;
    W64RJ_VIEW V;
    int Got;

    memcpy(Copy, Job, Bytes);
    memcpy(Copy + At, &Value, 4);
    if (Recrc) {
        H->Crc32 = w64rj_crc32(0, Copy + sizeof(*H), Bytes - sizeof(*H));
    }
    Got = w64rj_check(Copy, Bytes, &V);
    CHECK(Got == Want, "broken job (%s): check gave %d, want %d", What, Got, Want);
    free(Copy);
}

int main(void)
{
    static UCHAR Job[W64U_REPLAY_BUF];
    struct w64gpucc_result Vs, Fs;
    static const float Colour[4] = { 1.0f, 0.5f, 0.25f, 1.0f };
    W64RJ_VIEW V;
    W64RJ_RESULT R;
    const W64RJ_HEADER *H;
    UCHAR *Cpu[W64RJ_BUFFERS_MOST], *Ref, *D;
    ULONG64 Va[W64RJ_BUFFERS_MOST];
    ULONG Bytes, Why = 0, i, N, Rounds = 0, ModelCrc, Off;
    ULONG *Pix;
    int Ret;

    Bytes = w64u_replay_a0(Job, sizeof(Job), &Why);
    CHECK(Bytes != 0, "A0 not built (why %u)", Why);
    if (Bytes == 0) {
        return 1;
    }
    Ret = w64rj_check(Job, Bytes, &V);
    CHECK(Ret == 0, "A0 check %d", Ret);
    H = V.H;
    printf("A0 job: %u bytes, %u buffers, %u relocations, %u records, stream %u instructions, crc %08x\n", Bytes,
           H->Buffers, H->Relocs, H->Records, H->StreamBytes / 8, H->Crc32);
    CHECK(H->Buffers == 3 && V.Buf[1].Flags == W64RJ_B_EXECUTE && H->TargetBuffer == 2, "A0 buffers");

    /* loaded as the miniport loads it */
    for (i = 0; i < H->Buffers; i++) {
        Cpu[i] = (UCHAR *)calloc(1, V.Buf[i].Bytes);
        Va[i] = VA(i);
    }
    w64rj_load(&V, Cpu, Va, HEAP_VA, CHUNK_VA);

    /* against TestDraw's words, for the same shaders */
    CHECK(w64u_cc_ready() == 0 && w64gpucc_test_draw(SIZE, Colour, &Vs, &Fs) == 0, "test shaders");
    Ref = (UCHAR *)calloc(1, 0x20000);
    N = Reference(Ref, Va[0], Va[1], Va[2], &Vs.info, &Fs.info);
    D = Cpu[0];
    CHECK(H->StreamOffset == D_STREAM && H->StreamBytes == N * 8, "stream: %u instructions, TestDraw's %u",
          H->StreamBytes / 8, N);
    Compare("tiler context", D, Ref, D_TILER, 0x40);
    Compare("framebuffer", D, Ref, D_FBD, 0x40);
    Compare("render target", D, Ref, D_RT, 0x40);
    Compare("blend", D, Ref, D_BLEND, 0x10);
    Compare("depth/stencil", D, Ref, D_ZSD, 0x20);
    Compare("local storage", D, Ref, D_TLS, 0x20);
    Compare("sample positions", D, Ref, D_SAMPLES, 0x100);
    Compare("position shader", D, Ref, D_SPD_POS, 0x20);
    Compare("fragment shader", D, Ref, D_SPD_FRAG, 0x20);
    Compare("FAU", D, Ref, D_FAU_VS, 0x200);
    Compare("stream", D, Ref, D_STREAM, N * 8);
    Compare("tiler heap", D, Ref, D_HEAP, 0x20);
    Compare("all of D", D, Ref, 0, 0x20000);
    CHECK(memcmp(Cpu[1], Vs.code, Vs.size) == 0 && memcmp(Cpu[1] + X_FRAG, Fs.code, Fs.size) == 0, "code");
    for (i = 0, Off = 0; i < SIZE * SIZE; i++) {
        Off += ((ULONG *)Cpu[2])[i] != 0x55555555u;
    }
    CHECK(Off == 0, "target not all sentinel: %u", Off);

    /* the descriptors through genxml and back */
    ROUND(TILER_CONTEXT, D_TILER);
    ROUND(FRAMEBUFFER_PARAMETERS, D_FBD);
    ROUND(RGB_RENDER_TARGET, D_RT);
    ROUND(BLEND, D_BLEND);
    ROUND(DEPTH_STENCIL, D_ZSD);
    ROUND(LOCAL_STORAGE, D_TLS);
    ROUND(SHADER_PROGRAM, D_SPD_POS);
    ROUND(SHADER_PROGRAM, D_SPD_FRAG);
    ROUND(TILER_HEAP, D_HEAP);
    {
        pan_unpack((const MALI_RGB_RENDER_TARGET_PACKED_T *)(D + D_RT), RGB_RENDER_TARGET, u);
        CHECK(u.swizzle == 0x60a && u.writeback_buffer.base == Va[2] && u.writeback_buffer.row_stride == 1024,
              "render target: swizzle %x base %llx", u.swizzle, (unsigned long long)u.writeback_buffer.base);
    }
    {
        pan_unpack((const MALI_TILER_CONTEXT_PACKED_T *)(D + D_TILER), TILER_CONTEXT, u);
        CHECK(u.geometry_buffer == Va[0] + D_GEOMETRY && u.geometry_buffer_size == 0x10000 && u.heap == Va[0] + D_HEAP,
              "tiler context addresses");
    }
    printf("descriptors: %u genxml round trips, words as TestDraw's (render target BGRA)\n", Rounds);

    /* the picture the miniport should see, and what it reports of it */
    Pix = (ULONG *)calloc(SIZE * SIZE, 4);
    Model(Pix, H->ClearColour, H->ExpectColour);
    memset(&R, 0, sizeof(R));
    w64rj_stats(H, (const UCHAR *)Pix, &R);
    R.Stage = W64RJ_S_DONE;
    ModelCrc = R.TargetCrc;
    printf("model picture: %u pixels the triangle's (%08x), %u the clear colour (%08x), %u other, %u sentinel; "
           "crc %08x\n", R.Expected, H->ExpectColour, R.Clear, H->ClearColour, R.Other, R.Sentinels, ModelCrc);
    CHECK(R.Expected == 8192 && R.Clear == SIZE * SIZE - 8192 && w64rj_passed(H, &R), "model picture");
    /* a pixel never written fails it; a target never written too */
    Pix[5] = H->Sentinel;
    w64rj_stats(H, (const UCHAR *)Pix, &R);
    CHECK(R.Sentinels == 1 && !w64rj_passed(H, &R), "a sentinel left");
    w64rj_stats(H, Cpu[2], &R);
    CHECK(R.Sentinels == SIZE * SIZE && !w64rj_passed(H, &R), "an unwritten target");

    /* the checker */
    Broken(Job, Bytes, "crc", sizeof(W64RJ_HEADER) + 4, 0x12345, W64RJ_E_CRC, 0);
    Broken(Job, Bytes, "magic", 0, 0x1234, W64RJ_E_MAGIC, 0);
    Broken(Job, Bytes, "bytes", 8, Bytes + 8, W64RJ_E_MAGIC, 0);
    Broken(Job, Bytes, "kind", offsetof(W64RJ_HEADER, Kind), 7, W64RJ_E_MAGIC, 0);
    Broken(Job, Bytes, "buffer too large", sizeof(W64RJ_HEADER), 0x4000000, W64RJ_E_BUFFER, 1);
    Broken(Job, Bytes, "stream outside", offsetof(W64RJ_HEADER, StreamOffset), 0x1FFF8, W64RJ_E_STREAM, 0);
    Broken(Job, Bytes, "stream in code", offsetof(W64RJ_HEADER, StreamBuffer), 1, W64RJ_E_STREAM, 0);
    Broken(Job, Bytes, "target too large", offsetof(W64RJ_HEADER, TargetHeight), 300, W64RJ_E_TARGET, 0);
    Broken(Job, Bytes, "heap chunk", offsetof(W64RJ_HEADER, HeapChunkBytes), 0x300000, W64RJ_E_HEAP, 0);
    Broken(Job, Bytes, "timeout", offsetof(W64RJ_HEADER, TimeoutMs), 60000, W64RJ_E_TIMEOUT, 0);
    Off = sizeof(W64RJ_HEADER) + H->Buffers * sizeof(W64RJ_BUFFER);
    Broken(Job, Bytes, "relocation outside", Off + offsetof(W64RJ_RELOC, Offset), 0x20000, W64RJ_E_RELOC, 1);
    Broken(Job, Bytes, "relocation target", Off + offsetof(W64RJ_RELOC, Target), 7, W64RJ_E_RELOC, 1);
    Broken(Job, Bytes, "relocation into code", Off + offsetof(W64RJ_RELOC, Buffer), 1, W64RJ_E_RELOC, 1);
    Off += H->Relocs * sizeof(W64RJ_RELOC);
    Broken(Job, Bytes, "record outside", Off + offsetof(W64RJ_RECORD, Offset), 0x1F000, W64RJ_E_RECORD, 1);
    Broken(Job, Bytes, "record type", Off + offsetof(W64RJ_RECORD, Type), 9, W64RJ_E_RECORD, 1);
    Broken(Job, Bytes, "record length", Off + offsetof(W64RJ_RECORD, Bytes), 0x10000, W64RJ_E_RECORD, 1);
    Broken(Job, Bytes, "counts", offsetof(W64RJ_HEADER, Relocs), 0x100000, W64RJ_E_COUNTS, 0);
    CHECK(w64rj_check(Job, Bytes - 8, &V) == W64RJ_E_MAGIC, "short job");
    CHECK(w64rj_check(Job, 16, &V) == W64RJ_E_SIZE, "tiny job");

    /* the stand-in texture pattern, as a FILL record makes it */
    {
        ULONG P0 = w64rj_pattern(0, 0, 64, 32, 5), P1 = w64rj_pattern(16, 0, 64, 32, 5),
              P2 = w64rj_pattern(63, 31, 64, 32, 5);
        CHECK(P0 == 0xFF000025u && P1 == 0xFF4000C0u && P2 == 0xFFFFFF25u, "pattern %08x %08x %08x", P0, P1, P2);
    }

    for (i = 0; i < H->Buffers; i++) {
        free(Cpu[i]);
    }
    free(Ref);
    free(Pix);
    w64gpucc_free(&Vs);
    w64gpucc_free(&Fs);
    printf("replay test: %s (%d failures); A0 expectations: %u..%u pixels %08x/%08x, the rest %08x, model crc %08x\n",
           gFails ? "FAILED" : "passed", gFails, H->ExpectLo, H->ExpectHi, H->ExpectColour, H->ExpectColour2,
           H->ClearColour, ModelCrc);
    return gFails != 0;
}

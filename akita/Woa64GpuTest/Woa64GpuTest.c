/*
 * Woa64GpuTest: a user-mode client of \\.\Woa64Gpu, for test images. A service of its own process (LocalSystem,
 * started at boot by the service control manager): it waits for the kept GPU, then compiles test shaders here, on the
 * phone, with Woa64GpuCompiler (w64gpucc) and runs them through IOCTL_W64GPU_COMPUTE:
 *   1. a store of a constant chosen at run time (so the code cannot have come from anywhere else);
 *   2. a store per invocation indexed by its global id, x * x + a constant, over 16 and then 256 workgroups;
 *   3. the driver's own hand-assembled shader;
 *   4. two clients (two handles), each with buffer objects of its own at the same GPU addresses: the shader, its
 *      descriptors and the command stream written here into them, submitted in turn (IOCTL_W64GPU_SUBMIT), each
 *      client's output read straight from its mapping; a job storing to an unmapped address ends as an access
 *      violation and the next jobs run; then a freed buffer's stream refused;
 *   5. a triangle drawn into a 256 x 256 colour buffer and its pixels counted.
 * What came back goes to C:\Data\Users\Public\Documents\Woa64Gpu.log (Device Portal's file API reads PublicDocuments).
 * Then it stops.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <windows.h>
#include <winsvc.h>
#include <winternl.h>
#include <winioctl.h>
#include <stdio.h>
#include <string.h>
#include "w64gpucc.h"
#include "w64gpu.h"

NTSYSAPI NTSTATUS NTAPI NtDelayExecution(BOOLEAN, PLARGE_INTEGER);

static SERVICE_STATUS_HANDLE gService;
static FILE *gLog;
static WCHAR gName[] = L"Woa64GpuTest";
static UCHAR gIn[sizeof(W64GPU_COMPUTE) + W64GPU_SHADER_MOST + 8];
static UCHAR gOut[sizeof(W64GPU_RESULT) + 4096];

static void SleepMs(ULONG Ms)
{
    LARGE_INTEGER T;

    T.QuadPart = -10000LL * Ms;
    (void)NtDelayExecution(FALSE, &T);
}

static void Report(DWORD State)
{
    SERVICE_STATUS S;

    memset(&S, 0, sizeof(S));
    S.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    S.dwCurrentState = State;
    (void)SetServiceStatus(gService, &S);
}

static DWORD WINAPI Control(DWORD Code, DWORD Type, LPVOID Data, LPVOID Context)
{
    (void)Type;
    (void)Data;
    (void)Context;
    return Code == SERVICE_CONTROL_INTERROGATE ? NO_ERROR : ERROR_CALL_NOT_IMPLEMENTED;
}

/* a job: Code over Groups x 1 x 1 workgroups on a buffer of OutBytes (zeroed); the buffer's words in gOut after the
 * result. TRUE if the job ran. */
static BOOL Job(HANDLE Gpu, const char *What, const void *Code, ULONG CodeBytes, const struct w64gpucc_info *Info,
                ULONG Groups, ULONG OutBytes)
{
    W64GPU_COMPUTE *J = (W64GPU_COMPUTE *)gIn;
    W64GPU_RESULT *R = (W64GPU_RESULT *)gOut;
    IO_STATUS_BLOCK Io;
    NTSTATUS Status;

    if (CodeBytes > W64GPU_SHADER_MOST || OutBytes > sizeof(gOut) - sizeof(*R)) {
        fprintf(gLog, "%s: too big (%lu bytes of code)\n", What, CodeBytes);
        return FALSE;
    }
    memset(gIn, 0, sizeof(gIn));
    memset(gOut, 0, sizeof(gOut));
    J->Version = W64GPU_VERSION;
    J->ShaderBytes = CodeBytes;
    J->InBytes = 8;
    J->OutBytes = OutBytes;
    J->Groups[0] = Groups;
    J->Groups[1] = 1;
    J->Groups[2] = 1;
    J->TimeoutMs = 1000;
    if (Info != NULL) {
        J->Preload = (ULONG)(Info->preload >> 48);
        J->WorkRegisters = Info->work_reg_count;
    }
    memcpy(J + 1, Code, CodeBytes);
    Status = NtDeviceIoControlFile(Gpu, NULL, NULL, NULL, &Io, IOCTL_W64GPU_COMPUTE, gIn,
                                   sizeof(*J) + CodeBytes + 8, gOut, sizeof(*R) + OutBytes);
    fprintf(gLog, "%s: %lu bytes of code, preload %lx, %lu groups: status %08lx, job %08lx, %lu us, word 0 %08lx\n", What, CodeBytes,
            J->Preload, Groups, (ULONG)Status, (ULONG)R->Status, R->Microseconds, *(ULONG *)(R + 1));
    return NT_SUCCESS(Status) && R->Status == 0;
}

static ULONG64 gFaultAddress;

typedef struct _CLIENT {
    HANDLE Gpu;
    W64GPU_BO Code, Data;
} CLIENT;

#define DESC_OFF    0x000u      /* shader program, +0x40 local storage, +0x80 push constants */
#define STREAM_OFF  0x400u
#define OUT_OFF     0x1000u

static NTSTATUS Ioctl(HANDLE Gpu, ULONG Code, void *In, ULONG InBytes, void *Out, ULONG OutBytes)
{
    IO_STATUS_BLOCK Io;

    return NtDeviceIoControlFile(Gpu, NULL, NULL, NULL, &Io, Code, In, InBytes, Out, OutBytes);
}

static BOOL ClientMake(CLIENT *C, OBJECT_ATTRIBUTES *Oa, const char *Who)
{
    W64GPU_BO_CREATE Make;
    IO_STATUS_BLOCK Io;
    NTSTATUS S0, S1 = -1, S2 = -1;

    memset(C, 0, sizeof(*C));
    S0 = NtCreateFile(&C->Gpu, GENERIC_READ | GENERIC_WRITE | SYNCHRONIZE, Oa, &Io, NULL, 0, 0, FILE_OPEN,
                      FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
    if (NT_SUCCESS(S0)) {
        memset(&Make, 0, sizeof(Make));
        Make.Version = W64GPU_VERSION;
        Make.Bytes = 0x1000;
        Make.Flags = W64GPU_BO_EXECUTE;
        S1 = Ioctl(C->Gpu, IOCTL_W64GPU_BO_CREATE, &Make, sizeof(Make), &C->Code, sizeof(C->Code));
        Make.Bytes = 0x10000;
        Make.Flags = 0;
        S2 = Ioctl(C->Gpu, IOCTL_W64GPU_BO_CREATE, &Make, sizeof(Make), &C->Data, sizeof(C->Data));
    } else {
        C->Gpu = NULL;
    }
    fprintf(gLog, "client %s: open %08lx, code bo %08lx at gpu %llx, data bo %08lx at gpu %llx (%lu bytes)\n", Who,
            (ULONG)S0, (ULONG)S1, C->Code.GpuVa, (ULONG)S2, C->Data.GpuVa, C->Data.Bytes);
    return NT_SUCCESS(S0) && NT_SUCCESS(S1) && NT_SUCCESS(S2);
}

/* the client's job: its shader over Groups x 1 x 1 workgroups storing into its data buffer at OUT_OFF; everything
 * the GPU reads is written here. The job's status. */
static LONG ClientRun(CLIENT *C, const char *Who, const struct w64gpucc_result *Res, ULONG Groups, ULONG64 Where)
{
    UCHAR *Data = (UCHAR *)(ULONG_PTR)C->Data.UserVa;
    ULONG *D = (ULONG *)(Data + DESC_OFF);
    ULONG64 *Cmd = (ULONG64 *)(Data + STREAM_OFF);
    ULONG64 Spd = C->Data.GpuVa + DESC_OFF, Out = Where != 0 ? Where : C->Data.GpuVa + OUT_OFF;
    W64GPU_SUBMIT Submit;
    W64GPU_RESULT R;
    NTSTATUS Status;
    ULONG N = 0, i;

    memcpy((void *)(ULONG_PTR)C->Code.UserVa, Res->code, Res->size);
    memset(Data, 0, OUT_OFF + Groups * 4);
    D[0] = 8 | 1 << 4 | (Res->info.work_reg_count <= 32 ? 2u << 30 : 0);    /* shader program: compute */
    D[1] = (ULONG)(Res->info.preload >> 48);
    D[2] = (ULONG)C->Code.GpuVa;
    D[3] = (ULONG)(C->Code.GpuVa >> 32);
    D[0x40 / 4 + 1] = 31;                                           /* local storage: none */
    D[0x80 / 4] = (ULONG)Out;                                       /* push constant 0: where to store */
    D[0x80 / 4 + 1] = (ULONG)(Out >> 32);
    Cmd[N++] = 34ULL << 56 | 1;                                     /* REQ_RESOURCE compute */
    Cmd[N++] = 28ULL << 56 | 0ULL << 32 | 3;                        /* SB_SEL_ENDPOINT 3 */
    Cmd[N++] = 28ULL << 56 | 9ULL << 32 | 0x8;                      /* SB_MASK_WAIT 0x8 */
    Cmd[N++] = 28ULL << 56 | 1ULL << 32 | 0;                        /* SB_SEL_OTHER 0 */
    Cmd[N++] = 28ULL << 56 | 2ULL << 32 | 1;                        /* SB_SEL_DEFERRED 1 */
    Cmd[N++] = 28ULL << 56 | 8ULL << 32 | 0xf0;                     /* SB_MASK_STREAM 0xf0 */
    Cmd[N++] = 2ULL << 56 | 62ULL << 48 | 0;                        /* iteration trace ids */
    Cmd[N++] = 2ULL << 56 | 63ULL << 48 | 0;
    Cmd[N++] = 1ULL << 56 | 16ULL << 48 | Spd;                      /* r16:r17 the shader program */
    Cmd[N++] = 1ULL << 56 | 24ULL << 48 | (Spd + 0x40);             /* r24:r25 the local storage */
    Cmd[N++] = 1ULL << 56 | 8ULL << 48 | (Spd + 0x80);              /* r8:r9 the push constants ... */
    Cmd[N++] = 2ULL << 56 | 9ULL << 48 | (ULONG)((Spd + 0x80) >> 32) | 1u << 24;    /* ... one of them */
    Cmd[N++] = 1ULL << 56 | 0ULL << 48 | 0;                         /* r0:r1 no resource table */
    Cmd[N++] = 2ULL << 56 | 32ULL << 48 | 0;                        /* global attribute offset */
    Cmd[N++] = 2ULL << 56 | 33ULL << 48 | 0;                        /* workgroup size 1x1x1 */
    for (i = 34; i <= 36; i++) {
        Cmd[N++] = 2ULL << 56 | (ULONG64)i << 48 | 0;               /* job offset */
    }
    Cmd[N++] = 2ULL << 56 | 37ULL << 48 | Groups;                   /* job size */
    Cmd[N++] = 2ULL << 56 | 38ULL << 48 | 1;
    Cmd[N++] = 2ULL << 56 | 39ULL << 48 | 1;
    Cmd[N++] = 4ULL << 56 | 1;                                      /* RUN_COMPUTE */
    Cmd[N++] = 3ULL << 56 | 0xffffULL << 16;                        /* WAIT on every scoreboard */
    memset(&Submit, 0, sizeof(Submit));
    memset(&R, 0, sizeof(R));
    Submit.Version = W64GPU_VERSION;
    Submit.StreamVa = C->Data.GpuVa + STREAM_OFF;
    Submit.StreamBytes = N * 8;
    Submit.TimeoutMs = 1000;
    Status = Ioctl(C->Gpu, IOCTL_W64GPU_SUBMIT, &Submit, sizeof(Submit), &R, sizeof(R));
    fprintf(gLog, "client %s: submit %lu instructions, %lu groups: status %08lx, job %08lx, %lu us\n", Who, N, Groups,
            (ULONG)Status, (ULONG)R.Status, R.Microseconds);
    if (R.Status != 0 || R.Fault != 0) {
        fprintf(gLog, "  fault %08lx at gpu %llx\n", R.Fault, R.FaultAddress);
    }
    gFaultAddress = R.FaultAddress;
    return NT_SUCCESS(Status) ? R.Status : (LONG)Status;
}

static ULONG ClientWrong(const CLIENT *C, ULONG Groups, ULONG Value)
{
    const ULONG *Words = (const ULONG *)((const UCHAR *)(ULONG_PTR)C->Data.UserVa + OUT_OFF);
    ULONG i, Bad = 0;

    for (i = 0; i < Groups; i++) {
        Bad += Words[i] != i * i + Value;
    }
    return Bad;
}

/* 4: two clients, the same GPU addresses, different pages behind them */
static ULONG TestClients(OBJECT_ATTRIBUTES *Oa, ULONG Value)
{
    struct w64gpucc_result ResA, ResB;
    CLIENT A, B;
    W64GPU_BO_FREE Free;
    ULONG Passed = 0, Round, BadA, BadB;
    LONG Sa, Sb;
    BOOL Ok;

    Ok = ClientMake(&A, Oa, "a");
    Ok = ClientMake(&B, Oa, "b") && Ok;
    if (Ok && w64gpucc_test_shader(1, Value + 0xa00, &ResA) == 0) {
        if (w64gpucc_test_shader(1, Value + 0xb00, &ResB) == 0) {
            Passed = 0x30;
            for (Round = 0; Round < 3; Round++) {
                ULONG Groups = 64u << (2 * Round);      /* 64, 256, 1024 */

                Sa = ClientRun(&A, "a", &ResA, Groups, 0);
                Sb = ClientRun(&B, "b", &ResB, Groups, 0);
                BadA = ClientWrong(&A, Groups, Value + 0xa00);  /* (after b's job: a's pages untouched by it) */
                BadB = ClientWrong(&B, Groups, Value + 0xb00);
                fprintf(gLog, "  round %lu: a %lu wrong, b %lu wrong of %lu\n", Round, BadA, BadB, Groups);
                if (Sa != 0 || BadA != 0) {
                    Passed &= ~0x10u;
                }
                if (Sb != 0 || BadB != 0) {
                    Passed &= ~0x20u;
                }
            }
            /* a's shader storing where nothing is mapped: the job ends as an access violation naming the address,
             * and both clients' buffers serve the next jobs as before */
            {
                ULONG64 Nowhere = A.Data.GpuVa + 0x40000000;

                Sa = ClientRun(&A, "a (faulting)", &ResA, 4, Nowhere);
                BadA = Sa == (LONG)0xc0000005 && gFaultAddress >= Nowhere && gFaultAddress < Nowhere + 16;
                Sa = ClientRun(&A, "a", &ResA, 256, 0);
                Sb = ClientRun(&B, "b", &ResB, 256, 0);
                if (BadA && Sa == 0 && Sb == 0 && ClientWrong(&A, 256, Value + 0xa00) == 0 &&
                    ClientWrong(&B, 256, Value + 0xb00) == 0) {
                    Passed |= 0x80;
                }
            }
            /* a's data buffer freed: its stream is no longer a's to submit; b still runs */
            Free.GpuVa = A.Data.GpuVa;
            Sa = (LONG)Ioctl(A.Gpu, IOCTL_W64GPU_BO_FREE, &Free, sizeof(Free), NULL, 0);
            {
                W64GPU_SUBMIT Submit;
                W64GPU_RESULT R;

                memset(&Submit, 0, sizeof(Submit));
                Submit.Version = W64GPU_VERSION;
                Submit.StreamVa = A.Data.GpuVa + STREAM_OFF;
                Submit.StreamBytes = 64;
                Submit.TimeoutMs = 1000;
                Sb = (LONG)Ioctl(A.Gpu, IOCTL_W64GPU_SUBMIT, &Submit, sizeof(Submit), &R, sizeof(R));
            }
            fprintf(gLog, "free a's data bo: %08lx; its stream submitted after: %08lx\n", (ULONG)Sa, (ULONG)Sb);
            if (Sa == 0 && Sb == (LONG)0xc000000d && ClientRun(&B, "b", &ResB, 16, 0) == 0 &&
                ClientWrong(&B, 16, Value + 0xb00) == 0) {
                Passed |= 0x40;
            }
            w64gpucc_free(&ResB);
        }
        w64gpucc_free(&ResA);
    }
    if (A.Gpu != NULL) {
        NtClose(A.Gpu);
    }
    if (B.Gpu != NULL) {
        NtClose(B.Gpu);
    }
    return Passed;
}


/* 5: a triangle. One client: descriptors, stream and geometry buffer in D, both shaders in X, a 256 x 256 RGBA8
 * linear colour buffer T, the driver's tiler heap. The vertex shader places three vertices by their number (no
 * buffers, viewport compiled in); the fragment shader stores one colour. Layouts: v10's descriptors and RUN_IDVS
 * register map with arch 11's scoreboard state and TILER_FLAGS2 (Mesa's genxml; AkIOS draws on this GPU the same
 * way). The pass: scoreboards, caches flushed, resources, heap set, RUN_IDVS, FINISH_TILING, RUN_FRAGMENT,
 * FINISH_FRAGMENT. Then the picture is read: clear colour outside, the shader's inside. */
#define DRAW_SIZE   256u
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
#define D_BYTES     0x20000u
#define X_FRAG      0x800u

static ULONG HierarchyMask(ULONG Levels)
{
    static const ULONG Spread[8] = { 0, 0x80, 0x82, 0xa2, 0xaa, 0xea, 0xee, 0xfe };

    /* (256 pixels: 5 levels needed, never more than the tiler has) */
    return (Levels >= 8 ? (1u << (Levels > 13 ? 13 : Levels)) - 1 : Spread[Levels]) & 0x1fff;
}

static void FauFill(ULONG *Fau, const struct w64gpucc_info *Info)
{
    ULONG i;

    for (i = 0; i < Info->fau_count && i < 64; i++) {
        Fau[i] = Info->fau[i].value;
    }
}

static ULONG TestDraw(OBJECT_ATTRIBUTES *Oa, ULONG TilerFeatures, ULONG ChunkBytes, ULONG Chunks, ULONG Vertices,
                      ULONG Passes, ULONG Bit)
{
    static const float Colour[4] = { 1.0f, 0.5f, 0.25f, 1.0f };
    const ULONG Clear = 0xff402010;                     /* R 0x10, G 0x20, B 0x40, A 0xff */
    struct w64gpucc_result Vs, Fs;
    W64GPU_BO_CREATE Make;
    W64GPU_HEAP_CREATE HeapMake;
    W64GPU_HEAP Heap;
    W64GPU_BO D, X, T;
    W64GPU_SUBMIT Submit;
    W64GPU_RESULT R;
    IO_STATUS_BLOCK Io;
    HANDLE Gpu = NULL;
    NTSTATUS S[5];
    ULONG Passed = 0, N = 0, i, Inside = 0, Outside = 0, Other = 0, Levels = (TilerFeatures >> 8) & 0xf, Pass, Good = 0;
    ULONG *W, VsFau, FsFau;
    ULONG64 *Cmd, Dv;
    const ULONG *Pixels;
    UCHAR *Dp;

    if (w64gpucc_test_draw(DRAW_SIZE, Colour, &Vs, &Fs) != 0) {
        fprintf(gLog, "draw: the shaders did not compile\n");
        return 0;
    }
    fprintf(gLog, "draw: vs %lu bytes (idvs %u, secondary %u, regs %u, preload %llx, fau %u), fs %lu bytes (regs %u, "
            "preload %llx, fau %u); tiler features %08lx\n", (ULONG)Vs.size, Vs.info.vs_idvs,
            Vs.info.vs_secondary_enable, Vs.info.work_reg_count, Vs.info.preload, Vs.info.fau_count, (ULONG)Fs.size,
            Fs.info.work_reg_count, Fs.info.preload, Fs.info.fau_count, TilerFeatures);
    memset(S, 0xff, sizeof(S));
    S[0] = NtCreateFile(&Gpu, GENERIC_READ | GENERIC_WRITE | SYNCHRONIZE, Oa, &Io, NULL, 0, 0, FILE_OPEN,
                        FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
    if (NT_SUCCESS(S[0])) {
        memset(&Make, 0, sizeof(Make));
        Make.Version = W64GPU_VERSION;
        Make.Bytes = D_BYTES;
        S[1] = Ioctl(Gpu, IOCTL_W64GPU_BO_CREATE, &Make, sizeof(Make), &D, sizeof(D));
        Make.Bytes = 0x1000;
        Make.Flags = W64GPU_BO_EXECUTE;
        S[2] = Ioctl(Gpu, IOCTL_W64GPU_BO_CREATE, &Make, sizeof(Make), &X, sizeof(X));
        Make.Bytes = DRAW_SIZE * DRAW_SIZE * 4;
        Make.Flags = 0;
        S[3] = Ioctl(Gpu, IOCTL_W64GPU_BO_CREATE, &Make, sizeof(Make), &T, sizeof(T));
        memset(&HeapMake, 0, sizeof(HeapMake));
        HeapMake.Version = W64GPU_VERSION;
        HeapMake.ChunkBytes = ChunkBytes;
        HeapMake.Chunks = Chunks;
        S[4] = Ioctl(Gpu, IOCTL_W64GPU_HEAP, &HeapMake, sizeof(HeapMake), &Heap, sizeof(Heap));
    } else {
        Gpu = NULL;
    }
    fprintf(gLog, "draw: open %08lx, bos %08lx %08lx %08lx, heap %08lx (context %llx, chunk %llx, %lu x %lu)\n",
            (ULONG)S[0], (ULONG)S[1], (ULONG)S[2], (ULONG)S[3], (ULONG)S[4], Heap.ContextVa, Heap.FirstChunkVa,
            Heap.Chunks, Heap.ChunkBytes);
    if (!NT_SUCCESS(S[0]) || !NT_SUCCESS(S[1]) || !NT_SUCCESS(S[2]) || !NT_SUCCESS(S[3]) || !NT_SUCCESS(S[4]) ||
        Vs.size > X_FRAG || Fs.size > 0x1000 - X_FRAG || Vs.info.vs_secondary_enable || Vs.info.tls_size != 0 ||
        Fs.info.tls_size != 0) {
        goto Done;
    }
    Dp = (UCHAR *)(ULONG_PTR)D.UserVa;
    Dv = D.GpuVa;
    memcpy((UCHAR *)(ULONG_PTR)X.UserVa, Vs.code, Vs.size);
    memcpy((UCHAR *)(ULONG_PTR)X.UserVa + X_FRAG, Fs.code, Fs.size);

    /* the tiler heap descriptor: a buffer of type tiler heap, the chunk's size, the head chunk, past its header, its end */
    W = (ULONG *)(Dp + D_HEAP);
    W[0] = 0x29;
    W[1] = Heap.ChunkBytes;
    *(ULONG64 *)&W[2] = Heap.FirstChunkVa;
    *(ULONG64 *)&W[4] = Heap.FirstChunkVa + 64;
    *(ULONG64 *)&W[6] = Heap.FirstChunkVa + Heap.ChunkBytes;
    /* the sample positions: the pixel's centre */
    W = (ULONG *)(Dp + D_SAMPLES);
    W[0] = 0x00800080;
    W[32] = 0x00800080;
    /* the framebuffer descriptor, its one render target after it */
    W = (ULONG *)(Dp + D_FBD);
    *(ULONG64 *)&W[4] = Dv + D_SAMPLES;
    W[8] = (DRAW_SIZE - 1) | (DRAW_SIZE - 1) << 16;
    W[10] = (DRAW_SIZE - 1) | (DRAW_SIZE - 1) << 16;
    W[11] = 0x0100d080;             /* one sample, tie-break 2, tiles of 16, first provoking, one target, 1 KiB a tile */
    W[12] = 0x20000000;             /* empty tiles written (the clear colour) */
    *(ULONG64 *)&W[14] = Dv + D_TILER;
    W = (ULONG *)(Dp + D_RT);
    W[0] = 0x04000000;              /* internal format RGBA8 */
    W[1] = 0x86880299;              /* written, RGBA8, linear, identity swizzle, clean tiles written */
    *(ULONG64 *)&W[8] = T.GpuVa;
    W[10] = DRAW_SIZE * 4;
    W[11] = DRAW_SIZE * DRAW_SIZE * 4;
    W[12] = W[13] = W[14] = W[15] = Clear;
    /* blend: opaque replace; depth/stencil: all pass, nothing written; local storage: none */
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
    /* the shader programs */
    W = (ULONG *)(Dp + D_SPD_POS);
    W[0] = 8 | 3u << 4 | (Vs.info.work_reg_count <= 32 ? 2u << 30 : 0);
    W[1] = (ULONG)(Vs.info.preload >> 48);
    *(ULONG64 *)&W[2] = X.GpuVa;
    W = (ULONG *)(Dp + D_SPD_FRAG);
    W[0] = 8 | 2u << 4 | (Fs.info.work_reg_count <= 32 ? 2u << 30 : 0);
    W[1] = (ULONG)(Fs.info.preload >> 48);
    *(ULONG64 *)&W[2] = X.GpuVa + X_FRAG;
    /* the compiler's constants (a pair of words at least, so the pointers are real ones) */
    FauFill((ULONG *)(Dp + D_FAU_VS), &Vs.info);
    FauFill((ULONG *)(Dp + D_FAU_FS), &Fs.info);
    VsFau = Vs.info.fau_count < 2 ? 1 : (Vs.info.fau_count + 1) / 2;
    FsFau = Fs.info.fau_count < 2 ? 1 : (Fs.info.fau_count + 1) / 2;

#define MOVE48(r, v) (1ULL << 56 | (ULONG64)(r) << 48 | ((ULONG64)(v) & 0xffffffffffffULL))
#define MOVE32(r, v) (2ULL << 56 | (ULONG64)(r) << 48 | (ULONG)(v))
#define STATE(s, v)  (28ULL << 56 | (ULONG64)(s) << 32 | (ULONG)(v))
#define WAIT_ALL     (3ULL << 56 | 0xffffULL << 16)
    Cmd = (ULONG64 *)(Dp + D_STREAM);
    Cmd[N++] = 34ULL << 56 | 0xf;                           /* REQ_RESOURCE compute, fragment, tiler, IDVS */
    Cmd[N++] = STATE(0, 3);                                 /* scoreboards, as the compute jobs' */
    Cmd[N++] = STATE(9, 0x8);
    Cmd[N++] = STATE(1, 0);
    Cmd[N++] = STATE(2, 1);
    Cmd[N++] = STATE(8, 0xf0);
    Cmd[N++] = MOVE32(74, 0);                               /* what was just written here seen: L2 and LSC cleaned, */
    Cmd[N++] = 36ULL << 56 | 74ULL << 40 | 2ULL << 8 | 1ULL << 4 | 1;  /* the others invalidated */
    Cmd[N++] = WAIT_ALL;
    Cmd[N++] = MOVE48(0, Heap.ContextVa);                   /* the queue's tiler heap */
    Cmd[N++] = 48ULL << 56;                                 /* HEAP_SET r0 */
    Cmd[N++] = MOVE48(0, 0);                                /* no resource tables */
    Cmd[N++] = MOVE48(4, 0);
    Cmd[N++] = MOVE48(8, Dv + D_FAU_VS);
    Cmd[N++] = MOVE32(9, (ULONG)((Dv + D_FAU_VS) >> 32) | VsFau << 24);
    Cmd[N++] = MOVE48(12, Dv + D_FAU_FS);
    Cmd[N++] = MOVE32(13, (ULONG)((Dv + D_FAU_FS) >> 32) | FsFau << 24);
    Cmd[N++] = MOVE48(16, Dv + D_SPD_POS);
    Cmd[N++] = MOVE48(18, 0);                               /* no varying shader */
    Cmd[N++] = MOVE48(20, Dv + D_SPD_FRAG);
    Cmd[N++] = MOVE48(24, Dv + D_TLS);
    Cmd[N++] = MOVE32(32, 0);                               /* global attribute offset */
    Cmd[N++] = MOVE32(33, Vertices);                        /* the vertices: every three one triangle */
    Cmd[N++] = MOVE32(34, 1);                               /* one instance */
    Cmd[N++] = MOVE32(35, 0);
    Cmd[N++] = MOVE32(36, 0);
    Cmd[N++] = MOVE32(37, 0);
    Cmd[N++] = MOVE32(38, 0x03001000);                      /* DCD2: target 0 written, no stencil or depth read */
    Cmd[N++] = MOVE32(39, 0);
    Cmd[N++] = MOVE48(40, Dv + D_TILER);
    Cmd[N++] = MOVE32(42, 0);                               /* scissor: all of it */
    Cmd[N++] = MOVE32(43, (DRAW_SIZE - 1) | (DRAW_SIZE - 1) << 16);
    Cmd[N++] = MOVE32(44, 0x00000000);                      /* depth clamps 0.0 and 1.0 */
    Cmd[N++] = MOVE32(45, 0x3f800000);
    Cmd[N++] = MOVE48(46, 0);                               /* no occlusion query */
    Cmd[N++] = MOVE32(48, 0);                               /* no varyings */
    Cmd[N++] = MOVE48(50, (Dv + D_BLEND) | 1);              /* one blend descriptor */
    Cmd[N++] = MOVE48(52, Dv + D_ZSD);
    Cmd[N++] = MOVE48(54, 0);                               /* no index buffer */
    Cmd[N++] = MOVE32(56, 0x00400008);                      /* triangles, the basic position FIFO */
    Cmd[N++] = MOVE32(57, 0x04800000);                      /* DCD0: scissor to bounding box, zero areas culled */
    Cmd[N++] = MOVE32(58, 0x0001ffff);                      /* DCD1: every sample, target 0 */
    Cmd[N++] = MOVE32(60, 0x3f800000);                      /* primitive size 1.0 */
    Cmd[N++] = MOVE32(61, 0);                               /* tiler flags 2 */
    Cmd[N++] = MOVE32(62, 0);
    Cmd[N++] = MOVE32(63, 0);
    Cmd[N++] = 49ULL << 56;                                 /* HEAP_OPERATION vertex/tiler started */
    Cmd[N++] = 6ULL << 56 | 1ULL << 33 | 1ULL << 38;        /* RUN_IDVS: malloc, the fragment's own tables */
    Cmd[N++] = WAIT_ALL;
    Cmd[N++] = 9ULL << 56;                                  /* FINISH_TILING */
    Cmd[N++] = WAIT_ALL;
    Cmd[N++] = 49ULL << 56 | 1ULL << 32;                    /* HEAP_OPERATION vertex/tiler completed */
    Cmd[N++] = WAIT_ALL;
    Cmd[N++] = MOVE48(40, (Dv + D_FBD) | 1);                /* the framebuffer (one target) */
    Cmd[N++] = MOVE32(42, 0);
    Cmd[N++] = MOVE32(43, (DRAW_SIZE - 1) | (DRAW_SIZE - 1) << 16);
    Cmd[N++] = MOVE48(44, 0);                               /* no tile enable map */
    Cmd[N++] = MOVE32(46, 0);
    Cmd[N++] = 7ULL << 56;                                  /* RUN_FRAGMENT */
    Cmd[N++] = WAIT_ALL;
    Cmd[N++] = MOVE48(74, Dv + D_TILER);                    /* the pass's chunks given back: the tiler context's */
    Cmd[N++] = 20ULL << 56 | 70ULL << 48 | 74ULL << 40 | 0xfULL << 16 | 40;    /* completed top and bottom */
    Cmd[N++] = WAIT_ALL;
    Cmd[N++] = 11ULL << 56 | 70ULL << 40 | 72ULL << 32 | 1; /* FINISH_FRAGMENT */
    Cmd[N++] = WAIT_ALL;

  for (Pass = 0; Pass < Passes; Pass++) {
    /* each pass: the tiler context afresh, the picture neither colour (a pixel never written shows) */
    Inside = Outside = Other = 0;
    memset((void *)(ULONG_PTR)T.UserVa, 0x55, DRAW_SIZE * DRAW_SIZE * 4);
    W = (ULONG *)(Dp + D_TILER);
    memset(W, 0, 0x80);
    W[2] = HierarchyMask(Levels) | 1u << 17 | 1u << 18;     /* sample test off, first provoking vertex */
    W[3] = (DRAW_SIZE - 1) | (DRAW_SIZE - 1) << 16;
    *(ULONG64 *)&W[6] = Dv + D_HEAP;
    *(ULONG64 *)&W[8] = (Dv + D_GEOMETRY) | (0x10000 >> 12);
    memset(&Submit, 0, sizeof(Submit));
    memset(&R, 0, sizeof(R));
    Submit.Version = W64GPU_VERSION;
    Submit.StreamVa = Dv + D_STREAM;
    Submit.StreamBytes = N * 8;
    Submit.TimeoutMs = 2000;
    S[0] = Ioctl(Gpu, IOCTL_W64GPU_SUBMIT, &Submit, sizeof(Submit), &R, sizeof(R));
    if (Pass == 0 || R.Status != 0)
    fprintf(gLog, "draw: submit %lu instructions: status %08lx, job %08lx, %lu us, fault %08lx at %llx, extract %lu\n", N,
            (ULONG)S[0], (ULONG)R.Status, R.Microseconds, R.Fault, R.FaultAddress, R.Extract);
    W = (ULONG *)(Dp + D_TILER);
    if (Pass == 0)
    fprintf(gLog, "draw: tiler context after: polygon list %08lx%08lx, completed top %08lx%08lx bottom %08lx%08lx\n",
            W[1], W[0], W[11], W[10], W[13], W[12]);
    /* the picture: every pixel the clear colour or the shader's (1, 0.5, 0.25, 1 -> ff 80 40 ff, the middle one
     * 7f or 80); the triangle (64,192) (192,192) (128,64) covers 8192 pixels */
    Pixels = (const ULONG *)(ULONG_PTR)T.UserVa;
    for (i = 0; i < DRAW_SIZE * DRAW_SIZE; i++) {
        ULONG P = Pixels[i];

        if (P == Clear) {
            Outside++;
        } else if (P == 0xff4080ff || P == 0xff407fff) {
            Inside++;
        } else {
            Other++;
        }
    }
    fprintf(gLog, "draw: pass %lu, %lu us: %lu pixels the triangle's, %lu the clear colour, %lu neither\n", Pass,
            R.Microseconds, Inside, Outside, Other);
    if (NT_SUCCESS(S[0]) && R.Status == 0 && Other == 0 && Inside > 7900 && Inside < 8500 && Pixels[0] == Clear &&
        Pixels[128 * DRAW_SIZE + 128] != Clear) {
        Good++;
    }
    if (Pass == 0)
    fprintf(gLog, "draw: corner %08lx, centre %08lx, "
            "(128,70) %08lx, (128,60) %08lx, (70,190) %08lx, (60,190) %08lx\n", Pixels[0],
            Pixels[128 * DRAW_SIZE + 128], Pixels[70 * DRAW_SIZE + 128], Pixels[60 * DRAW_SIZE + 128],
            Pixels[190 * DRAW_SIZE + 70], Pixels[190 * DRAW_SIZE + 60]);
    for (i = 32; i < DRAW_SIZE && Pass == 0 && Vertices == 3; i += 16) {
        /* a row every 16: where the triangle's pixels begin and how many there are */
        ULONG X0 = DRAW_SIZE, Count = 0, Xi;

        for (Xi = 0; Xi < DRAW_SIZE; Xi++) {
            if (Pixels[i * DRAW_SIZE + Xi] != Clear) {
                Count++;
                if (X0 == DRAW_SIZE) {
                    X0 = Xi;
                }
            }
        }
        if (Count != 0) {
            fprintf(gLog, "  row %lu: %lu pixels from x %lu\n", i, Count, X0);
        }
    }
  }
    fprintf(gLog, "draw: %lu of %lu passes right (%lu vertices, heap %lu x %lu)\n", Good, Passes, Vertices, Chunks,
            ChunkBytes);
    if (Good == Passes) {
        Passed = Bit;
    }
Done:
    w64gpucc_free(&Vs);
    w64gpucc_free(&Fs);
    if (Gpu != NULL) {
        NtClose(Gpu);
    }
    return Passed;
}

static void Test(void)
{
    /* the driver's own shader (Mesa's Valhall assembler): stores 0x600df00d at the data buffer's start */
    static const UCHAR Shader[32] = {
        0x80, 0x00, 0x00, 0x00, 0x00, 0xc2, 0x91, 0x00, 0x81, 0x00, 0x00, 0x00, 0x00, 0xc3, 0x91, 0x00,
        0xc0, 0x0d, 0xf0, 0x0d, 0x60, 0xc0, 0x10, 0x01, 0x42, 0x00, 0x00, 0x18, 0x02, 0x40, 0x61, 0x78,
    };
    const ULONG *Words = (const ULONG *)(gOut + sizeof(W64GPU_RESULT));
    struct w64gpucc_result Res;
    W64GPU_INFO Info;
    IO_STATUS_BLOCK Io;
    UNICODE_STRING Name;
    OBJECT_ATTRIBUTES Oa;
    LARGE_INTEGER T0, T1, Freq;
    NTSTATUS Status = 0;
    HANDLE Gpu = NULL;
    ULONG Try, Value, i, Bad, Passed = 0, Groups;

    memset(&Info, 0, sizeof(Info));
    RtlInitUnicodeString(&Name, L"\\??\\Woa64Gpu");
    InitializeObjectAttributes(&Oa, &Name, OBJ_CASE_INSENSITIVE, NULL, NULL);
    /* the driver's run takes its time after boot (the firmware is read from Android's vendor partition) */
    for (Try = 0; Try < 90; Try++) {
        if (Gpu == NULL) {
            Status = NtCreateFile(&Gpu, GENERIC_READ | GENERIC_WRITE | SYNCHRONIZE, &Oa, &Io, NULL, 0, 0, FILE_OPEN,
                                  FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
            if (!NT_SUCCESS(Status)) {
                Gpu = NULL;
            }
        }
        if (Gpu != NULL) {
            Status = NtDeviceIoControlFile(Gpu, NULL, NULL, NULL, &Io, IOCTL_W64GPU_INFO, NULL, 0, &Info, sizeof(Info));
            if (NT_SUCCESS(Status) && Info.Ready) {
                break;
            }
        }
        SleepMs(2000);
    }
    fprintf(gLog, "open: %lu tries, status %08lx, gpu id %08lx, glb %08lx, jobs %lu, restarts %lu\n", Try, (ULONG)Status,
            Info.GpuId, Info.GlbVersion, Info.Jobs, Info.Restarts);
    if (Gpu == NULL || !NT_SUCCESS(Status) || !Info.Ready) {
        return;
    }
    QueryPerformanceFrequency(&Freq);
    QueryPerformanceCounter(&T0);
    Value = 0xc0de0000u | (T0.LowPart & 0xffff);    /* (a constant no shader built elsewhere could hold) */
    if (w64gpucc_init() != 0) {
        fprintf(gLog, "w64gpucc_init failed\n");
        NtClose(Gpu);
        return;
    }

    /* 1: a constant store, compiled here */
    QueryPerformanceCounter(&T0);
    i = (ULONG)w64gpucc_test_shader(0, Value, &Res);
    QueryPerformanceCounter(&T1);
    fprintf(gLog, "compile 1: result %lu, %lu us\n", i, (ULONG)((T1.QuadPart - T0.QuadPart) * 1000000 / Freq.QuadPart));
    if (i == 0) {
        w64gpucc_disassemble(gLog, Res.code, Res.size);
        if (Job(Gpu, "job 1 (constant)", Res.code, (ULONG)Res.size, &Res.info, 1, 16) && Words[0] == Value) {
            Passed |= 1;
        }
        fprintf(gLog, "  expected %08lx\n", Value);
        w64gpucc_free(&Res);
    }

    /* 2: a store per invocation, compiled here: 16 and 256 workgroups */
    QueryPerformanceCounter(&T0);
    i = (ULONG)w64gpucc_test_shader(1, Value, &Res);
    QueryPerformanceCounter(&T1);
    fprintf(gLog, "compile 2: result %lu, %lu us\n", i, (ULONG)((T1.QuadPart - T0.QuadPart) * 1000000 / Freq.QuadPart));
    if (i == 0) {
        w64gpucc_disassemble(gLog, Res.code, Res.size);
        for (Groups = 16; Groups <= 256; Groups *= 16) {
            Bad = Groups;
            if (Job(Gpu, "job 2 (indexed)", Res.code, (ULONG)Res.size, &Res.info, Groups, Groups * 4)) {
                for (Bad = 0, i = 0; i < Groups; i++) {
                    Bad += Words[i] != i * i + Value;
                }
            }
            fprintf(gLog, "  %lu of %lu words wrong; words 1..3 %08lx %08lx %08lx\n", Bad, Groups, Words[1], Words[2],
                    Words[3]);
            if (Bad == 0) {
                Passed |= Groups == 16 ? 2 : 4;
            }
        }
        w64gpucc_free(&Res);
    }
    Passed |= TestClients(&Oa, Value);
    Passed |= TestDraw(&Oa, Info.TilerFeatures, 0x200000, 2, 3, 8, 0x300);         /* one triangle, eight passes */
    Passed |= TestDraw(&Oa, Info.TilerFeatures, 0x20000, 1, 3 * 20000, 2, 0x400);  /* 20000 of them, a small heap */
    {
        W64GPU_INFO After;

        memset(&After, 0, sizeof(After));
        (void)Ioctl(Gpu, IOCTL_W64GPU_INFO, NULL, 0, &After, sizeof(After));
        fprintf(gLog, "heap chunks given during passes: %lu; restarts %lu\n", After.HeapGrows, After.Restarts);
    }
    w64gpucc_finish();

    /* 3: the hand-assembled shader (the driver's own regions again, after the clients') */
    if (Job(Gpu, "job 3 (hand-assembled)", Shader, sizeof(Shader), NULL, 1, 16) && Words[0] == 0x600df00d) {
        Passed |= 8;
    }
    fprintf(gLog, "passed: %lx of 7ff\n", Passed);

    /* the verdict where the monitor's trace has it too: a last job whose word is 0x7e570000 | Passed (the driver
     * traces a user-mode job's first word) */
    if (w64gpucc_init() == 0) {
        if (w64gpucc_test_shader(0, 0x7e570000u | Passed, &Res) == 0) {
            (void)Job(Gpu, "verdict", Res.code, (ULONG)Res.size, &Res.info, 1, 16);
            w64gpucc_free(&Res);
        }
        w64gpucc_finish();
    }
    NtClose(Gpu);
}

static VOID WINAPI ServiceMain(DWORD Argc, LPWSTR *Argv)
{
    (void)Argc;
    (void)Argv;
    gService = RegisterServiceCtrlHandlerExW(gName, Control, NULL);
    if (gService == NULL) {
        return;
    }
    Report(SERVICE_RUNNING);
    gLog = fopen("C:\\Data\\Users\\Public\\Documents\\Woa64Gpu.log", "w");
    if (gLog == NULL) {
        gLog = fopen("NUL", "w");
    }
    if (gLog != NULL) {
        fprintf(gLog, "Woa64GpuTest\n");
        Test();
        fclose(gLog);
    }
    Report(SERVICE_STOPPED);
}

int main(void)
{
    static SERVICE_TABLE_ENTRYW Table[] = { { gName, ServiceMain }, { NULL, NULL } };

    (void)StartServiceCtrlDispatcherW(Table);
    return 0;
}

/*
 * observe_test.c: host test of Woa64GpuUmd's stage-2 observers (observe.c) as the DLL runs them: every call goes
 * through census.c's thunks (thunks.S) on aarch64 Linux under qemu-aarch64, so the observers see the arguments and
 * frame records the thunks save. The compile thread runs with a fake compile (shader.c has its own native test).
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 *  1. shadow objects: threads creating, viewing and destroying resources at once, handles reused as a runtime does;
 *     every live handle must map to its own id, ids never repeat, nothing may leak;
 *  2. replay state: a scripted sequence of state setters and draws, the state checked at each draw against what
 *     the script set, the captured frame checked event by event, the report written for census.py;
 *  3. the compile thread: queued, compiled, a thread that ends (its stack spent) replaced, the budget kept;
 *  4. a report cut to a small buffer stays well-formed;
 *  5. the replay's capture (step A1): shadows of what the process gives the rasterizer (initial data, a Map seen
 *     after it returns and copied at its Unmap, UpdateSubresourceUP whole and in a box, CopyRegion with its box on
 *     the stack, Copy), the frame after the arming one captured draw by draw with a snapshot per resource version,
 *     the compiled shaders' sources kept for the build, the miniport told which frame it was;
 *  7. ("kept") the generations of the targets kept between jobs, over frames captured and not.
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <semaphore.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "w64umd.h"
#include "w64cap.h"

#define IFACE       0x000B0023u
#define DEV_SLOTS   174u

static int gFail;
#define CHECK(c, ...) do { if (!(c)) { gFail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__);   \
                                        printf("\n"); } } while (0)

typedef ULONG64 (*FN)(ULONG64, ULONG64, ULONG64, ULONG64, ULONG64, ULONG64, ULONG64, ULONG64);

static ULONG64 Fake(ULONG64 a0, ULONG64 a1, ULONG64 a2, ULONG64 a3, ULONG64 a4, ULONG64 a5, ULONG64 a6, ULONG64 a7)
{
    (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6; (void)a7;
    return 0;
}

static void *gTable[DEV_SLOTS], *gDxgi[W64U_DXGI_WRAP];

/* the rasterizer's Map: hands out gMapMem (rows of 1024 bytes) */
static UCHAR gMapMem[4096 * 4];
static int gMaps;
static UCHAR Pix[32 * 16 * 4];          /* the texture box UpdateSubresourceUP writes */

static ULONG64 FakeMap(ULONG64 a0, ULONG64 a1, ULONG64 a2, ULONG64 a3, ULONG64 a4, ULONG64 a5, ULONG64 a6, ULONG64 a7)
{
    W64D_MAPPED *m = (W64D_MAPPED *)(uintptr_t)a5;

    (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a6; (void)a7;
    m->pData = gMapMem;
    m->RowPitch = 1024;
    m->DepthPitch = 0;
    gMaps++;
    return 0;
}

typedef ULONG64 (*FN9)(ULONG64, ULONG64, ULONG64, ULONG64, ULONG64, ULONG64, ULONG64, ULONG64, ULONG64);

#define CALL(slot, ...) ((FN)gTable[slot])(__VA_ARGS__)
#define CALL8(slot, a0, a1, a2, a3, a4, a5, a6, a7) ((FN)gTable[slot])((ULONG64)(uintptr_t)(a0), (ULONG64)(uintptr_t)(a1), \
    (ULONG64)(uintptr_t)(a2), (ULONG64)(uintptr_t)(a3), (ULONG64)(uintptr_t)(a4), (ULONG64)(uintptr_t)(a5),            \
    (ULONG64)(uintptr_t)(a6), (ULONG64)(uintptr_t)(a7))
#define C(slot, a0, a1, a2, a3) CALL8(slot, a0, a1, a2, a3, 0, 0, 0, 0)

/* -------------------------------------------------------------------------------------------------------------- */
/* the platforms                                                                                                   */

static pthread_mutex_t gMutex = PTHREAD_MUTEX_INITIALIZER;
static ULONG64 gNow = 100000;
static int gReports;
static UCHAR gLastReport[W64UMD_REPORT_MAX];
static ULONG gLastReportSize;

static ULONG64 Ticks(void) { return __atomic_load_n(&gNow, __ATOMIC_RELAXED); }
static void Lock(void) { pthread_mutex_lock(&gMutex); }
static void Unlock(void) { pthread_mutex_unlock(&gMutex); }
static void Send(const W64U_DEVREC *Dev, W64UMD_CENSUS *C) { (void)Dev; (void)C; }
static void SendReport(const W64U_DEVREC *Dev)
{
    (void)Dev;
    gLastReportSize = w64u_report(gLastReport, sizeof(gLastReport));
    gReports++;
}

static const W64U_PLATFORM gPlatform = { Ticks, Lock, Unlock, Send, w64u_observe, SendReport, w64u_wants_after,
                                         w64u_observe_after };

static sem_t gWake;
static int gCompiles, gStops, gThreads;

static ULONG64 Micros(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (ULONG64)t.tv_sec * 1000000 + (ULONG64)t.tv_nsec / 1000;
}

static void *Alloc(size_t n) { return calloc(1, n); }
static void Free(void *p) { free(p); }
static void *WorkerMain(void *p) { (void)p; __atomic_add_fetch(&gThreads, 1, __ATOMIC_RELAXED); w64u_worker(); return NULL; }

static int StartWorker(void)
{
    pthread_t t;

    if (pthread_create(&t, NULL, WorkerMain, NULL) != 0) {
        return -1;
    }
    pthread_detach(t);
    return 0;
}

static void Wake(void) { sem_post(&gWake); }
static void Wait(void) { sem_wait(&gWake); }

/* the fake compile: a shader whose second token is 0x99 (its length) "overflows the stack": the thread ends */
static int Compile(const W64U_JOB *j, W64U_CRESULT *Out)
{
    usleep(200);
    __atomic_add_fetch(&gCompiles, 1, __ATOMIC_RELAXED);
    if (j->Tokens == 0x99) {
        __atomic_add_fetch(&gStops, 1, __ATOMIC_RELAXED);
        Out->Status = W64UMD_C_EXCEPTION;
        Out->Detail = 0xC00000FD;
        strcpy(Out->Message, "stack overflow");
        return 1;
    }
    Out->Status = W64UMD_C_OK;
    Out->OutBytes = j->Tokens * 4;
    Out->Instructions = j->Tokens;
    Out->DxbcInstructions = j->Inputs * 16 + j->Outputs;  /* to check the signatures arrived */
    return 0;
}

static int ModuleOf(ULONG64 a, char Name[32], ULONG64 *Base, ULONG *Size)
{
    (void)a;
    strcpy(Name, "observe_test");
    *Base = 0;
    *Size = 0xFFFFFFFF;
    return 1;
}

static __thread ULONG64 tLo, tHi;
static int FrameOk(ULONG64 Fp)
{
    if (tHi == 0) {
        pthread_attr_t a;
        void *Addr;
        size_t Size;
        pthread_getattr_np(pthread_self(), &a);
        pthread_attr_getstack(&a, &Addr, &Size);
        pthread_attr_destroy(&a);
        tLo = (ULONG64)(uintptr_t)Addr;
        tHi = tLo + Size;
    }
    return Fp != 0 && (Fp & 7) == 0 && Fp >= tLo && Fp + 16 <= tHi;
}

/* -------------------------------------------------------------------------------------------------------------- */
/* 1: shadow objects under threads                                                                                 */

#define THREADS 6
#define ROUNDS  3000
static char gDevA[64], gDevB[64];

static void *Churn(void *p)
{
    long t = (long)p;
    void *Res[8], *Srv[8];
    ULONG Ids[8], i, r, k;
    W64D_MIPINFO Mip = { 64, 32, 1, 0, 0, 0 };
    W64D_CREATERESOURCE Cr;
    W64D_CREATEVIEW Cv;

    for (k = 0; k < 8; k++) {
        Res[k] = malloc(48);
        Srv[k] = malloc(48);
        Ids[k] = 0;
    }
    memset(&Cr, 0, sizeof(Cr));
    Cr.pMipInfoList = &Mip;
    Cr.ResourceDimension = 3;
    Cr.Usage = 0;
    Cr.BindFlags = 8;
    Cr.Format = 28 + (ULONG)(t & 1);
    Cr.SampleCount = 1;
    Cr.MipLevels = 1;
    Cr.ArraySize = 1;
    memset(&Cv, 0, sizeof(Cv));
    for (r = 0; r < ROUNDS; r++) {
        k = r % 8;
        if (Ids[k] != 0) {
            C(W64D_DESTROY_SRV, gDevA, Srv[k], 0, 0);
            C(W64D_DESTROY_RESOURCE, gDevA, Res[k], 0, 0);
            CHECK(w64u_object_id(Res[k]) == 0, "destroyed resource still known");
        }
        /* the runtime reuses its memory: same handle, new object */
        C(W64D_CREATE_RESOURCE, gDevA, &Cr, Res[k], 0);
        i = w64u_object_id(Res[k]);
        CHECK(i != 0 && i != Ids[k], "thread %ld round %u: id %u after %u", t, r, i, Ids[k]);
        Ids[k] = i;
        Cv.hDrvResource = Res[k];
        Cv.Format = 0;
        Cv.ResourceDimension = 3;
        C(W64D_CREATE_SRV, gDevA, &Cv, Srv[k], 0);
        CHECK(w64u_object_id(Srv[k]) > i, "view id");
    }
    for (k = 0; k < 8; k++) {
        C(W64D_DESTROY_SRV, gDevA, Srv[k], 0, 0);
        C(W64D_DESTROY_RESOURCE, gDevA, Res[k], 0, 0);
        free(Res[k]);
        free(Srv[k]);
    }
    return NULL;
}

/* -------------------------------------------------------------------------------------------------------------- */
/* report helpers                                                                                                  */

static const void *FindSection(const UCHAR *R, USHORT Type, ULONG *Count)
{
    const W64UMD_REPORT *h = (const W64UMD_REPORT *)R;
    ULONG at = sizeof(*h), i;

    for (i = 0; i < h->Sections; i++) {
        const W64UMD_SECTION *s = (const W64UMD_SECTION *)(R + at);
        if (at + sizeof(*s) + s->Bytes > h->Size) {
            return NULL;
        }
        if (s->Type == Type) {
            *Count = s->Count;
            return s + 1;
        }
        at += sizeof(*s) + s->Bytes;
    }
    *Count = 0;
    return NULL;
}

static int WellFormed(const UCHAR *R, ULONG Size)
{
    const W64UMD_REPORT *h = (const W64UMD_REPORT *)R;
    ULONG at = sizeof(*h), i;

    if (Size < sizeof(*h) || h->Magic != W64UMD_REPORT_MAGIC || h->Size != Size) {
        return 0;
    }
    for (i = 0; i < h->Sections; i++) {
        const W64UMD_SECTION *s = (const W64UMD_SECTION *)(R + at);
        if (at + sizeof(*s) > Size || at + sizeof(*s) + s->Bytes > Size) {
            return 0;
        }
        at += sizeof(*s) + s->Bytes;
    }
    return at == Size;
}

/* -------------------------------------------------------------------------------------------------------------- */

/* the replay (stage 3 step A): the clock it is armed by and a stand-in for the job's build */
static volatile ULONG64 gUptime;
static int gBuilds;

static ULONG64 UptimeMs(void)
{
    return gUptime;
}

/* what the build saw of the capture (it is freed after the build) */
static struct {
    ULONG Draws, Snaps, Frame, NShader, Shaders, NBlend, NLayout, Kind[4], Vb[4], Cb[4], Srv[4], Ib[4], RtId[4], A[4];
    W64C_SNAP Snap[16];
    UCHAR Data[16][64];
    UCHAR Row[16][16];
    W64C_DRAW D1;
} gSeen;
static ULONG gMarkFrame = 0xFFFFFFFF;
static int gMarks;

static ULONG Build(const W64U_CAPTURE *Cap, void *Out, ULONG Size, ULONG *Why)
{
    ULONG i;

    __atomic_add_fetch(&gBuilds, 1, __ATOMIC_RELAXED);
    gSeen.Draws = Cap->Draws;
    gSeen.Snaps = Cap->Snaps;
    gSeen.Frame = Cap->Frame;
    gSeen.NShader = Cap->NShader;
    gSeen.NBlend = Cap->NBlend;
    gSeen.NLayout = Cap->NLayout;
    for (i = 0; i < Cap->NShader; i++) {
        gSeen.Shaders += Cap->Shader[i] != NULL;
    }
    for (i = 0; i < Cap->Draws && i < 4; i++) {
        gSeen.Kind[i] = Cap->Draw[i].Kind;
        gSeen.Vb[i] = Cap->Draw[i].Vb[0].Snap;
        gSeen.Ib[i] = Cap->Draw[i].Ib;
        gSeen.Cb[i] = Cap->Draw[i].Cb[0][0].Snap;
        gSeen.Srv[i] = Cap->Draw[i].Srv[1][0].Snap;
        gSeen.RtId[i] = Cap->Draw[i].RtId;
        gSeen.A[i] = Cap->Draw[i].A;
    }
    if (Cap->Draws > 1) {
        gSeen.D1 = Cap->Draw[1];
    }
    for (i = 0; i < Cap->Snaps && i < 16; i++) {
        gSeen.Snap[i] = Cap->Snap[i];
        gSeen.Snap[i].Data = NULL;
        if (Cap->Snap[i].Data != NULL) {
            memcpy(gSeen.Data[i], Cap->Snap[i].Data, Cap->Snap[i].Bytes < 64 ? Cap->Snap[i].Bytes : 64);
            if (Cap->Snap[i].Dim == 3 && Cap->Snap[i].H > 10) {
                memcpy(gSeen.Row[i], Cap->Snap[i].Data + 10 * Cap->Snap[i].Pitch + 16 * 4, 16);
            }
        }
    }
    *Why = 0;
    memset(Out, 0xA5, 5000);
    return Size >= 5000 ? 5000 : 0;
}

static ULONG gMarkSurfaces;

static void Mark(void *hDevice, ULONG Frame, const ULONG *Km, ULONG Surfaces, ULONG Target)
{
    (void)hDevice;
    (void)Km;
    gMarkFrame = Frame;
    gMarkSurfaces = Surfaces;
    gMarks++;
}

/* -------------------------------------------------------------------------------------------------------------- */
/* 6: steps A2 and B0 (run as "observe_test loop", its own process: the observers are set up once): a shared surface
   of another process opened and drawn from, described by the miniport and captured as a surface; every 2nd frame
   captured, built and sent from the present, until the miniport says it stopped                                  */

#define LOOP_KM         0x40000123u
static ULONG gDescribes, gJobs, gJobFrame[16], gJobBytes[16], gStopAfter = 4, gMarkKm, gSurfSnaps;

static int Describe(void *hDevice, ULONG Km, ULONG *W, ULONG *H, ULONG *Format, ULONG *Pitch)
{
    (void)hDevice;
    gDescribes++;
    if (Km != LOOP_KM) {
        return -1;
    }
    *W = 1440;
    *H = 3200;
    *Format = 87;
    *Pitch = 6016;                                      /* (1440 * 4 rounded up to 256) */
    return 0;
}

static LONG SendJob(void *hDevice, const void *Job, ULONG Bytes, ULONG Why, ULONG Frame, ULONG CaptureUs,
                    ULONG BuildUs, ULONG SendUs)
{
    (void)hDevice; (void)Why; (void)CaptureUs; (void)BuildUs; (void)SendUs;
    CHECK(Bytes == 0 || (Job != NULL && ((const UCHAR *)Job)[0] == 0xA5), "job content");
    if (gJobs < 16) {
        gJobFrame[gJobs] = Frame;
        gJobBytes[gJobs] = Bytes;
    }
    gJobs++;
    return gJobs >= gStopAfter ? W64UMD_JOB_STOPPED : (gJobs == 2 ? W64UMD_JOB_BUSY : W64UMD_JOB_ACCEPTED);
}

static void LoopMark(void *hDevice, ULONG Frame, const ULONG *Km, ULONG Surfaces, ULONG Target)
{
    (void)hDevice;
    gMarkFrame = Frame;
    gMarkKm = Surfaces == 1 ? Km[0] : 0;
    gMarks++;
}

static ULONG LoopBuild(const W64U_CAPTURE *Cap, void *Out, ULONG Size, ULONG *Why)
{
    ULONG i;

    __atomic_add_fetch(&gBuilds, 1, __ATOMIC_RELAXED);
    for (i = 0; i < Cap->Snaps; i++) {
        if (Cap->Snap[i].Status == W64C_S_SURFACE && Cap->Snap[i].Km == LOOP_KM && Cap->Snap[i].W == 1440 &&
            Cap->Snap[i].H == 3200 && Cap->Snap[i].Data == NULL && Cap->Snap[i].Pitch == 6016 && Cap->OnePass == 1) {
            gSurfSnaps++;
        }
    }
    *Why = 0;
    memset(Out, 0xA5, 64);
    return Size >= 64 ? 64 : 0;
}

static int LoopMain(void)
{
    W64U_OBS_PLATFORM O;
    W64D_MIPINFO RtMip = { 1440, 3200, 1, 0, 0, 0 };
    W64D_CREATERESOURCE Rt;
    W64D_CREATEVIEW RtvA, SrvA;
    W64D_OPENRESOURCE Or;
    ULONG Info[4] = { LOOP_KM, 0, 0, 0 }, i, f, Presents = 0;
    char hRt[8], hRtv[8], hSh[8], hSrv[8];
    void *Rtvs[1] = { hRtv }, *Srvs[1] = { hSrv };
    struct { void *hDevice; } Present = { gDevA };

    memset(&O, 0, sizeof(O));
    O.Micros = Micros;
    O.Alloc = Alloc;
    O.Free = Free;
    O.StartWorker = StartWorker;
    O.Wake = Wake;
    O.Wait = Wait;
    O.Compile = Compile;
    O.ModuleOf = ModuleOf;
    O.FrameOk = FrameOk;
    O.UptimeMs = UptimeMs;
    O.Build = LoopBuild;
    O.ReplayAfterMs = 1000;
    O.Mark = LoopMark;
    O.Describe = Describe;
    O.SendJob = SendJob;
    O.Config = W64UMD_CFG_REPLAY_LOOP | W64UMD_CFG_REPLAY_KEEP | (2u << 8);
    w64u_observe_init(&O);
    for (i = 0; i < DEV_SLOTS; i++) {
        gTable[i] = (void *)Fake;
    }
    for (i = 0; i < W64U_DXGI_WRAP; i++) {
        gDxgi[i] = (void *)Fake;
    }
    CHECK(w64u_wrap_device(IFACE, gTable, DEV_SLOTS, 99) == 0, "wrap");
    CHECK(w64u_wrap_dxgi(gDxgi, W64U_DXGI_WRAP) == 0, "wrap dxgi");
    CHECK(w64u_device_add(gDevA, (void *)1, (void *)2, (void *)3), "device A");

    memset(&Rt, 0, sizeof(Rt));
    Rt.pMipInfoList = &RtMip; Rt.ResourceDimension = 3; Rt.BindFlags = 0x28; Rt.Format = 87;
    Rt.SampleCount = 1; Rt.MipLevels = 1; Rt.ArraySize = 1;
    memset(&RtvA, 0, sizeof(RtvA)); RtvA.hDrvResource = hRt; RtvA.Format = 87; RtvA.ResourceDimension = 3;
    memset(&SrvA, 0, sizeof(SrvA)); SrvA.hDrvResource = hSh; SrvA.Format = 87; SrvA.ResourceDimension = 3;
    memset(&Or, 0, sizeof(Or));
    Or.NumAllocations = 1;
    Or.pOpenAllocationInfo = Info;
    C(W64D_CREATE_RESOURCE, gDevA, &Rt, hRt, 0);
    C(W64D_CREATE_RTV, gDevA, &RtvA, hRtv, 0);
    C(W64D_OPEN_RESOURCE, gDevA, &Or, hSh, 0);
    CHECK(gDescribes == 1, "the opened surface described: %u", gDescribes);
    C(W64D_CREATE_SRV, gDevA, &SrvA, hSrv, 0);
    CALL8(W64D_SET_RENDER_TARGETS, gDevA, Rtvs, 1, 0, 0, 0, 0, 0);
    C(W64D_PS_SET_SRV, gDevA, 0, 1, Srvs);
    gUptime = 5000;
    /* 40 frames, each one draw; a frame built is waited for, as the compile thread would be long done at 60 Hz */
    for (f = 0; f < 40 && gJobs < 16; f++) {
        C(W64D_DRAW, gDevA, 3, 0, 0);
        ((FN)gDxgi[W64D_DXGI_PRESENT])((ULONG64)(uintptr_t)&Present, 0, 0, 0, 0, 0, 0, 0);
        Presents++;
        for (i = 0; i < 2000 && w64u_replay_state() == W64U_RP_ARMED; i++) {
            usleep(1000);
        }
    }
    printf("loop: %u presents, %u marks (last frame %u, surface %08x), %u builds, %u jobs (frames", Presents, gMarks,
           gMarkFrame, gMarkKm, gBuilds, gJobs);
    for (i = 0; i < gJobs && i < 16; i++) {
        printf(" %u", gJobFrame[i]);
    }
    printf("), %u surface snapshots\n", gSurfSnaps);
    /* captured, built and sent 4 times (the 4th answered STOPPED); the next cycle 2 frames after a job's present */
    CHECK(gJobs == gStopAfter && gMarks == (int)gStopAfter && gBuilds == (int)gStopAfter, "loop: %u jobs, %d marks, "
          "%d builds", gJobs, gMarks, gBuilds);
    CHECK(gMarkKm == LOOP_KM && gSurfSnaps == gStopAfter, "loop: surface %08x in the mark, %u snapshots", gMarkKm,
          gSurfSnaps);
    for (i = 0; i < gJobs && i < 16; i++) {
        CHECK(gJobBytes[i] == 64, "job %u: %u bytes", i, gJobBytes[i]);
        CHECK(i == 0 || gJobFrame[i] >= gJobFrame[i - 1] + 2, "job %u: frame %u after %u", i, gJobFrame[i],
              gJobFrame[i - 1]);
    }
    CHECK(w64u_replay_state() == W64U_RP_SENT && !w64u_wants_after(W64D_DYN_IA_MAP_DISCARD),
          "stopped: state %u, shadows off", w64u_replay_state());
    printf("observe loop test %s\n", gFail ? "FAILED" : "passed");
    return gFail != 0;
}

/* -------------------------------------------------------------------------------------------------------------- */
/* 7: the targets kept between jobs (run as "observe_test kept"): some frames captured; what each capture's Kept
   says of a target against the frames that wrote it, by every kind of write, before it                             */

#define KEPT_FRAMES 40u
static ULONG gKeptN, gKeptWant[KEPT_FRAMES], gKeptIn[KEPT_FRAMES], gKeptSerial[2], gKeptId[2], gKeptOther[4];

static ULONG KeptBuild(const W64U_CAPTURE *Cap, void *Out, ULONG Size, ULONG *Why)
{
    ULONG i, k, f = Cap->Frame, New = f >= KEPT_FRAMES / 2, Found = 0;

    for (i = 0; i < Cap->NKept; i++) {
        for (k = 0; k < 4; k++) {
            CHECK(Cap->Kept[i].Id != gKeptOther[k], "frame %u: resource %u must not be kept", f, k);
        }
        if (Cap->Kept[i].Id == gKeptId[New]) {
            Found++;
            CHECK(f < KEPT_FRAMES && Cap->Kept[i].Gen == gKeptWant[f], "frame %u: generation %u, want %u", f,
                  Cap->Kept[i].Gen, gKeptWant[f]);
            CHECK(gKeptSerial[New] == 0 || gKeptSerial[New] == Cap->Kept[i].Serial, "frame %u: serial %u", f,
                  Cap->Kept[i].Serial);
            gKeptSerial[New] = Cap->Kept[i].Serial;
        }
    }
    CHECK(f < KEPT_FRAMES && Found == gKeptIn[f], "frame %u: %u entries of the target, want %u", f, Found, gKeptIn[f]);
    __atomic_add_fetch(&gKeptN, 1, __ATOMIC_RELAXED);
    *Why = 0;
    memset(Out, 0xA5, 64);
    return Size >= 64 ? 64 : 0;
}

static LONG KeptSend(void *hDevice, const void *Job, ULONG Bytes, ULONG Why, ULONG Frame, ULONG CaptureUs,
                     ULONG BuildUs, ULONG SendUs)
{
    (void)hDevice; (void)Job; (void)Bytes; (void)Why; (void)Frame; (void)CaptureUs; (void)BuildUs; (void)SendUs;
    return W64UMD_JOB_ACCEPTED;
}

static int KeptMain(void)
{
    W64U_OBS_PLATFORM O;
    W64D_MIPINFO Mip = { 1080, 2400, 1, 0, 0, 0 }, TMip = { 256, 128, 1, 0, 0, 0 };
    W64D_CREATERESOURCE Rt, Off, Shared, Uav;
    W64D_CREATEVIEW V;
    char hRt[8], hRtv[8], hT[8], hTRtv[8], hTSrv[8], hS[8], hSRtv[8], hA[8], hAUav[8], hARtv[8], hM[8], hMRtv[8];
    float Colour[4] = { 0, 0, 0, 1 };
    ULONG f, i, Gen = 0;
    struct { void *hDevice; } Present = { gDevA };

    memset(&O, 0, sizeof(O));
    O.Micros = Micros;
    O.Alloc = Alloc;
    O.Free = Free;
    O.StartWorker = StartWorker;
    O.Wake = Wake;
    O.Wait = Wait;
    O.Compile = Compile;
    O.UptimeMs = UptimeMs;
    O.Build = KeptBuild;
    O.ReplayAfterMs = 1000;
    O.SendJob = KeptSend;
    O.Config = W64UMD_CFG_REPLAY_LOOP | W64UMD_CFG_REPLAY_KEEP | (2u << 8);
    w64u_observe_init(&O);
    for (i = 0; i < DEV_SLOTS; i++) {
        gTable[i] = (void *)Fake;
    }
    for (i = 0; i < W64U_DXGI_WRAP; i++) {
        gDxgi[i] = (void *)Fake;
    }
    CHECK(w64u_wrap_device(IFACE, gTable, DEV_SLOTS, 99) == 0 && w64u_wrap_dxgi(gDxgi, W64U_DXGI_WRAP) == 0, "wrap");
    CHECK(w64u_device_add(gDevA, (void *)1, (void *)2, (void *)3), "device A");
    memset(&Rt, 0, sizeof(Rt));
    Rt.pMipInfoList = &Mip; Rt.ResourceDimension = 3; Rt.BindFlags = 0x28; Rt.Format = 87;
    Rt.SampleCount = 1; Rt.MipLevels = 1; Rt.ArraySize = 1;
    Off = Rt; Off.pMipInfoList = &TMip;
    Shared = Off; Shared.MiscFlags = 2;
    Uav = Off; Uav.BindFlags = 0xA8;
    memset(&V, 0, sizeof(V));
    V.Format = 87; V.ResourceDimension = 3;
#define VIEW(slot, res, view) (V.hDrvResource = (res), C(slot, gDevA, &V, (view), 0))
    C(W64D_CREATE_RESOURCE, gDevA, &Rt, hRt, 0);        VIEW(W64D_CREATE_RTV, hRt, hRtv);
    C(W64D_CREATE_RESOURCE, gDevA, &Shared, hS, 0);     VIEW(W64D_CREATE_RTV, hS, hSRtv);
    C(W64D_CREATE_RESOURCE, gDevA, &Uav, hA, 0);        VIEW(W64D_CREATE_RTV, hA, hARtv);
    VIEW(W64D_CREATE_UAV, hA, hAUav);
    C(W64D_CREATE_RESOURCE, gDevA, &Off, hM, 0);        VIEW(W64D_CREATE_RTV, hM, hMRtv);
    gKeptOther[0] = w64u_object_id(hS);                 /* shared, with a view a shader writes through ... */
    gKeptOther[1] = w64u_object_id(hA);
    gKeptOther[2] = w64u_object_id(hM);                 /* ... bound second in every frame (no draw names it) */
    gKeptOther[3] = w64u_object_id(hRtv);
    gUptime = 5000;
    for (f = 0; f < KEPT_FRAMES; f++) {
        ULONG Kind = f % 10;                            /* 0, 7: not written */
        if (f == 0 || f == KEPT_FRAMES / 2) {
            /* created, and half way again on the same handles */
            if (f != 0) {
                C(W64D_DESTROY_SRV, gDevA, hTSrv, 0, 0);
                C(W64D_DESTROY_RTV, gDevA, hTRtv, 0, 0);
                C(W64D_DESTROY_RESOURCE, gDevA, hT, 0, 0);
            }
            C(W64D_CREATE_RESOURCE, gDevA, &Off, hT, 0);
            VIEW(W64D_CREATE_RTV, hT, hTRtv);
            VIEW(W64D_CREATE_SRV, hT, hTSrv);
            gKeptId[f != 0] = w64u_object_id(hT);
            Gen = 0;
        }
        gKeptWant[f] = Gen;
        gKeptIn[f] = Kind != 6 && Kind != 9;            /* (writes a capture does not list) */
        C(W64D_CLEAR_RTV, gDevA, hSRtv, Colour, 0);
        C(W64D_CLEAR_RTV, gDevA, hARtv, Colour, 0);
        C(W64D_CLEAR_RTV, gDevA, hMRtv, Colour, 0);
        switch (Kind) {
        case 1:
        case 8:
            CALL8(W64D_SET_RENDER_TARGETS, gDevA, (void *[]){ hTRtv }, 1, 0, 0, 0, 0, 0);
            C(W64D_DRAW, gDevA, 3, 0, 0);
            C(W64D_DRAW, gDevA, 3, 0, 0);
            break;
        case 2: C(W64D_CLEAR_RTV, gDevA, hTRtv, Colour, 0); break;
        case 3: C(W64D_COPY, gDevA, hT, hRt, 0); break;
        case 4: CALL8(W64D_UPDATE_UP, gDevA, hT, 0, NULL, gMapMem, 0, 0, 0); break;
        case 5: C(W64D_DISCARD, gDevA, 1, hT, 0); break;
        case 6: CALL8(W64D_RESOLVE, gDevA, hT, 0, hRt, 0, 87, 0, 0); break;
        case 9: C(W64D_CLEAR_VIEW, gDevA, 1, hTRtv, Colour); break;
        default: break;
        }
        Gen += Kind != 0 && Kind != 7;
        /* the frame's target, sampling it */
        CALL8(W64D_SET_RENDER_TARGETS, gDevA, ((void *[]){ hRtv, hMRtv }), 2, 0, 0, 0, 0, 0);
        C(W64D_PS_SET_SRV, gDevA, 0, 1, (void *[]){ hTSrv });
        C(W64D_DRAW, gDevA, 3, 0, 0);
        ((FN)gDxgi[W64D_DXGI_PRESENT])((ULONG64)(uintptr_t)&Present, 0, 0, 0, 0, 0, 0, 0);
        for (i = 0; i < 2000 && w64u_replay_state() == W64U_RP_ARMED; i++) {
            usleep(1000);
        }
    }
#undef VIEW
    CHECK(gKeptN >= KEPT_FRAMES / 5 && gKeptSerial[0] != 0 && gKeptSerial[1] > gKeptSerial[0], "kept: %u captures, "
          "serials %u %u", gKeptN, gKeptSerial[0], gKeptSerial[1]);
    printf("kept targets: %u captures of %u frames, generations as the frames wrote them, serials %u %u\n", gKeptN,
           KEPT_FRAMES, gKeptSerial[0], gKeptSerial[1]);
    printf("observe kept test %s\n", gFail ? "FAILED" : "passed");
    return gFail != 0;
}

int main(int argc, char **argv)
{
    static UCHAR Report[W64UMD_REPORT_MAX];
    W64U_OBS_PLATFORM O;
    pthread_t T[THREADS];
    long t;
    ULONG i, n, Live0;

    sem_init(&gWake, 0, 0);
    w64u_init(&gPlatform);
    if (argc > 1 && strcmp(argv[1], "loop") == 0) {
        return LoopMain();
    }
    if (argc > 1 && strcmp(argv[1], "kept") == 0) {
        return KeptMain();
    }
    memset(&O, 0, sizeof(O));
    O.Micros = Micros;
    O.Alloc = Alloc;
    O.Free = Free;
    O.StartWorker = StartWorker;
    O.Wake = Wake;
    O.Wait = Wait;
    O.Compile = Compile;
    O.ModuleOf = ModuleOf;
    O.FrameOk = FrameOk;
    O.UptimeMs = UptimeMs;
    O.Build = Build;
    O.ReplayAfterMs = 1000;
    O.Mark = Mark;
    w64u_observe_init(&O);
    for (i = 0; i < DEV_SLOTS; i++) {
        gTable[i] = (void *)Fake;
    }
    gTable[W64D_DYN_IA_MAP_DISCARD] = (void *)FakeMap;
    gTable[W64D_DYN_CB_MAP_DISCARD] = (void *)FakeMap;
    for (i = 0; i < W64U_DXGI_WRAP; i++) {
        gDxgi[i] = (void *)Fake;
    }
    CHECK(w64u_wrap_device(IFACE, gTable, DEV_SLOTS, 99) == 0, "wrap");
    CHECK(w64u_wrap_dxgi(gDxgi, W64U_DXGI_WRAP) == 0, "wrap dxgi");
    CHECK(w64u_device_add(gDevA, (void *)1, (void *)2, (void *)3), "device A");
    CHECK(w64u_device_add(gDevB, (void *)1, (void *)4, (void *)3), "device B");

    /* 1 */
    Live0 = w64u_objects_live();
    for (t = 0; t < THREADS; t++) {
        pthread_create(&T[t], NULL, Churn, (void *)t);
    }
    for (t = 0; t < THREADS; t++) {
        pthread_join(T[t], NULL);
    }
    CHECK(w64u_objects_live() == Live0, "objects leaked: %u live, %u before", w64u_objects_live(), Live0);
    printf("shadow objects: %d threads x %d rounds, %u live after\n", THREADS, ROUNDS, w64u_objects_live());

    /* 2: the replay script */
    {
        W64D_MIPINFO RtMip = { 1280, 720, 1, 0, 0, 0 }, BufMip = { 4096, 1, 1, 0, 0, 0 }, TexMip = { 256, 256, 1, 0, 0, 0 };
        W64D_CREATERESOURCE Rt, Vb, Ib, Cb, Tex;
        W64D_CREATEVIEW RtvA, SrvA;
        W64D_ELEMENT El[2] = { { 0, 0, 16, 0, 0, 0 }, { 0, 12, 87, 0, 0, 1 } };  /* slot, offset, format, class, rate, reg */
        W64D_CREATELAYOUT Lay = { El, 2 };
        W64D_BLEND_DESC Bd;
        W64D_DEPTH_DESC Dd;
        W64D_RASTER_DESC Rd;
        W64D_SAMPLER_DESC Sd;
        W64D_SIGENTRY VsIn[2] = { { 0, 0, 0xF, 0, 3, 0 }, { 0, 1, 0xF, 0, 3, 0 } };
        W64D_SIGENTRY VsOut[2] = { { 1, 0, 0xF, 0, 3, 0 }, { 0, 1, 0x3, 0, 3, 0 } };
        W64D_SIGENTRY PsIn[2] = { { 1, 0, 0xF, 0, 3, 0 }, { 0, 1, 0x3, 0, 3, 0 } };
        W64D_SIGENTRY PsOut[1] = { { 0, 0, 0xF, 0, 3, 0 } };
        W64D_SIGNATURES VsSig = { VsIn, 2, VsOut, 2 }, PsSig = { PsIn, 2, PsOut, 1 };
        ULONG VsCode[8] = { 0x00010040, 8, 1, 2, 3, 4, 5, 6 }, PsCode[6] = { 0x00000040, 6, 7, 8, 9, 10 };
        ULONG PsCode2[6] = { 0x00000040, 6, 7, 8, 9, 11 }, BadCode[0x99] = { 0x00000040, 0x99 };
        ULONG CsCode[4] = { 0x00050050, 4, 0, 0 };
        char hRt[8], hVb[8], hIb[8], hCb[8], hTex[8], hRtv[8], hSrv[8], hLay[8], hBlend[8], hDepth[8], hRaster[8];
        char hSmp[8], hVs[8], hPs[8], hPs2[8], hPsDup[8], hBad[8], hCs[8], hTex2[8], hTex3[8], hSrv2[8], hSrv3[8];
        void *Rtvs[1] = { hRtv }, *Vbs[1] = { hVb }, *Cbs[1] = { hCb }, *Srvs[1] = { hSrv }, *Smps[1] = { hSmp };
        ULONG Stride = 20, Offset = 0, First = 0, Num = 16;
        float Factor[4] = { 0, 0, 0, 0 }, Color[4] = { 0, 0, 0, 1 };
        W64D_VIEWPORT Vp = { 0, 0, 1280, 720, 0, 1 };
        W64D_RECT Sc = { 0, 0, 1280, 720 };
        W64U_STATEVIEW S;
        struct { void *hDevice; } Present = { gDevA };
        const W64UMD_SUMMARY *Sum;
        const W64UMD_EVENT *Ev;
        const W64UMD_FRAME *Fr;
        const W64UMD_SHADER *Sh;
        const W64UMD_OBJECT *Ob;
        ULONG Id[32];

        memset(&Rt, 0, sizeof(Rt));
        Rt.pMipInfoList = &RtMip; Rt.ResourceDimension = 3; Rt.BindFlags = 0x28; Rt.Format = 87;
        Rt.SampleCount = 1; Rt.MipLevels = 1; Rt.ArraySize = 1;
        Vb = Rt; Vb.pMipInfoList = &BufMip; Vb.ResourceDimension = 1; Vb.BindFlags = 1; Vb.Format = 0; Vb.Usage = 2;
        Vb.MapFlags = 2;
        Ib = Vb; Ib.BindFlags = 2;
        Cb = Vb; Cb.BindFlags = 4;
        Tex = Rt; Tex.pMipInfoList = &TexMip; Tex.BindFlags = 8; Tex.Format = 28;
        memset(&RtvA, 0, sizeof(RtvA)); RtvA.hDrvResource = hRt; RtvA.Format = 87; RtvA.ResourceDimension = 3;
        memset(&SrvA, 0, sizeof(SrvA)); SrvA.hDrvResource = hTex; SrvA.Format = 0; SrvA.ResourceDimension = 3;
        memset(&Bd, 0, sizeof(Bd));
        Bd.RenderTarget[0].BlendEnable = 1; Bd.RenderTarget[0].SrcBlend = 2; Bd.RenderTarget[0].DestBlend = 6;
        Bd.RenderTarget[0].BlendOp = 1; Bd.RenderTarget[0].SrcBlendAlpha = 2; Bd.RenderTarget[0].DestBlendAlpha = 6;
        Bd.RenderTarget[0].BlendOpAlpha = 1; Bd.RenderTarget[0].RenderTargetWriteMask = 0xF;
        memset(&Dd, 0, sizeof(Dd)); Dd.DepthFunc = 2;
        memset(&Rd, 0, sizeof(Rd)); Rd.FillMode = 3; Rd.CullMode = 1; Rd.DepthClipEnable = 1;
        memset(&Sd, 0, sizeof(Sd)); Sd.Filter = 0x15; Sd.AddressU = Sd.AddressV = Sd.AddressW = 3; Sd.MaxLOD = 1000;

        C(W64D_CREATE_RESOURCE, gDevA, &Rt, hRt, 0);
        C(W64D_CREATE_RESOURCE, gDevA, &Vb, hVb, 0);
        C(W64D_CREATE_RESOURCE, gDevA, &Ib, hIb, 0);
        C(W64D_CREATE_RESOURCE, gDevA, &Cb, hCb, 0);
        C(W64D_CREATE_RESOURCE, gDevA, &Tex, hTex, 0);
        C(W64D_CREATE_RTV, gDevA, &RtvA, hRtv, 0);
        C(W64D_CREATE_SRV, gDevA, &SrvA, hSrv, 0);
        C(W64D_CREATE_RESOURCE, gDevA, &Tex, hTex2, 0);
        C(W64D_CREATE_RESOURCE, gDevA, &Tex, hTex3, 0);
        SrvA.hDrvResource = hTex2;
        C(W64D_CREATE_SRV, gDevA, &SrvA, hSrv2, 0);
        SrvA.hDrvResource = hTex3;
        C(W64D_CREATE_SRV, gDevA, &SrvA, hSrv3, 0);
        SrvA.hDrvResource = hTex;
        C(W64D_CREATE_LAYOUT, gDevA, &Lay, hLay, 0);
        C(W64D_CREATE_BLEND, gDevA, &Bd, hBlend, 0);
        C(W64D_CREATE_DEPTH, gDevA, &Dd, hDepth, 0);
        C(W64D_CREATE_RASTER, gDevA, &Rd, hRaster, 0);
        C(W64D_CREATE_SAMPLER, gDevA, &Sd, hSmp, 0);
        CALL8(W64D_CREATE_VS, gDevA, VsCode, hVs, 0, &VsSig, 0, 0, 0);
        CALL8(W64D_CREATE_PS, gDevA, PsCode, hPs, 0, &PsSig, 0, 0, 0);
        CALL8(W64D_CREATE_PS, gDevA, PsCode2, hPs2, 0, &PsSig, 0, 0, 0);
        CALL8(W64D_CREATE_PS, gDevA, PsCode, hPsDup, 0, &PsSig, 0, 0, 0);    /* the same shader again */
        CALL8(W64D_CREATE_PS, gDevA, BadCode, hBad, 0, &PsSig, 0, 0, 0);
        CALL8(W64D_CREATE_CS, gDevA, CsCode, hCs, 0, 0, 0, 0, 0);
        {
            void *h[] = { hRt, hVb, hIb, hCb, hTex, hRtv, hSrv, hLay, hBlend, hDepth, hRaster, hSmp, hVs, hPs, hPs2 };
            for (i = 0; i < sizeof(h) / sizeof(h[0]); i++) {
                Id[i] = w64u_object_id(h[i]);
                CHECK(Id[i] != 0 && (i == 0 || Id[i] > Id[i - 1]), "script object %u id %u", i, Id[i]);
            }
        }

        /* frame 1: clear, two draws (the second with another pixel shader and no texture) */
        C(W64D_CLEAR_RTV, gDevA, hRtv, Color, 0);
        CALL8(W64D_SET_RENDER_TARGETS, gDevA, Rtvs, 1, 0, 0, 0, 0, 0);
        C(W64D_SET_VIEWPORTS, gDevA, 1, 0, &Vp);
        C(W64D_SET_SCISSORS, gDevA, 1, 0, &Sc);
        C(W64D_IA_SET_LAYOUT, gDevA, hLay, 0, 0);
        C(W64D_IA_SET_TOPOLOGY, gDevA, 4, 0, 0);
        CALL8(W64D_IA_SET_VB, gDevA, 0, 1, Vbs, &Stride, &Offset, 0, 0);
        C(W64D_IA_SET_IB, gDevA, hIb, 57, 64);
        C(W64D_VS_SET_SHADER, gDevA, hVs, 0, 0);
        C(W64D_PS_SET_SHADER, gDevA, hPs, 0, 0);
        CALL8(W64D_VS_SET_CB, gDevA, 0, 1, Cbs, &First, &Num, 0, 0);
        C(W64D_PS_SET_SRV, gDevA, 0, 1, Srvs);
        C(W64D_PS_SET_SAMPLERS, gDevA, 0, 1, Smps);
        C(W64D_SET_BLEND, gDevA, hBlend, Factor, 0xFFFFFFFF);
        C(W64D_SET_DEPTH, gDevA, hDepth, 7, 0);
        C(W64D_SET_RASTER, gDevA, hRaster, 0, 0);
        C(W64D_DRAW_INDEXED, gDevA, 6, 0, 0);
        CHECK(w64u_state_of(gDevA, &S), "device A state");
        CHECK(S.Vs == Id[12] && S.Ps == Id[13] && S.Layout == Id[7] && S.Blend == Id[8] && S.Depth == Id[9] &&
              S.Raster == Id[10] && S.Topology == 4 && S.Rtv0 == Id[5] && S.Rtvs == 1 && S.Dsv == 0 &&
              S.Vb0 == Id[1] && S.Vb0Stride == 20 && S.Ib == Id[2] && S.IbFormat == 57 && S.IbOffset == 64 &&
              S.VsCb0 == Id[3] && S.PsSrv0 == Id[6] && S.PsSmp0 == Id[11] && S.StencilRef == 7,
              "state at draw 1");
        C(W64D_PS_SET_SHADER, gDevA, hPs2, 0, 0);
        C(W64D_PS_SET_SRV, gDevA, 0, 1, (void *[]){ NULL });
        C(W64D_DRAW_INDEXED, gDevA, 12, 6, 4);
        CHECK(w64u_state_of(gDevA, &S) && S.Ps == Id[14] && S.PsSrv0 == 0 && S.Vs == Id[12], "state at draw 2");
        /* device B draws too, but is not the captured one */
        C(W64D_DRAW, gDevB, 3, 0, 0);
        ((FN)gDxgi[W64D_DXGI_PRESENT])((ULONG64)(uintptr_t)&Present, 0, 0, 0, 0, 0, 0, 0);

        /* the report after frame 1 */
        n = w64u_report(Report, sizeof(Report));
        CHECK(WellFormed(Report, n), "report malformed");
        Fr = FindSection(Report, W64UMD_S_FRAME, &i);
        CHECK(Fr != NULL && i == 1 && Fr->Events == 3 && Fr->Draws == 2 && Fr->Number == 0, "frame 1");
        Ev = FindSection(Report, W64UMD_S_EVENTS, &i);
        CHECK(Ev != NULL && i == 3, "frame 1 events %u", i);
        if (Ev != NULL && i == 3) {
            CHECK(Ev[0].Kind == W64UMD_E_CLEAR_RTV && Ev[0].A == Id[5], "event 0: clear");
            CHECK(Ev[1].Kind == W64UMD_E_DRAW_INDEXED && Ev[1].A == 6 && Ev[1].Vs == Id[12] && Ev[1].Ps == Id[13] &&
                  Ev[1].PsSrv[0] == Id[6] && Ev[1].PsSmp[0] == Id[11] && Ev[1].Rtv0 == Id[5] && Ev[1].Vb0 == Id[1] &&
                  Ev[1].Vb0Stride == 20 && Ev[1].Ib == Id[2] && Ev[1].IbOffset == 64 && Ev[1].VsCb0 == Id[3] &&
                  Ev[1].Topology == 4 && Ev[1].Vp0[2] == 1280 && Ev[1].Sc0[3] == 720 && Ev[1].StencilRef == 7 &&
                  Ev[1].Blend == Id[8] && Ev[1].Layout == Id[7], "event 1: draw 1");
            CHECK(Ev[2].Kind == W64UMD_E_DRAW_INDEXED && Ev[2].A == 12 && Ev[2].B == 6 && Ev[2].C == 4 &&
                  Ev[2].Ps == Id[14] && Ev[2].PsSrv[0] == 0 && Ev[1].StateHash != Ev[2].StateHash, "event 2: draw 2");
        }
        Ob = FindSection(Report, W64UMD_S_OBJECTS, &i);
        {
            /* every object the frame names, the texture behind the view included */
            ULONG Want[] = { Id[0], Id[1], Id[2], Id[3], Id[4], Id[5], Id[6], Id[7], Id[8], Id[9], Id[10], Id[11],
                             Id[12], Id[13], Id[14] }, k, Found = 0;
            for (k = 0; Ob != NULL && k < sizeof(Want) / sizeof(Want[0]); k++) {
                ULONG m;
                for (m = 0; m < i; m++) {
                    if (Ob[m].Id == Want[k]) {
                        Found++;
                        if (Want[k] == Id[0]) {
                            CHECK(Ob[m].Kind == 1 && Ob[m].Format == 87 && Ob[m].W == 1280 && Ob[m].H == 720 &&
                                  Ob[m].Info == 0x28, "render target object");
                        }
                        if (Want[k] == Id[6]) {
                            CHECK(Ob[m].Kind == 2 && Ob[m].Info == Id[4] && Ob[m].Format == 28, "view object");
                        }
                    }
                }
            }
            CHECK(Found == sizeof(Want) / sizeof(Want[0]), "frame objects: %u of %zu", Found,
                  sizeof(Want) / sizeof(Want[0]));
        }

        /* frame 2: one draw; it replaces the capture */
        C(W64D_DRAW, gDevA, 3, 0, 0);
        ((FN)gDxgi[W64D_DXGI_PRESENT1])((ULONG64)(uintptr_t)&Present, 0, 0, 0, 0, 0, 0, 0);
        n = w64u_report(Report, sizeof(Report));
        Fr = FindSection(Report, W64UMD_S_FRAME, &i);
        CHECK(Fr != NULL && Fr->Events == 1 && Fr->Draws == 1 && Fr->Number == 1, "frame 2");
        /* the replay: frames 1 and 2 came too early; frame 3, late enough, arms it; it is built once, sent once */
        CHECK(w64u_replay_state() == W64U_RP_OFF && gBuilds == 0, "replay armed too early");
        gUptime = 5000;
        C(W64D_DRAW, gDevB, 3, 0, 0);                       /* (not the captured device: no frame) */
        ((FN)gDxgi[W64D_DXGI_PRESENT])((ULONG64)(uintptr_t)&(struct { void *h; }){ gDevB }, 0, 0, 0, 0, 0, 0, 0);
        CHECK(w64u_replay_state() == W64U_RP_OFF, "replay armed by another device");
        C(W64D_DRAW, gDevA, 3, 0, 0);
        ((FN)gDxgi[W64D_DXGI_PRESENT])((ULONG64)(uintptr_t)&Present, 0, 0, 0, 0, 0, 0, 0);
        CHECK(w64u_replay_state() == W64U_RP_CAPTURING && gBuilds == 0 && gMarks == 0, "capturing: state %u",
              w64u_replay_state());

        /* 5: the captured frame. The vertex buffer written through a Map (seen after it returns, copied at the
           Unmap), the constant buffer by UpdateSubresourceUP, the texture in a box, a second texture by CopyRegion
           from it (the box on the stack) and by Copy; two draws, the vertex buffer rewritten between them */
        {
            W64D_MAPPED Mp;
            W64D_BOX Box = { 16, 8, 0, 48, 24, 1 }, Src = { 16, 8, 0, 32, 16, 1 };
            UCHAR Upd[4096];
            CHECK(w64u_wants_after(W64D_DYN_IA_MAP_DISCARD) && !w64u_wants_after(W64D_DRAW), "maps observed after");
            for (i = 0; i < sizeof(gMapMem); i++) {
                gMapMem[i] = (UCHAR)(i * 3 + 1);
            }
            memset(&Mp, 0, sizeof(Mp));
            CALL8(W64D_DYN_IA_MAP_DISCARD, gDevA, hVb, 0, 4, 0, &Mp, 0, 0);
            CHECK(Mp.pData == gMapMem && gMaps == 1, "the map's result");
            gMapMem[0] = 0x77;                              /* written by the process after the Map */
            C(W64D_DYN_IA_UNMAP, gDevA, hVb, 0, 0);
            for (i = 0; i < sizeof(Upd); i++) {
                Upd[i] = (UCHAR)(255 - i);
            }
            CALL8(W64D_UPDATE_UP, gDevA, hCb, 0, NULL, Upd, 0, 0, 0);
            for (i = 0; i < sizeof(Pix); i++) {
                Pix[i] = (UCHAR)(i + 9);
            }
            CALL8(W64D_UPDATE_UP, gDevA, hTex, 0, &Box, Pix, 32 * 4, 0, 0);
            /* CopyRegion (hDevice, hDst, DstSub, DstX, DstY, DstZ, hSrc, SrcSub, pSrcBox): Tex (16..32, 8..16) to
               Tex2 at (0, 2) */
            ((FN9)gTable[W64D_COPY_REGION])((ULONG64)(uintptr_t)gDevA, (ULONG64)(uintptr_t)hTex2, 0, 0, 2, 0,
                                            (ULONG64)(uintptr_t)hTex, 0, (ULONG64)(uintptr_t)&Src);
            C(W64D_PS_SET_SRV, gDevA, 0, 1, (void *[]){ hSrv2 });
            C(W64D_DRAW_INDEXED, gDevA, 6, 0, 0);
            /* the vertex buffer again (new content), a whole copy into the third texture, the second draw */
            gMapMem[1] = 0x88;
            CALL8(W64D_DYN_IA_MAP_DISCARD, gDevA, hVb, 0, 4, 0, &Mp, 0, 0);
            C(W64D_DYN_IA_UNMAP, gDevA, hVb, 0, 0);
            C(W64D_COPY, gDevA, hTex3, hTex, 0);
            C(W64D_PS_SET_SRV, gDevA, 0, 1, (void *[]){ hSrv3 });
            C(W64D_DRAW_INDEXED, gDevA, 3, 3, 0);
            /* writes the replay would not see otherwise: the target discarded (through its view) and copied into;
               a copy into a texture the GPU does not write is not one (its shadow follows it) */
            C(W64D_DISCARD, gDevA, 2, hRtv, 0);
            C(W64D_COPY, gDevA, hRt, hTex, 0);
            C(W64D_COPY, gDevA, hTex3, hTex2, 0);
            CHECK(w64u_replay_state() == W64U_RP_CAPTURING, "still capturing before the present");
            ((FN)gDxgi[W64D_DXGI_PRESENT])((ULONG64)(uintptr_t)&Present, 0, 0, 0, 0, 0, 0, 0);
            CHECK(gMarks == 1 && gMarkFrame == 4 && gMarkSurfaces == 0, "mark: %d, frame %u, %u surfaces", gMarks,
                  gMarkFrame, gMarkSurfaces);
            CHECK(!w64u_wants_after(W64D_DYN_IA_MAP_DISCARD), "shadows off after the capture");
        }
        for (i = 0; i < 2000 && w64u_replay_state() != W64U_RP_READY; i++) {
            usleep(1000);
        }
        {
            /* snapshots in the order the draws took them: draw 0: vb, ib, cb, (vs) tex2; draw 1: vb (new), tex3 */
            ULONG v0 = gSeen.Vb[0], v1 = gSeen.Vb[1], ib = gSeen.Ib[0], cb = gSeen.Cb[0], t2 = gSeen.Srv[0],
                  t3 = gSeen.Srv[1];
            CHECK(gSeen.Draws == 4 && gSeen.Frame == 4 && gSeen.Kind[0] == W64UMD_E_DRAW_INDEXED &&
                  gSeen.Kind[1] == W64UMD_E_DRAW_INDEXED, "capture: %u draws, frame %u", gSeen.Draws, gSeen.Frame);
            CHECK(gSeen.Kind[2] == W64UMD_E_DISCARD && gSeen.RtId[2] == Id[0] && gSeen.A[2] == 0 &&
                  gSeen.Kind[3] == W64UMD_E_COPY && gSeen.RtId[3] == Id[0], "capture: writes %u %u (%u), %u %u",
                  gSeen.Kind[2], gSeen.RtId[2], gSeen.A[2], gSeen.Kind[3], gSeen.RtId[3]);
            CHECK(v0 < 16 && v1 < 16 && ib < 16 && cb < 16 && t2 < 16 && t3 < 16 && v0 != v1 && gSeen.Ib[1] == ib &&
                  gSeen.Cb[1] == cb, "capture: snapshots %u %u %u %u %u %u", v0, v1, ib, cb, t2, t3);
            if (v0 < 16 && v1 < 16 && ib < 16 && cb < 16 && t2 < 16 && t3 < 16) {
                const W64C_SNAP *s;
                s = &gSeen.Snap[v0];
                CHECK(s->Status == W64C_S_EXACT && s->Bytes == 4096 && s->Dim == 1 && gSeen.Data[v0][0] == 0x77 &&
                      gSeen.Data[v0][1] == 4 && gSeen.Data[v0][2] == 7, "vb snapshot 1: status %u bytes %u %02x %02x",
                      s->Status, s->Bytes, gSeen.Data[v0][0], gSeen.Data[v0][1]);
                CHECK(gSeen.Snap[v1].Id == s->Id && gSeen.Snap[v1].Version > s->Version && gSeen.Data[v1][1] == 0x88,
                      "vb snapshot 2");
                CHECK(gSeen.Snap[ib].Status == W64C_S_ZEROED && gSeen.Data[ib][5] == 0, "ib: never written: zeroes");
                CHECK(gSeen.Snap[cb].Status == W64C_S_EXACT && gSeen.Data[cb][0] == 255 && gSeen.Data[cb][63] == 192,
                      "cb snapshot: UpdateSubresourceUP");
                /* tex2: zeroes but rows 2..10, bytes 0..64 of each: texels (16..32, 8..16) of the box written into
                   tex at (16, 8): Pix rows 0..8, bytes 0..64 */
                s = &gSeen.Snap[t2];
                CHECK(s->Status == W64C_S_ZEROED && s->Dim == 3 && s->W == 256 && s->Pitch == 1024 &&
                      gSeen.Row[t2][0] == 0 && s->Shape == W64C_SHAPE_ONE, "tex2: %u %u %u %u shape %x", s->Status,
                      s->Dim, s->W, s->Pitch, s->Shape);
                s = &gSeen.Snap[t3];
                /* tex3 = tex: row 10, texels 16..20 = the box's row 2, texels 0..4 */
                CHECK(s->Status == W64C_S_ZEROED && memcmp(gSeen.Row[t3], Pix + 2 * 32 * 4, 16) == 0,
                      "tex3: Copy of tex (row 10: %02x, want %02x)", gSeen.Row[t3][0], Pix[2 * 32 * 4]);
                /* the target: the GPU writes it, no shadow */
                CHECK(gSeen.D1.RtId == Id[0] && gSeen.D1.RtFormat == 87 && gSeen.D1.RtW == 1280 &&
                      gSeen.D1.Vb[0].A == 20 && gSeen.D1.IbFormat == 57 && gSeen.D1.IbOffset == 64 &&
                      gSeen.D1.B == 3 && gSeen.D1.Vs != 0 && gSeen.D1.Ps != 0 && gSeen.D1.Layout != 0 &&
                      gSeen.D1.Blend != 0 && gSeen.D1.Smp[1][0] != 0 && gSeen.D1.Vp[0].Width == 1280 &&
                      gSeen.D1.Sc[0].bottom == 720 && gSeen.D1.Srv[1][0].Format == 28, "draw 2 state");
            }
            CHECK(gSeen.NShader >= 3 && gSeen.Shaders >= 3 && gSeen.NBlend >= 1 && gSeen.NLayout >= 1,
                  "capture: %u shaders, %u sources kept", gSeen.NShader, gSeen.Shaders);
            printf("capture: %u draws, %u snapshots, %u shader sources, frame %u marked\n", gSeen.Draws, gSeen.Snaps,
                   gSeen.Shaders, gMarkFrame);
        }
        {
            ULONG Bytes = 0, Why = 1;
            const UCHAR *Job;
            w64u_lock();
            Job = (const UCHAR *)w64u_replay_job(&Bytes, &Why);
            CHECK(Job != NULL && Bytes == 5000 && Why == 0 && Job[0] == 0xA5 && Job[4999] == 0xA5, "replay job");
            w64u_replay_sent();
            Job = (const UCHAR *)w64u_replay_job(&Bytes, &Why);
            CHECK(Job == NULL && Bytes == 0 && Why == 0 && w64u_replay_state() == W64U_RP_SENT, "replay sent once");
            w64u_unlock();
        }
        C(W64D_DRAW, gDevA, 3, 0, 0);
        ((FN)gDxgi[W64D_DXGI_PRESENT])((ULONG64)(uintptr_t)&Present, 0, 0, 0, 0, 0, 0, 0);
        usleep(20000);
        CHECK(gBuilds == 1 && gMarks == 1 && w64u_replay_state() == W64U_RP_SENT, "replay built %d times", gBuilds);
        printf("replay: armed by the first captured frame after the time, the next frame captured, built once, sent "
               "once\n");
        n = w64u_report(Report, sizeof(Report));
        Fr = FindSection(Report, W64UMD_S_FRAME, &i);
        CHECK(Fr != NULL && Fr->Events == 1 && Fr->Draws == 1 && Fr->Number == 5, "frame 5: %u",
              Fr != NULL ? Fr->Number : 0);
        /* a present without draws keeps it */
        ((FN)gDxgi[W64D_DXGI_PRESENT])((ULONG64)(uintptr_t)&Present, 0, 0, 0, 0, 0, 0, 0);
        n = w64u_report(Report, sizeof(Report));
        Fr = FindSection(Report, W64UMD_S_FRAME, &i);
        CHECK(Fr != NULL && Fr->Number == 5, "empty frame kept the capture");

        /* 3: the compile thread (4 shaders queued: vs, ps, ps2, the bad one; the duplicate and cs not) */
        for (i = 0; i < 2000 && __atomic_load_n(&gCompiles, __ATOMIC_RELAXED) < 4; i++) {
            usleep(1000);
        }
        usleep(5000);
        n = w64u_report(Report, sizeof(Report));
        Sum = FindSection(Report, W64UMD_S_SUMMARY, &i);
        Sh = FindSection(Report, W64UMD_S_SHADERS, &i);
        CHECK(Sum != NULL && Sh != NULL && i == 5, "shaders: %u", i);
        if (Sum != NULL && Sh != NULL && i == 5) {
            CHECK(Sum->ShadersCreated == 6 && Sum->ShadersDistinct == 5 && Sum->CompiledOk == 3 &&
                  Sum->CompileFailed == 1 && Sum->CompileSkipped == 1 && Sum->CompilePending == 0,
                  "compile summary %u %u %u %u %u %u", Sum->ShadersCreated, Sum->ShadersDistinct, Sum->CompiledOk,
                  Sum->CompileFailed, Sum->CompileSkipped, Sum->CompilePending);
            CHECK(Sh[0].Stage == 1 && Sh[0].Status == 0 && Sh[0].Tokens == 8 && Sh[0].OutBytes == 32 &&
                  Sh[0].DxbcInstructions == 2 * 16 + 2 && Sh[0].Draws == 7 && Sh[0].Binds == 1, "vs record");
            CHECK(Sh[1].Stage == 0 && Sh[1].Created == 2 && Sh[1].Draws == 1 && Sh[1].DxbcInstructions == 2 * 16 + 1,
                  "ps record");
            CHECK(Sh[3].Status == W64UMD_C_EXCEPTION && Sh[3].Detail == 0xC00000FD, "bad shader record");
            CHECK(Sh[4].Stage == 5 && Sh[4].Status == W64UMD_C_STAGE, "cs record");
            CHECK(Sum->Draws == 9 && Sum->DrawsIndexed == 4 && Sum->Devices == 2 && Sum->Frames == 7 &&
                  Sum->FramesWithDraws == 5 && Sum->UnknownHandles == 0, "draw summary %u %u %u %u %u", Sum->Draws,
                  Sum->DrawsIndexed, Sum->Frames, Sum->FramesWithDraws, Sum->UnknownHandles);
            CHECK(Sum->MaxBound[W64UMD_B_VB] == 1 && Sum->MaxBound[W64UMD_B_PS_SRV] == 1 &&
                  Sum->MaxBound[W64UMD_B_RTV] == 1 && Sum->MaxBound[W64UMD_B_VIEWPORTS] == 1, "bound maxima");
        }
        /* the stopped thread was replaced: one more shader still compiles */
        { static ULONG Late[3] = { 0x00010040, 3, 42 }; CALL8(W64D_CREATE_VS, gDevA, Late, hBad + 1, 0, &VsSig, 0, 0, 0); }
        for (i = 0; i < 2000 && __atomic_load_n(&gCompiles, __ATOMIC_RELAXED) < 5; i++) {
            usleep(1000);
        }
        CHECK(gCompiles == 5 && gStops == 1 && gThreads == 2, "compile threads: %d compiles, %d stops, %d threads",
              gCompiles, gStops, gThreads);

        /* the census path: a report follows the census (DestroyDevice of B sends) */
        n = (ULONG)gReports;
        C(W64D_DESTROY_DEVICE, gDevB, 0, 0, 0);
        CHECK(gReports == (int)n + 1 && WellFormed(gLastReport, gLastReportSize), "report with the census");
        {
            const W64UMD_CALLER *Cl = FindSection(gLastReport, W64UMD_S_CALLERS, &i);
            const W64UMD_MODULE *Md = FindSection(gLastReport, W64UMD_S_MODULES, &n);
            CHECK(Cl != NULL && i >= 2 && Cl[0].Depth >= 2 && Cl[0].F[0].Module == 1 && Md != NULL && n == 1 &&
                  strcmp(Md[0].Name, "observe_test") == 0, "call chains: %u, depth %u", i, Cl ? Cl[0].Depth : 0);
        }
        n = w64u_report(Report, sizeof(Report));
        Sum = FindSection(Report, W64UMD_S_SUMMARY, &i);
        CHECK(Sum != NULL && Sum->Devices == 1, "device B gone");
        if (argc > 1) {
            FILE *f = fopen(argv[1], "wb");
            fwrite(Report, 1, n, f);
            fclose(f);
        }
    }

    /* 4: cut reports */
    n = w64u_report(Report, sizeof(Report));
    for (i = sizeof(W64UMD_REPORT); i < n; i += 7) {
        ULONG m;
        memset(Report, 0xCC, sizeof(Report));
        m = w64u_report(Report, i);
        CHECK(m <= i && WellFormed(Report, m) && Report[i] == 0xCC, "cut report at %u: %u", i, m);
        CHECK(((W64UMD_REPORT *)Report)->Flags & W64UMD_RF_CUT, "cut flag at %u", i);
    }
    printf("observe test %s\n", gFail ? "FAILED" : "passed");
    return gFail != 0;
}

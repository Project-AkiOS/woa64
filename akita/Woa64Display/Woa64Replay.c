/*
 * Woa64Replay.c: stage 3 step A of the GPU bring-up, the replay. dwm.exe's user-mode driver (Woa64GpuUmd.dll) sends
 * one replay job (..\Woa64Gpu\umd\w64rj.h) in W64UMD_ESC_REPLAY escapes; the first complete one of the boot runs here
 * on a system thread of its own, through Woa64Gpu.sys's kernel interface (..\Woa64Gpu\kmd\w64csf.h: Woa64Gpu stays
 * the owner of the GPU): an address space of ours, the job's buffers, its tiler heap, its stream submitted once with
 * the job's timeout. The rendered target, the result and the job itself go to C:\Data; the traces say how it went.
 *
 * Step A1 (a captured dwm frame, drawn twice): the UMD marks the captured frame (W64UMD_ESC_MARK) from its present;
 * the flip that present makes (Present with Flags.Flip names its allocation, SetVidPnSourceAddress shows it) is
 * copied by the scanout worker (W64ReplayScanout): the reference. The job's two passes are compared with it
 * (..\Woa64Gpu\umd\w64rj_compare.h) into C:\Data\Woa64Replay-A1.txt (summary, each draw, a map of the 64x64
 * tiles), .tiles (the tiles' counts and CRCs), .gpu4.bgra and .ref4.bgra (4x reductions, rows of width / 4 pixels)
 * and .mask4 (compared pixels per 4x4 block, times 16); the full-size images (.bgra, .pass2.bgra, .ref.bgra) only
 * with UmdConfig W64UMD_CFG_REPLAY_FILES.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Nothing here touches the display path: the escape only copies (PASSIVE_LEVEL, the sender's thread) and the work is
 * done on our thread, which waits for the GPU at most the job's timeout (Woa64Gpu restarts the GPU after a job that
 * did not finish). Parameters\UmdConfig W64UMD_CFG_NO_REPLAY refuses every job.
 *
 * Trace tags (each once per boot, at most W64_RPL_TRACES lines in all):
 *   RPLR  job received: Kind<<32 | Bytes, Crc32<<32 | Flags
 *   RPLU  the UMD could not build one: reason (w64umd_esc.h), 0
 *   RPLX  refused or failed: reason<<32 | line, status       (reasons below)
 *   RPLB  buffers made: Buffers<<32 | Relocs, heap context VA
 *   RPLS  submitted: JobStatus<<32 | Microseconds, Fault<<32 | Extract
 *   RPLF  the job faulted: FaultAddress, Fault
 *   RPLC  the target: TargetCrc<<32 | Expected, Clear<<32 | Other
 *   RPLP  verdict: Pass<<32 | Sentinels, Stage<<32 | files written (bit 0 .bgra, 1 .res, 2 .job)
 *   RPLT  time: setup us<<32 | GPU jobs before, Restarts<<32 | HeapGrows
 *   RPLM  A1: the captured frame marked: Frame<<32 | the UMD's tick (ms, low 32 bits), 0
 *   RPLW  A1: the reference: State<<32 | Tie, Width<<32 | Height       (REF_* and the tie below; Width 0: none)
 *   RPLQ  A1: Verdict<<32 | Compared, Exact<<32 | Near                  (w64rj_a1_verdict)
 *   RPLD  A1: Different<<32 | MaxDiff, Tainted<<32 | Unwritten
 * RPLP's Pass for A1: 0, or the verdict when the job itself passed (it ran, statuses 0, no sentinel left in pass 1).
 */
#include "Woa64Display.h"
#include "../Woa64Gpu/umd/w64umd_esc.h"
#include "../Woa64Gpu/kmd/w64csf.h"
#define W64RJ_COPY(d, s, n) RtlCopyMemory((d), (s), (n))
#include "../Woa64Gpu/umd/w64rj_apply.h"
#include "../Woa64Gpu/umd/w64rj_compare.h"
#include <ntstrsafe.h>

#define W64_RPL_TRACES          24
#define W64_RPL_TAG             'R46W'
#define W64_DWM_NAME            0x006578652E6D7764ull   /* "dwm.exe" */

/* RPLX reasons */
#define RPLX_SWITCHED_OFF       1       /* UmdConfig NO_REPLAY */
#define RPLX_NOT_DWM            2
#define RPLX_CHUNK              3       /* malformed piece (size, order, total) */
#define RPLX_MEMORY             4
#define RPLX_THREAD             5
#define RPLX_CHECK              6       /* w64rj_check failed: status = its code */
#define RPLX_OPEN               7       /* \??\Woa64Gpu */
#define RPLX_INTERFACE          8
#define RPLX_NOT_READY          9       /* the GPU is not up, or another tiler */
#define RPLX_VM                 10
#define RPLX_BO                 11
#define RPLX_HEAP               12
#define RPLX_SUBMIT             13
#define RPLX_INFO               14      /* an A1 job without a usable INFO record */

/* the reference's state (RPLW) */
#define REF_NONE                0       /* no frame marked */
#define REF_MARKED              1       /* waiting for the flip of the frame's present */
#define REF_FLIP                2       /* that present seen: waiting for SetVidPnSourceAddress of its allocation */
#define REF_TIED                3       /* shown: waiting for the scanout worker */
#define REF_COPYING             4
#define REF_DONE                5
#define REF_FAILED              6       /* the worker could not read it (or no memory) */
/* the tie: 1 the flip shows the allocation the frame's present named; 2 the first flip after that present (its
   allocation was not known) */
#define W64_REF_WAIT_MS         3000

static volatile LONG    gRplTraces = W64_RPL_TRACES;
static KSPIN_LOCK       gRplLock;
static LONG             gRplState;      /* 0 waiting, 1 receiving, 2 running or done (the boot's one job) */
static UCHAR           *gRplBuf;
static ULONG            gRplTotal, gRplAt;

static volatile LONG    gRefOnce;       /* the boot's one mark */
static volatile LONG    gRefState;
static KEVENT           gRefDone;       /* set at REF_DONE or REF_FAILED (initialised by the mark) */
static PVOID            gRefAlloc;      /* the present's allocation (NULL: not known) */
static ULONG            gRefFrame, gRefTie, gRefMs;
static ULONG64          gRefMarkUs;
static UCHAR           *gRef;           /* Width * 4 bytes a row, PagedPool */
static ULONG            gRefWidth, gRefHeight;

static VOID RplTrace(ULONG Tag, ULONG64 A, ULONG64 B)
{
    if (InterlockedDecrement(&gRplTraces) >= 0) {
        Woa64Trace(Tag, A, B);
    }
}
#define RPL_TRACE(t, a, b) RplTrace(TAG4(t[0], t[1], t[2], t[3]), (ULONG64)(a), (ULONG64)(b))
#define RPL_FAIL(why, st) RPL_TRACE("RPLX", ((ULONG64)(why) << 32) | __LINE__, (ULONG)(st))

static ULONG64 Us(VOID)
{
    return (ULONG64)KeQueryInterruptTime() / 10;
}

/* \??\C:\Data\Woa64Replay-A<kind - 1>.<ext> (a kind the job checker refused: A9) */
static NTSTATUS RplWrite(ULONG Kind, const WCHAR *Ext, const VOID *Data, ULONG Size)
{
    static const WCHAR Prefix[] = L"\\??\\C:\\Data\\Woa64Replay-A";
    WCHAR Path[64];
    UNICODE_STRING U;
    OBJECT_ATTRIBUTES Oa;
    IO_STATUS_BLOCK Io;
    HANDLE h;
    NTSTATUS Status;
    ULONG n = ARRAYSIZE(Prefix) - 1, i;

    RtlCopyMemory(Path, Prefix, n * sizeof(WCHAR));
    Path[n++] = (WCHAR)(L'0' + (Kind == W64RJ_KIND_A0 || Kind == W64RJ_KIND_A1 ? Kind - 1 : 9));
    Path[n++] = L'.';
    for (i = 0; Ext[i] != 0 && n < ARRAYSIZE(Path) - 1; i++) {
        Path[n++] = Ext[i];
    }
    Path[n] = 0;
    RtlInitUnicodeString(&U, Path);
    InitializeObjectAttributes(&Oa, &U, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    Status = ZwCreateFile(&h, GENERIC_WRITE | SYNCHRONIZE, &Oa, &Io, NULL, FILE_ATTRIBUTE_NORMAL, 0, FILE_OVERWRITE_IF,
                          FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE | FILE_WRITE_THROUGH, NULL, 0);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Status = ZwWriteFile(h, NULL, NULL, NULL, &Io, (PVOID)Data, Size, NULL, NULL);
    if (NT_SUCCESS(Status) && Io.Information != Size) {
        Status = STATUS_DISK_FULL;
    }
    ZwClose(h);
    return Status;
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* step A1's reference                                                                                              */

/* escape W64UMD_ESC_MARK (PASSIVE_LEVEL, the sender's thread): the captured frame's present is about to go on */
NTSTATUS W64ReplayMark(const DXGKARG_ESCAPE *p, ULONG Size, BOOLEAN User, ULONG64 Name)
{
    W64UMD_MARK M;

    if (Size != sizeof(M) || Name != W64_DWM_NAME || (gUmdConfig & W64UMD_CFG_NO_REPLAY)) {
        return STATUS_INVALID_PARAMETER;
    }
    __try {
        if (User) {
            ProbeForRead(p->pPrivateDriverData, Size, sizeof(UCHAR));
        }
        RtlCopyMemory(&M, p->pPrivateDriverData, sizeof(M));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return STATUS_INVALID_PARAMETER;
    }
    if (M.Size != sizeof(M) || InterlockedCompareExchange(&gRefOnce, 1, 0) != 0) {
        return STATUS_NOT_SUPPORTED;
    }
    KeInitializeEvent(&gRefDone, NotificationEvent, FALSE);
    gRefFrame = M.Frame;
    gRefMarkUs = Us();
    InterlockedExchange(&gRefState, REF_MARKED);
    RPL_TRACE("RPLM", ((ULONG64)M.Frame << 32) | (ULONG)M.TickMs, 0);
    return STATUS_SUCCESS;
}

/* Present with Flags.Flip (PASSIVE_LEVEL): the first after the mark is the captured frame's */
VOID W64ReplayFlip(PVOID Alloc)
{
    if (gRefState == REF_MARKED) {
        gRefAlloc = Alloc;
        KeMemoryBarrier();
        (VOID)InterlockedCompareExchange(&gRefState, REF_FLIP, REF_MARKED);
    }
}

/* SetVidPnSourceAddress (any IRQL up to DIRQL): TRUE when this flip shows the captured frame */
BOOLEAN W64ReplaySourceAddress(PVOID Alloc)
{
    if (gRefState != REF_FLIP || (gRefAlloc != NULL && Alloc != gRefAlloc)) {
        return FALSE;
    }
    if (InterlockedCompareExchange(&gRefState, REF_TIED, REF_FLIP) != REF_FLIP) {
        return FALSE;
    }
    gRefTie = gRefAlloc != NULL ? 1 : 2;
    return TRUE;
}

/* the scanout worker (PASSIVE_LEVEL) shows that flip: Va its pixels (NULL: it cannot read them) */
VOID W64ReplayScanout(const UCHAR *Va, ULONG Width, ULONG Height, ULONG Pitch, ULONG Bpp)
{
    UCHAR *B = NULL;
    ULONG y;

    if (InterlockedCompareExchange(&gRefState, REF_COPYING, REF_TIED) != REF_TIED) {
        return;
    }
    if (Va != NULL && Bpp == 4 && Width != 0 && Height != 0 && Width <= 8192 && Height <= 8192 && Pitch >= Width * 4) {
        B = (UCHAR *)ExAllocatePoolWithTag(PagedPool, (SIZE_T)Width * 4 * Height, W64_RPL_TAG);
        if (B != NULL) {
            for (y = 0; y < Height; y++) {
                RtlCopyMemory(B + (SIZE_T)y * Width * 4, Va + (SIZE_T)y * Pitch, (SIZE_T)Width * 4);
            }
            gRefWidth = Width;
            gRefHeight = Height;
        }
    }
    gRef = B;
    gRefMs = (ULONG)((Us() - gRefMarkUs) / 1000);
    KeMemoryBarrier();
    InterlockedExchange(&gRefState, B != NULL ? REF_DONE : REF_FAILED);
    KeSetEvent(&gRefDone, 0, FALSE);
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* step A1's verdict                                                                                                */

typedef struct _RPL_TEXT {
    CHAR   *Buf;
    SIZE_T  Size, At;
} RPL_TEXT;

static VOID Say(RPL_TEXT *T, const CHAR *Format, ...)
{
    va_list Args;
    SIZE_T Left;

    if (T->Buf == NULL || T->At + 1 >= T->Size) {
        return;
    }
    va_start(Args, Format);
    (VOID)RtlStringCbVPrintfA(T->Buf + T->At, T->Size - T->At, Format, Args);
    va_end(Args);
    if (NT_SUCCESS(RtlStringCbLengthA(T->Buf + T->At, T->Size - T->At, &Left))) {
        T->At += Left;
    }
}

static VOID SayCounts(RPL_TEXT *T, const W64RJ_COUNTS *N)
{
    Say(T, "compared %u exact %u near %u different %u (max %u) tainted %u unwritten %u alpha %u\r\n", N->Compared,
        N->Exact, N->Near, N->Different, N->MaxDiff, N->Tainted, N->Unwritten, N->AlphaDiff);
}

/* T1, T2: the passes' targets as read back (H's stride). Returns the verdict; *Files gets bits 3.. of what it wrote
   (3 .txt, 4 .tiles, 5 .gpu4.bgra, 6 .ref4.bgra, 7 .mask4, 8 .pass2.bgra, 9 .ref.bgra) */
static ULONG RplA1(const W64RJ_HEADER *H, const W64RJ_A1INFO *I, const UCHAR *T1, const UCHAR *T2,
                   const W64RJ_RESULT *Res, ULONG *Files)
{
    LARGE_INTEGER Wait;
    W64RJ_COMPARE *C;
    W64RJ_TILES_HEADER *Th = NULL;
    W64RJ_TILE *Tiles = NULL;
    ULONG *Gpu4 = NULL, *Ref4 = NULL, Tx, Ty, W4, H4, State, Verdict = 0, i, x, y;
    UCHAR *Mask4 = NULL;
    const UCHAR *Ref = NULL;
    RPL_TEXT T;

    /* the reference, as far as it got */
    State = (ULONG)gRefState;
    if (gRefOnce != 0 && State != REF_DONE && State != REF_FAILED) {
        Wait.QuadPart = -10000ll * W64_REF_WAIT_MS;
        (VOID)KeWaitForSingleObject(&gRefDone, Executive, KernelMode, FALSE, &Wait);
        State = (ULONG)gRefState;
    }
    if (State == REF_DONE) {
        KeMemoryBarrier();
        Ref = gRef;
    }
    RPL_TRACE("RPLW", ((ULONG64)State << 32) | gRefTie,
              Ref != NULL ? ((ULONG64)gRefWidth << 32) | gRefHeight : 0);

    w64rj_tiles_of(H->TargetWidth, H->TargetHeight, &Tx, &Ty);
    W4 = H->TargetWidth / W64RJ_REDUCE;
    H4 = H->TargetHeight / W64RJ_REDUCE;
    C = (W64RJ_COMPARE *)ExAllocatePoolWithTag(PagedPool, sizeof(*C), W64_RPL_TAG);
    Th = (W64RJ_TILES_HEADER *)ExAllocatePoolWithTag(PagedPool, sizeof(*Th) + (SIZE_T)Tx * Ty * sizeof(W64RJ_TILE),
                                                     W64_RPL_TAG);
    Gpu4 = (ULONG *)ExAllocatePoolWithTag(PagedPool, (SIZE_T)W4 * H4 * 4 + 4, W64_RPL_TAG);
    Ref4 = (ULONG *)ExAllocatePoolWithTag(PagedPool, (SIZE_T)W4 * H4 * 4 + 4, W64_RPL_TAG);
    Mask4 = (UCHAR *)ExAllocatePoolWithTag(PagedPool, (SIZE_T)W4 * H4 + 4, W64_RPL_TAG);
    T.Size = 0x10000;
    T.At = 0;
    T.Buf = (CHAR *)ExAllocatePoolWithTag(PagedPool, T.Size, W64_RPL_TAG);
    if (C == NULL || Th == NULL || Gpu4 == NULL || Ref4 == NULL || Mask4 == NULL || T.Buf == NULL) {
        RPL_FAIL(RPLX_MEMORY, (SIZE_T)Tx * Ty);
        goto Out;
    }
    T.Buf[0] = 0;
    Tiles = (W64RJ_TILE *)(Th + 1);
    w64rj_compare(H, I, T1, T2, Ref, gRefWidth, gRefHeight, gRefWidth * 4, C, Tiles, Gpu4, Ref4, Mask4);
    Verdict = w64rj_a1_verdict(&C->All);
    RPL_TRACE("RPLQ", ((ULONG64)Verdict << 32) | C->All.Compared, ((ULONG64)C->All.Exact << 32) | C->All.Near);
    RPL_TRACE("RPLD", ((ULONG64)C->All.Different << 32) | C->All.MaxDiff,
              ((ULONG64)C->All.Tainted << 32) | C->All.Unwritten);

    /* the summary */
    Say(&T, "Woa64Replay A1: frame %u (marked %u), %u draws in the stream of %u listed (the frame had %u), target "
        "%ux%u format %u, job crc %08x flags %x\r\n", H->Frame, gRefFrame, I->Drawn, I->Draws, I->FrameDraws,
        H->TargetWidth, H->TargetHeight, I->Format, H->Crc32, H->Flags);
    Say(&T, "capture: %u snapshots (%u bytes), %u unknown, %u shadows\r\n", I->Snaps, I->SnapBytes, I->SnapsUnknown,
        I->Shadows);
    Say(&T, "job: stage %d status %08x job status %d, %u us on the GPU, fault %x at %llx, extract %x; pass 1: crc %08x "
        "sentinels %u; job pass %u\r\n", Res->Stage, (ULONG)Res->Status, Res->JobStatus, Res->Microseconds, Res->Fault,
        Res->FaultAddress, Res->Extract, Res->TargetCrc, Res->Sentinels, w64rj_passed(H, Res));
    Say(&T, "reference: state %u (5 copied), tie %u (1 the flip of the present's own allocation, 2 the first flip "
        "after it), %ux%u, copied %u ms after the mark\r\n", State, gRefTie, Ref != NULL ? gRefWidth : 0,
        Ref != NULL ? gRefHeight : 0, gRefMs);
    Say(&T, "verdict %u (2: every compared pixel within 1; 1: at most 1 in 1000 more than 1 apart; 0: fail or fewer "
        "than 4096 compared)\r\n", Verdict);
    Say(&T, "all (%ux%u): ", C->Width, C->Height);
    SayCounts(&T, &C->All);
    Say(&T, "draws (flags: 1 drawn, 2 pattern, 4 missing, 8 zeroed, 0x10 approximate, 0x20 clear; why: w64rj.h "
        "W64RJ_W_*):\r\n");
    for (i = 0; i < I->Draws && i < W64RJ_A1_DRAWS; i++) {
        const W64RJ_A1DRAW *D = &I->Draw[i];

        Say(&T, "  draw %2u (event %u) flags %02x why %2u  %4u,%4u-%4u,%4u  ", i, D->Index, D->Flags & 0xFF,
            W64RJ_D_WHY(D->Flags), D->X0, D->Y0, D->X1, D->Y1);
        if (D->Flags & W64RJ_D_DRAWN) {
            SayCounts(&T, &C->Draw[i]);
        } else {
            Say(&T, "not drawn\r\n");
        }
    }
    Say(&T, "tiles %ux%u of 64x64 ('.' exact, '-' within 1, 'x' different, ':' tainted only, '!' unwritten, ' ' "
        "nothing to compare):\r\n", C->TilesX, C->TilesY);
    for (y = 0; y < C->TilesY; y++) {
        CHAR Line[160];

        for (x = 0; x < C->TilesX && x < sizeof(Line) - 4; x++) {
            Line[x] = w64rj_tile_letter(&Tiles[y * C->TilesX + x].N);
        }
        Line[x++] = '|';
        Line[x] = 0;
        Say(&T, "  |%s\r\n", Line);
    }

    /* the files */
    if (NT_SUCCESS(RplWrite(H->Kind, L"txt", T.Buf, (ULONG)T.At))) {
        *Files |= 1u << 3;
    }
    RtlZeroMemory(Th, sizeof(*Th));
    Th->Magic = W64RJ_TILES_MAGIC;
    Th->Width = C->Width;
    Th->Height = C->Height;
    Th->TilesX = C->TilesX;
    Th->TilesY = C->TilesY;
    Th->Frame = H->Frame;
    Th->HaveReference = Ref != NULL;
    Th->All = C->All;
    if (NT_SUCCESS(RplWrite(H->Kind, L"tiles", Th, sizeof(*Th) + C->TilesX * C->TilesY * sizeof(W64RJ_TILE)))) {
        *Files |= 1u << 4;
    }
    W4 = C->Width / W64RJ_REDUCE;
    H4 = C->Height / W64RJ_REDUCE;
    if (NT_SUCCESS(RplWrite(H->Kind, L"gpu4.bgra", Gpu4, W4 * H4 * 4))) {
        *Files |= 1u << 5;
    }
    if (Ref != NULL && NT_SUCCESS(RplWrite(H->Kind, L"ref4.bgra", Ref4, W4 * H4 * 4))) {
        *Files |= 1u << 6;
    }
    if (NT_SUCCESS(RplWrite(H->Kind, L"mask4", Mask4, W4 * H4))) {
        *Files |= 1u << 7;
    }
    if (gUmdConfig & W64UMD_CFG_REPLAY_FILES) {
        if (NT_SUCCESS(RplWrite(H->Kind, L"pass2.bgra", T2, H->TargetStride * H->TargetHeight))) {
            *Files |= 1u << 8;
        }
        if (Ref != NULL && NT_SUCCESS(RplWrite(H->Kind, L"ref.bgra", Ref, gRefWidth * 4 * gRefHeight))) {
            *Files |= 1u << 9;
        }
    }

Out:
    if (T.Buf != NULL) {
        ExFreePoolWithTag(T.Buf, W64_RPL_TAG);
    }
    if (Mask4 != NULL) {
        ExFreePoolWithTag(Mask4, W64_RPL_TAG);
    }
    if (Ref4 != NULL) {
        ExFreePoolWithTag(Ref4, W64_RPL_TAG);
    }
    if (Gpu4 != NULL) {
        ExFreePoolWithTag(Gpu4, W64_RPL_TAG);
    }
    if (Th != NULL) {
        ExFreePoolWithTag(Th, W64_RPL_TAG);
    }
    if (C != NULL) {
        ExFreePoolWithTag(C, W64_RPL_TAG);
    }
    return Verdict;
}

/* the job, start to end (our thread, PASSIVE_LEVEL) */
static VOID RplRun(UCHAR *Job, ULONG Bytes)
{
    W64CSF_INTERFACE If;
    W64CSF_VM *Vm = NULL;
    W64CSF_BO Bo[W64RJ_BUFFERS_MOST];
    UCHAR *Cpu[W64RJ_BUFFERS_MOST];
    ULONG64 Va[W64RJ_BUFFERS_MOST], T0 = Us();
    W64GPU_INFO Info, After;
    W64GPU_HEAP Heap;
    W64GPU_RESULT R;
    W64RJ_RESULT Res;
    W64RJ_VIEW V;
    const W64RJ_HEADER *H = (const W64RJ_HEADER *)Job;
    UNICODE_STRING U;
    OBJECT_ATTRIBUTES Oa;
    IO_STATUS_BLOCK Io;
    HANDLE Gpu = NULL;
    UCHAR *Target = NULL, *Target2 = NULL;
    const W64RJ_A1INFO *A1 = NULL;
    ULONG i, Files = 0, TargetBytes = 0, Verdict = 0;
    NTSTATUS Status;
    int Check;

    RtlZeroMemory(&Res, sizeof(Res));
    RtlZeroMemory(&Heap, sizeof(Heap));
    RtlZeroMemory(&R, sizeof(R));
    RtlZeroMemory(&Info, sizeof(Info));
    RtlZeroMemory(&After, sizeof(After));
    Res.Magic = W64RJ_RESULT_MAGIC;
    Res.Kind = H->Kind;
    Res.Stage = W64RJ_S_RECEIVED;
    RPL_TRACE("RPLR", ((ULONG64)H->Kind << 32) | Bytes, ((ULONG64)H->Crc32 << 32) | H->Flags);

    Check = w64rj_check(Job, Bytes, &V);
    if (Check != 0) {
        Res.Stage = -W64RJ_S_CHECKED;
        Res.Status = Check;
        RPL_FAIL(RPLX_CHECK, Check);
        goto Done;
    }
    if (H->Kind == W64RJ_KIND_A1) {
        A1 = w64rj_a1info(&V);
        if (A1 == NULL) {
            Res.Stage = -W64RJ_S_CHECKED;
            Res.Status = STATUS_INVALID_PARAMETER;
            RPL_FAIL(RPLX_INFO, V.InfoBytes);
            goto Done;
        }
    }
    Res.Stage = W64RJ_S_CHECKED;

    /* Woa64Gpu's kernel interface */
    RtlInitUnicodeString(&U, L"\\??\\Woa64Gpu");
    InitializeObjectAttributes(&Oa, &U, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    Status = ZwCreateFile(&Gpu, GENERIC_READ | GENERIC_WRITE | SYNCHRONIZE, &Oa, &Io, NULL, 0, 0, FILE_OPEN,
                          FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0);
    if (!NT_SUCCESS(Status)) {
        Gpu = NULL;
        Res.Stage = -W64RJ_S_INTERFACE;
        Res.Status = Status;
        RPL_FAIL(RPLX_OPEN, Status);
        goto Done;
    }
    RtlZeroMemory(&If, sizeof(If));
    Status = ZwDeviceIoControlFile(Gpu, NULL, NULL, NULL, &Io, IOCTL_W64GPU_KERNEL_INTERFACE, NULL, 0, &If, sizeof(If));
    if (NT_SUCCESS(Status) && (If.Size != sizeof(If) || If.Version != W64CSF_VERSION || If.Submit == NULL)) {
        Status = STATUS_REVISION_MISMATCH;
    }
    if (NT_SUCCESS(Status)) {
        Status = w64csf_info(&If, &Info);
    }
    if (!NT_SUCCESS(Status)) {
        Res.Stage = -W64RJ_S_INTERFACE;
        Res.Status = Status;
        RPL_FAIL(RPLX_INTERFACE, Status);
        goto Done;
    }
    Res.GpuJobsBefore = Info.Jobs;
    if (!Info.Ready || (H->TilerFeatures != 0 && Info.TilerFeatures != H->TilerFeatures)) {
        Res.Stage = -W64RJ_S_INTERFACE;
        Res.Status = Info.Ready ? STATUS_REVISION_MISMATCH : STATUS_DEVICE_NOT_READY;
        RPL_FAIL(RPLX_NOT_READY, ((ULONG64)Info.TilerFeatures << 8) | Info.Ready);
        goto Done;
    }
    Res.Stage = W64RJ_S_INTERFACE;

    /* our address space, the job's buffers and heap, filled and relocated */
    Status = w64csf_vm_create(&If, &Vm);
    if (!NT_SUCCESS(Status)) {
        Vm = NULL;
        Res.Stage = -W64RJ_S_BUFFERS;
        Res.Status = Status;
        RPL_FAIL(RPLX_VM, Status);
        goto Done;
    }
    for (i = 0; i < H->Buffers; i++) {
        Status = w64csf_bo_create(&If, Vm, V.Buf[i].Bytes,
                                  (V.Buf[i].Flags & W64RJ_B_EXECUTE) ? W64CSF_BO_EXECUTE : 0, &Bo[i]);
        if (!NT_SUCCESS(Status)) {
            Res.Stage = -W64RJ_S_BUFFERS;
            Res.Status = Status;
            RPL_FAIL(RPLX_BO, ((ULONG64)i << 32) | (ULONG)Status);
            goto Done;
        }
        Cpu[i] = (UCHAR *)Bo[i].Cpu;
        Va[i] = Bo[i].GpuVa;
    }
    if (H->HeapChunks != 0) {
        Status = w64csf_heap_create(&If, Vm, H->HeapChunkBytes, H->HeapChunks, &Heap);
        if (!NT_SUCCESS(Status)) {
            Res.Stage = -W64RJ_S_BUFFERS;
            Res.Status = Status;
            RPL_FAIL(RPLX_HEAP, Status);
            goto Done;
        }
    }
    Res.Stage = W64RJ_S_BUFFERS;
    RPL_TRACE("RPLB", ((ULONG64)H->Buffers << 32) | H->Relocs, Heap.ContextVa);
    w64rj_load(&V, Cpu, Va, Heap.ContextVa, Heap.FirstChunkVa);
    KeMemoryBarrier();
    Res.Stage = W64RJ_S_RELOCATED;
    Res.SetupUs = (ULONG)(Us() - T0);

    /* the one submission */
    Status = w64csf_submit(&If, Vm, Va[H->StreamBuffer] + H->StreamOffset, H->StreamBytes, H->TimeoutMs, &R);
    Res.Status = Status;
    Res.JobStatus = R.Status;
    Res.Microseconds = R.Microseconds;
    Res.Fault = R.Fault;
    Res.Extract = R.Extract;
    Res.FaultAddress = R.FaultAddress;
    if (!NT_SUCCESS(Status)) {
        Res.Stage = -W64RJ_S_SUBMITTED;
        RPL_FAIL(RPLX_SUBMIT, Status);
        goto Done;
    }
    Res.Stage = W64RJ_S_SUBMITTED;
    RPL_TRACE("RPLS", ((ULONG64)(ULONG)R.Status << 32) | R.Microseconds, ((ULONG64)R.Fault << 32) | R.Extract);
    if (R.Status != 0 || R.FaultAddress != 0) {
        RPL_TRACE("RPLF", R.FaultAddress, R.Fault);
    }
    (VOID)w64csf_info(&If, &After);
    Res.Restarts = After.Restarts;

    /* the target, read back whatever the job's status (what it wrote so far is the evidence) */
    TargetBytes = H->TargetStride * H->TargetHeight;
    Target = (UCHAR *)ExAllocatePoolWithTag(PagedPool, TargetBytes, W64_RPL_TAG);
    if (A1 != NULL) {
        Target2 = (UCHAR *)ExAllocatePoolWithTag(PagedPool, TargetBytes, W64_RPL_TAG);
        if (Target2 != NULL) {
            RtlCopyMemory(Target2, Cpu[A1->Target2Buffer], TargetBytes);
        } else {
            RPL_FAIL(RPLX_MEMORY, TargetBytes);
        }
    }
    if (Target != NULL) {
        RtlCopyMemory(Target, Cpu[H->TargetBuffer], TargetBytes);
        w64rj_stats(H, Target, &Res);
        RPL_TRACE("RPLC", ((ULONG64)Res.TargetCrc << 32) | Res.Expected, ((ULONG64)Res.Clear << 32) | Res.Other);
    } else {
        RPL_FAIL(RPLX_MEMORY, TargetBytes);
    }
    Res.Stage = W64RJ_S_DONE;

Done:
    if (Vm != NULL) {
        w64csf_vm_destroy(&If, Vm);
    }
    if (Gpu != NULL) {
        ZwClose(Gpu);
    }
    Res.Pass = Target != NULL ? w64rj_passed(H, &Res) : 0;
    if (A1 != NULL && Target != NULL && Target2 != NULL) {
        Verdict = RplA1(H, A1, Target, Target2, &Res, &Files);
        Res.Pass = Res.Pass ? Verdict : 0;
        Res.Reserved[0] = Verdict;
        Res.Reserved[1] = (ULONG)gRefState;
    } else if (A1 != NULL) {
        Res.Pass = 0;
    }
    if (Target != NULL && (A1 == NULL || (gUmdConfig & W64UMD_CFG_REPLAY_FILES)) &&
        NT_SUCCESS(RplWrite(H->Kind, L"bgra", Target, TargetBytes))) {
        Files |= 1;
    }
    if (NT_SUCCESS(RplWrite(H->Kind, L"res", &Res, sizeof(Res)))) {
        Files |= 2;
    }
    if (NT_SUCCESS(RplWrite(H->Kind, L"job", Job, Bytes))) {
        Files |= 4;
    }
    RPL_TRACE("RPLP", ((ULONG64)Res.Pass << 32) | Res.Sentinels, ((ULONG64)(ULONG)Res.Stage << 32) | Files);
    RPL_TRACE("RPLT", ((ULONG64)Res.SetupUs << 32) | Res.GpuJobsBefore, ((ULONG64)After.Restarts << 32) | After.HeapGrows);
    if (Target != NULL) {
        ExFreePoolWithTag(Target, W64_RPL_TAG);
    }
    if (Target2 != NULL) {
        ExFreePoolWithTag(Target2, W64_RPL_TAG);
    }
}

static VOID W64ReplayThread(PVOID Context)
{
    UNREFERENCED_PARAMETER(Context);
    RplRun(gRplBuf, gRplTotal);
    ExFreePoolWithTag(gRplBuf, W64_RPL_TAG);
    gRplBuf = NULL;
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* a piece of the job (escape W64UMD_ESC_REPLAY, PASSIVE_LEVEL, the sender's thread): copied; the last one starts the
 * thread. Name: the sending process's first 8 characters */
NTSTATUS W64ReplayEscape(const DXGKARG_ESCAPE *p, ULONG Size, BOOLEAN User, ULONG64 Name)
{
    W64UMD_CHUNK *C;
    UCHAR *Buf = NULL;
    NTSTATUS Status = STATUS_SUCCESS;
    BOOLEAN Start = FALSE;
    OBJECT_ATTRIBUTES Oa;
    HANDLE Thread;
    KIRQL Irql;

    if (gUmdConfig & W64UMD_CFG_NO_REPLAY) {
        if (InterlockedCompareExchange(&gRplState, 2, 0) == 0) {
            RPL_FAIL(RPLX_SWITCHED_OFF, 0);
        }
        return STATUS_NOT_SUPPORTED;
    }
    if (Name != W64_DWM_NAME) {
        RPL_FAIL(RPLX_NOT_DWM, (ULONG)Name);
        return STATUS_ACCESS_DENIED;
    }
    if (Size < sizeof(W64UMD_CHUNK) || Size > sizeof(W64UMD_CHUNK) + W64UMD_CHUNK_DATA) {
        RPL_FAIL(RPLX_CHUNK, Size);
        return STATUS_INVALID_PARAMETER;
    }
    C = (W64UMD_CHUNK *)ExAllocatePoolWithTag(NonPagedPoolNx, Size, W64_RPL_TAG);
    if (C == NULL) {
        return STATUS_NO_MEMORY;
    }
    __try {
        if (User) {
            ProbeForRead(p->pPrivateDriverData, Size, sizeof(UCHAR));
        }
        RtlCopyMemory(C, p->pPrivateDriverData, Size);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ExFreePoolWithTag(C, W64_RPL_TAG);
        return STATUS_INVALID_PARAMETER;
    }
    if (C->Size != Size || C->Length != Size - sizeof(*C) || C->Total > W64UMD_REPLAY_LIMIT ||
        C->Offset > C->Total || C->Length > C->Total - C->Offset || (C->Total != 0 && C->Length == 0)) {
        RPL_FAIL(RPLX_CHUNK, ((ULONG64)C->Offset << 32) | C->Total);
        ExFreePoolWithTag(C, W64_RPL_TAG);
        return STATUS_INVALID_PARAMETER;
    }
    if (C->Total == 0) {
        /* the UMD could not build its job: told once */
        if (InterlockedCompareExchange(&gRplState, 2, 0) == 0) {
            RPL_TRACE("RPLU", C->Reserved, 0);
        }
        ExFreePoolWithTag(C, W64_RPL_TAG);
        return STATUS_SUCCESS;
    }
    if (C->Offset == 0 && gRplState == 0) {
        Buf = (UCHAR *)ExAllocatePoolWithTag(NonPagedPoolNx, C->Total, W64_RPL_TAG);
        if (Buf == NULL) {
            RPL_FAIL(RPLX_MEMORY, C->Total);
            ExFreePoolWithTag(C, W64_RPL_TAG);
            return STATUS_NO_MEMORY;
        }
    }
    KeAcquireSpinLock(&gRplLock, &Irql);
    if (Buf != NULL && gRplState == 0) {
        gRplState = 1;
        gRplBuf = Buf;
        gRplTotal = C->Total;
        gRplAt = 0;
        Buf = NULL;
    }
    if (gRplState != 1) {
        Status = STATUS_NOT_SUPPORTED;                  /* the boot's job came already (or never will) */
    } else if (C->Total != gRplTotal || C->Offset != gRplAt) {
        Status = STATUS_INVALID_PARAMETER;
    } else {
        RtlCopyMemory(gRplBuf + gRplAt, C + 1, C->Length);
        gRplAt += C->Length;
        if (gRplAt == gRplTotal) {
            gRplState = 2;
            Start = TRUE;
        }
    }
    KeReleaseSpinLock(&gRplLock, Irql);
    if (Status == STATUS_INVALID_PARAMETER) {
        RPL_FAIL(RPLX_CHUNK, ((ULONG64)C->Offset << 32) | gRplAt);
    }
    ExFreePoolWithTag(C, W64_RPL_TAG);
    if (Buf != NULL) {
        ExFreePoolWithTag(Buf, W64_RPL_TAG);
    }
    if (Start) {
        InitializeObjectAttributes(&Oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
        Status = PsCreateSystemThread(&Thread, THREAD_ALL_ACCESS, &Oa, NULL, NULL, W64ReplayThread, NULL);
        if (NT_SUCCESS(Status)) {
            ZwClose(Thread);
        } else {
            RPL_FAIL(RPLX_THREAD, Status);
            ExFreePoolWithTag(gRplBuf, W64_RPL_TAG);
            gRplBuf = NULL;
        }
    }
    return Status;
}

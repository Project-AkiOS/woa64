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
 * Step A2: the mark names the surfaces of other processes the frame read (their allocations' kernel handles in dwm);
 * a thread started by the mark copies each (Woa64Wddm.c: W64SurfaceCopy) right away, and the job's W64RJ_R_SURFACE
 * records are filled from those copies when it is loaded (the pass's pattern for one that could not be read).
 * (r160) Such a surface is in no segment at all: nothing ever sends it to the GPU, so the memory manager never pages
 * it in (nor tells us of it); it lives in its backing store, which the rasterizer reaches through its lock (in
 * WDDM 2.0 a lock of an allocation that is not resident maps the backing store, no DDI involved). So the UMD locks
 * each surface as the rasterizer does and sends its address with the mark; the mark (in dwm's thread) locks those
 * pages (MmProbeAndLockPages under SEH: the address is only trusted that far) and maps them; they are copied from
 * there, or mapped in place, and let go after the copy, with the cycle, or when dwm goes (DxgkDdiDestroyProcess).
 *
 * Step B0 (UmdConfig W64UMD_CFG_REPLAY_LOOP): every Nth frame of dwm marked and replayed, the whole boot, one at a
 * time (a job that comes while one runs, or whose frame was not marked, is dropped: BUSY). Each job's address space,
 * buffers and heap are made for it and destroyed after it (the kernel interface frees only whole spaces, and a heap
 * reused across jobs is untried); nothing is kept between replays but the statistics. No file per replay: the
 * statistics go to C:\Data\Woa64Replay-B0.txt after the first replay, every 10th and when the loop stops, and the
 * first replay whose verdict is 0 is written as A1's files with the name B0-bad, then up to 3 more of each class
 * (B0-bad-all1.., nearly every pixel different; B0-bad-fair1..; B0-bad-other1..). The loop stops for good at the first
 * fault, timeout or failure to run a job (the UMD hears it in its next job's answer).
 *
 * With UmdConfig W64UMD_CFG_REPLAY_KEEP too (the groundwork of step B1): the loop's address space, buffers and tiler
 * heap are kept across replays (buffers reused when big enough, the heap reset between jobs, everything given up after
 * any failure); each SURFACE record whose buffer holds only that surface is mapped in place instead (its pages,
 * carve-out included, imported read-only into the space after the processors' caches are cleaned over them; checked
 * not moved after the job), else read when the job is loaded; and the UMD draws once where nothing else stands in.
 * Buffers are cached for the processors in every mode (Woa64Gpu interface version 2): cleaned after loading,
 * invalidated before the read-back; the targets are compared where they are, and a kept buffer the job does not use
 * stays for the next one.
 *
 * Cut 1 (UmdConfig W64UMD_CFG_REPLAY_SHOW, with LOOP and KEEP): a replay that is complete and verified goes to the
 * panel once, in place of its own frame's flip, if the panel has had no other write since that flip (Woa64Wddm.c,
 * W64Show: the scanout worker writes it and checks it by CRC). A fault, a timeout, verdict 0, a pixel not compared
 * or a surface not read never reaches the panel: the rasterizer's picture stays. A flip after the frame's that put the
 * same picture on the panel (dwm presents still frames again) does not count as another write: the primary's CRC is
 * checked against the reference's before showing (W64_SHOW_RESULT Checked, Same).
 *
 * Why a surface's draw differs (B0 r163: every difference in draw 0, the surface's, while apps drew): each surface
 * of another process is checksummed at six points (RPL_CRC_*: the mark, the frame's present, its scanout, the copy
 * after the mark, and right before and after the job), and the loop counts the verdicts by when the surface changed
 * and by what the GPU read; only a replay whose surface stayed the same from the mark to the scanout and was read as
 * it was at the mark is a fair one. UmdConfig W64UMD_CFG_REPLAY_SNAP draws the job from the copy made right after the
 * mark (in write-combined buffers, no cache cleaning) instead of the live pages at the job's time.
 *
 * Pins of another process's pages end by a bound of their own: W64_PIN_MOST_MS after the last mark (the UMD stopped
 * sending jobs), and when that process exits (a process notification of ours, called in its last thread before its
 * address space goes; DxgkDdiDestroyProcess is not that bound: dxgkrnl may call it later, from another context).
 *
 * The set-up of a kept loop: buffers stay from job to job, a data record that carries its CRC (W64RJ_DATA_SAME) is
 * not copied again into a kept buffer that still holds it, and the caches are cleaned over what the load wrote only
 * (a new buffer whole, once).
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Nothing here touches the display path: the escapes only copy (PASSIVE_LEVEL, the sender's thread) and the work is
 * done on our threads, which wait for the GPU at most the job's timeout (Woa64Gpu restarts the GPU after a job that
 * did not finish). Parameters\UmdConfig W64UMD_CFG_NO_REPLAY refuses every job.
 *
 * Trace tags of A0 and A1 (each once per boot, at most W64_RPL_TRACES lines in all):
 *   RPLR  job received: Kind<<32 | Bytes, Crc32<<32 | Flags
 *   RPLU  the UMD could not build one: reason (w64umd_esc.h), 0
 *   RPLX  refused or failed: reason<<32 | line, status       (reasons below; B0 too)
 *   RPLB  buffers made: Buffers<<32 | Relocs, heap context VA
 *   RPLS  submitted: JobStatus<<32 | Microseconds, Fault<<32 | Extract
 *   RPLF  the job faulted: FaultAddress, Fault
 *   RPLC  the target: TargetCrc<<32 | Expected, Clear<<32 | Other
 *   RPLP  verdict: Pass<<32 | Sentinels, Stage<<32 | files written (bit 0 .bgra, 1 .res, 2 .job, 3.. A1's)
 *   RPLT  time: setup us<<32 | GPU jobs before, Restarts<<32 | HeapGrows
 *   RPLM  A1: the captured frame marked: Frame<<32 | the UMD's tick (ms, low 32 bits),
 *         first lock failure's status<<32 | surfaces locked<<8 | surfaces named
 *   RPLW  A1: the reference: State<<32 | Tie, Width<<32 | Height       (REF_* and the tie below; Width 0: none)
 *   RPLV  A2: the surfaces: Wanted<<32 | Read, Km of the first<<32 | its copy's ms after the mark
 *   RPLQ  A1: Verdict<<32 | Compared, Exact<<32 | Near                  (w64rj_a1_verdict)
 *   RPLD  A1: Different<<32 | MaxDiff, Tainted<<32 | Unwritten
 * RPLP's Pass for A1: 0, or the verdict when the job itself passed (it ran, statuses 0, no sentinel left in pass 1).
 * Trace tags of B0 (at most W64_LOOP_TRACES lines):
 *   RPLO  the loop's first job: N<<32 | Frame, 0
 *   RPLL  after every 10th replay: Replays<<32 | verdicts 2, (verdicts 1 + verdicts 0)<<32 | worst Different
 *   RPLZ  the loop stopped: W64RJ_STOP_*<<32 | Replays, JobStatus<<32 | Fault
 * Trace tags of cut 1 (at most 12 lines):
 *   RPLY  shown or tried: target CRC<<32 | reference CRC (rows of Width * 4 bytes; equal when exact),
 *         CRC of the panel's lines as written<<32 | as read back from the framebuffer (equal: on the panel)
 *   RPLK  W64_SHOW_* (1 shown) or RPL_SHOW_REFUSED + why<<32 | lines read back every Nth (1: all) or the verdict,
 *         write us<<32 | read-back us, or (refused) Tainted<<32 | Unwritten
 */
#include "Woa64Display.h"
#include "../Woa64Gpu/umd/w64umd_esc.h"
#include "../Woa64Gpu/kmd/w64csf.h"
#define W64RJ_COPY(d, s, n) RtlCopyMemory((d), (s), (n))
#include "../Woa64Gpu/umd/w64rj_apply.h"
#include "../Woa64Gpu/umd/w64rj_compare.h"
#include <ntstrsafe.h>

#define W64_RPL_TRACES          24
#define W64_LOOP_TRACES         60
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

/* cut 1: why a replay was not put on the panel (RPL_SHOW_REFUSED + why; W64_SHOW_* below it) */
#define RPL_SHOW_REFUSED        0x10u
#define RPL_SHOW_NO_REFERENCE   1u      /* not compared with its own frame's flip */
#define RPL_SHOW_VERDICT        2u      /* verdict 0 */
#define RPL_SHOW_PARTIAL        3u      /* not every pixel compared: tainted, unwritten, or a reference of another size */
#define RPL_SHOW_UNVERIFIED     4u      /* a surface not read, or moved under the GPU */
#define RPL_SHOW_NOT_ON_PANEL   5u      /* its flip never reached the panel */
#define RPL_SHOW_WHYS           6u

/*
 * The surfaces of other processes over one cycle (the r163 follow-up: 45 of 50 replays verdict 0, every difference in
 * the surface's draw, while apps drew). Each pinned surface's content is checked (CRC) at the mark (dwm's present,
 * before it goes on to the rasterizer), when the frame's flip reaches us (DxgkDdiPresent), when the scanout worker
 * reads that flip (it is on the panel: the rasterizer is done with the frame), in the copy the job draws from (SNAP),
 * and in the live pages just before and after the GPU reads them (KEEP without SNAP). The rasterizer samples the
 * surface somewhere between the mark and the scanout: a surface the same at all three was read as it was at the
 * mark, whenever that happened; one that changed in that window has no single content the frame can be judged by.
 */
#define RPL_CRC_MARK            0
#define RPL_CRC_PRESENT         1
#define RPL_CRC_SCAN            2
#define RPL_CRC_COPY            3
#define RPL_CRC_JOB0            4
#define RPL_CRC_JOB1            5
#define RPL_CRCS                6
/* a replay by how its surfaces changed (the worst of them) */
#define RPL_SC_NONE             0       /* no surface of another process */
#define RPL_SC_STABLE           1       /* the same at the mark, the present and the scanout */
#define RPL_SC_LATE             2       /* the same at the mark and the present, changed before the scanout */
#define RPL_SC_EARLY            3       /* changed between the mark and the present */
#define RPL_SC_UNKNOWN          4       /* not every point taken (not pinned, or the lock was busy) */
#define RPL_SCS                 5
/* and by what the GPU read */
#define RPL_SRC_NONE            0       /* no surface */
#define RPL_SRC_MARK            1       /* the content of the mark */
#define RPL_SRC_SCAN            2       /* the content of the scanout (not the mark's) */
#define RPL_SRC_OTHER           3       /* neither */
#define RPL_SRC_MOVING          4       /* the live pages changed while the GPU read them */
#define RPL_SRC_UNKNOWN         5
#define RPL_SRCS                6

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
#define W64_SURF_WAIT_MS        3000
#define W64_MARK_STALE_US       5000000ull      /* B0: a mark whose job did not come this long after is dropped */

static volatile LONG    gRplTraces = W64_RPL_TRACES;
static volatile LONG    gLoopTraces = W64_LOOP_TRACES;
static KSPIN_LOCK       gRplLock;
static LONG             gRplState;      /* 0 waiting, 1 receiving, 2 running or done (the boot's one job) */
static UCHAR           *gRplBuf;
static ULONG            gRplTotal, gRplAt;

/* one marked frame (a cycle): its reference and its surfaces.
 * Who owns what: a cycle is set up (Mark) and torn down (CycleReset) only by the holder of gCycleLock, which the
 * escapes from dwm only try to take (busy otherwise: dwm never waits on it). From REF_MARKED to REF_TIED the state
 * moves by compare-exchange only (Flip, SourceAddress); at REF_COPYING the scanout worker owns gRef until it sets
 * DONE or FAILED; then the job's thread reads it. gSurf and gSurfN are written by Mark before the copy thread
 * starts, owned by that thread while gSurfCopying is 1, and read (the job's load, B0's statistics) or freed
 * (CycleReset) only after it is 0. B0: a cycle cannot be torn down by a mark while its job runs (gLoopBusy, set
 * under gCycleLock) */
static volatile LONG    gCycleInit;
static FAST_MUTEX       gCycleLock;
static volatile LONG    gRefOnce;       /* A1: the boot's one mark */
static volatile LONG    gRefState;
static KEVENT           gRefDone;       /* set at REF_DONE or REF_FAILED */
static PVOID            gRefAlloc;      /* the present's allocation (NULL: not known) */
static ULONG            gRefFrame, gRefTie, gRefMs;
static volatile LONG    gRefEarly;      /* gRefAlloc came with the mark (the direct path): 2 when the flip was another */
static ULONG            gEarlySent, gEarlyKnown, gEarlyWrong;
static ULONG64          gRefMarkUs;
static UCHAR           *gRef;           /* Width * 4 bytes a row, PagedPool */
static ULONG            gRefWidth, gRefHeight;
static volatile LONG    gRefPanel, gRefOnPanel;     /* cut 1: PanelSeq once the frame's flip was on the panel */
static volatile LONG    gShowTraces = 12;

typedef struct _RPL_SURF {
    ULONG       Km, Width, Height, Ms;  /* Ms: copied this long after the mark */
    NTSTATUS    Status;                 /* of the copy (STATUS_PENDING: not tried yet) */
    UCHAR      *Data;                   /* Width * 4 bytes a row, PagedPool */
    /* the surface's pages in the marking process, locked by the mark (from the address the UMD's lock gave): the
       copy, the job's direct read and the mapping in place read them, under gPinLock shared */
    PMDL        Pin;
    const UCHAR *PinVa;                 /* its system mapping (made with the lock) */
    ULONG       PinWidth, PinHeight, PinPitch, PinBpp;  /* PinBpp 1: an A8 texture, read as 0, 0, 0, A pixels */
    NTSTATUS    PinStatus;              /* of the lock (STATUS_PENDING: no address sent) */
    /* its content's CRC at the points of the cycle (RPL_CRC_*; RplCrc over Width * 4 bytes a row), when each was
       taken (us after the mark) and how long it took; bit k of CrcHave: point k taken */
    ULONG       Crc[RPL_CRCS], CrcAt[RPL_CRCS], CrcCost[RPL_CRCS];
    volatile LONG CrcHave;
} RPL_SURF;

static RPL_SURF         gSurf[W64UMD_MARK_SURFACES];
static ULONG            gSurfN;
static PEPROCESS        gSurfProcess;   /* the marking process (a key for the lookup only) */
static volatile LONG    gSurfCopying;
static KEVENT           gSurfDone;      /* set when no copy is under way */
/* the pins: set by the mark (exclusive, tried only), read shared by the copy thread and by the job from its load to
   its read-back, released exclusively (after the copy, with the cycle, when the marking process goes). A process
   must not end with pages of it still locked: the release on its way out (W64ReplayProcessGone) waits for the job */
static ERESOURCE        gPinLock;
static volatile LONG    gPins;          /* surfaces locked now */

/* B0 */
static W64RJ_LOOP       gLoop;
static volatile LONG    gLoopBusy;      /* a job of the loop is running */
static volatile LONG    gLoopStop;      /* W64RJ_STOP_*: the loop ended */
static volatile LONG    gLoopStarted, gLoopBadWritten;
#define RPL_BAD_EACH            3       /* B0: bad replays kept a class after the first */

/* what one run gave (B0's statistics, A1's files) */
typedef struct _RPL_OUT {
    LONG    Stage, Status, JobStatus;
    ULONG   Fault, Frame, Verdict, Pass;
    ULONG64 FaultAddress;
    ULONG   SetupUs, GpuUs, CompareUs;
    ULONG   AllocUs, WaitUs, LoadUs, ReadUs, CmpUs;     /* SetupUs = Alloc + Wait + Load; CompareUs = Read + Cmp */
    BOOLEAN Compared, HaveRef, Kept;
    ULONG   RefMs, Passes;
    ULONG   SurfWanted, SurfRead;
    ULONG   Imported, ImportFailed, ImportMoved;
    W64RJ_COUNTS All;
    ULONG   RefCrc;                     /* cut 1: the reference's CRC (rows of Width * 4 bytes) */
    ULONG   Show;                       /* W64_SHOW_*, or RPL_SHOW_REFUSED + why (0: not tried) */
    ULONG   ShowWriteUs, ShowReadUs;
    BOOLEAN ShowMatch;                  /* the panel read back as written */
    BOOLEAN ShowChecked, ShowSame;      /* later flips checked against the reference; the same picture */
    ULONG   ShowSameUs;
    /* the surfaces over the cycle (RPL_SC_*, RPL_SRC_*); Fair: no surface, or stable and read as at the mark */
    BOOLEAN Snap, Judged, Fair;
    ULONG   SurfClass, SrcClass;
    /* AllocUs in parts: the interface and space, the surfaces mapped in place (of it: their caches cleaned), the
       buffers made or found, the heap made or reset */
    ULONG   OpenUs, ImportUs, ImportCleanUs, BuffersUs, HeapUs;
    /* LoadUs in parts: the records and relocations (the rest: the cleaning); bytes copied, left as they were (the
       same CRC in a kept buffer), filled, and cleaned */
    ULONG   LoadedUs, CopiedBytes, SameBytes, FilledBytes, CleanBytes;
    /* step B: the job's base (RPL_SB_*: 0 bound, or why not), the wait for it and its copy */
    BOOLEAN StepB, Clears;
    ULONG   SbWhy, SbWaitUs, SbCopyUs;
} RPL_OUT;

/* the GPU side of a run: Woa64Gpu's interface, our address space, its heap, the buffers. One run's (made and freed
 * with it), or, with UmdConfig LOOP + KEEP, the loop's (gKeep: kept across replays, only the loop's thread touches
 * it, one job at a time; given up after any failure) */
typedef struct _RPL_GPU {
    W64CSF_INTERFACE If;
    HANDLE      Gpu;
    W64CSF_VM  *Vm;
    W64GPU_HEAP Heap;
    BOOLEAN     HeapMade;
    W64CSF_BO   Bo[W64RJ_BUFFERS_MOST];         /* (Bytes 0: none) */
    BOOLEAN     Fresh[W64RJ_BUFFERS_MOST];      /* made, not yet cleaned whole (its zeroes may be in the caches) */
    W64CSF_BO   Tgt[4];                         /* W64RJ_F_INPLACE: one target for each flip buffer (gBase's slot);
                                                   it is in Bo[] while a job into that buffer runs */
    W64CSF_BO   Off[W64RJ_KEPT_MOST];           /* W64RJ_R_KEPT: the frames' other targets, kept between jobs
                                                   (gOff's slot); in Bo[] while a job that names it runs */
} RPL_GPU;

/* W64RJ_R_KEPT: what RPL_GPU.Off[slot] holds: the content of the sending process's resource (Id, Serial) as the
   jobs drew it, of generation Gen (-1: none, or a job is writing it). The sender counts a generation for every
   frame that wrote the resource; ours follows only through whole jobs that carried the writes */
#define RPL_OFF_BYTES_MOST  0x2000000u          /* of all of them (the space holds the jobs' buffers too) */
static struct {
    ULONG   Id, Serial, Bytes;
    LONG    Gen;
    ULONG64 Us;                                 /* last named by a job */
} gOff[W64RJ_KEPT_MOST];
static PEPROCESS gOffProcess;                   /* whose resources they are (a key only) */
static LONGLONG  gOffProcessTime, gSurfProcessTime;    /* ... with its creation time (an address comes again) */
static volatile LONG gOffDrop;                  /* a shown frame was found off: none of them is trusted any more */
static struct {
    ULONG   Records, Needs, Valid, NoSlot, GenOff, Fresh, Started, Advanced, Lost, Evicted, Jobs, JobsMissing;
    LONG    GenSeen[8];                         /* the first generations apart: ours, the job's */
    ULONG   Sent, SentNeeds, SentWrites;        /* as the jobs' INFO counts them */
} gOffStat;

static RPL_GPU          gKeep;

/* a buffer mapped in place (step B1's groundwork): a surface's pages imported for one job */
typedef struct _RPL_IMPORT {
    ULONG64 GpuVa;
    ULONG   Km;
    LONG    Moves;
    BOOLEAN Kept;                               /* gKeepMap's: stays mapped after the job */
} RPL_IMPORT;

/*
 * The pinned surfaces' mappings, kept across jobs (gKeep's address space only; used by the one job at a time).
 * A surface's pages are locked again at every mark; when they are the same pages as last time the Mali's mapping
 * of them is still right and is used as it is (w11-132: mapping the surfaces anew took most of a job's time).
 * Between marks the pages are not held and the mapping may point at pages that went elsewhere: nothing reads
 * through it then, and an entry whose pages differ at its next use is dropped. Read-only mappings.
 */
#define RPL_KEEPMAP_MOST    16

typedef struct _RPL_KEEPMAP {
    ULONG       Km, Pages;
    ULONG64     GpuVa;
    PFN_NUMBER *Pfn;                            /* (NULL: free) */
    ULONG       Used;
} RPL_KEEPMAP;

static RPL_KEEPMAP  gKeepMap[RPL_KEEPMAP_MOST];
static ULONG        gKeepMapUse, gKeepMapHits, gKeepMapMisses;

/* what the job's SURFACE records are filled from */
typedef struct _RPL_READ {
    BOOLEAN Marked;                     /* the job's frame is the marked one: its surfaces are gSurf's */
    BOOLEAN Direct;                     /* no copies at the mark (KEEP): read the surface now */
} RPL_READ;

static VOID RplTraceOn(volatile LONG *Budget, ULONG Tag, ULONG64 A, ULONG64 B)
{
    if (InterlockedDecrement(Budget) >= 0) {
        Woa64Trace(Tag, A, B);
    }
}
#define RPL_TRACE(t, a, b) RplTraceOn(&gRplTraces, TAG4(t[0], t[1], t[2], t[3]), (ULONG64)(a), (ULONG64)(b))
#define LOOP_TRACE(t, a, b) RplTraceOn(&gLoopTraces, TAG4(t[0], t[1], t[2], t[3]), (ULONG64)(a), (ULONG64)(b))
#define RPL_FAIL(why, st) RPL_TRACE("RPLX", ((ULONG64)(why) << 32) | __LINE__, (ULONG)(st))

static ULONG64 Us(VOID)
{
    return (ULONG64)KeQueryInterruptTime() / 10;
}

/* C:\Data\Woa64Replay-<Name>.<Ext> (the phone's data root), else the Windows directory */
static NTSTATUS RplWrite(const WCHAR *Name, const WCHAR *Ext, const VOID *Data, ULONG Size)
{
    static const WCHAR *const Prefixes[2] = { L"\\??\\C:\\Data\\Woa64Replay-", L"\\SystemRoot\\Woa64Replay-" };
    static LONG First;                  /* the prefix that worked last */
    WCHAR Path[80];
    UNICODE_STRING U;
    OBJECT_ATTRIBUTES Oa;
    IO_STATUS_BLOCK Io;
    HANDLE h;
    NTSTATUS Status = STATUS_UNSUCCESSFUL;
    ULONG n, i, t, Which;

    for (t = 0; t < 2; t++) {
        Which = ((ULONG)First + t) & 1;
        for (n = 0; Prefixes[Which][n] != 0; n++) {
            Path[n] = Prefixes[Which][n];
        }
        for (i = 0; Name[i] != 0 && n < ARRAYSIZE(Path) - 24; i++) {
            Path[n++] = Name[i];
        }
        Path[n++] = L'.';
        for (i = 0; Ext[i] != 0 && n < ARRAYSIZE(Path) - 1; i++) {
            Path[n++] = Ext[i];
        }
        Path[n] = 0;
        RtlInitUnicodeString(&U, Path);
        InitializeObjectAttributes(&Oa, &U, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
        Status = ZwCreateFile(&h, GENERIC_WRITE | SYNCHRONIZE, &Oa, &Io, NULL, FILE_ATTRIBUTE_NORMAL, 0,
                              FILE_OVERWRITE_IF, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE |
                              FILE_WRITE_THROUGH, NULL, 0);
        if (NT_SUCCESS(Status)) {
            InterlockedExchange(&First, (LONG)Which);
            break;
        }
    }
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

static const WCHAR *KindName(ULONG Kind)
{
    return Kind == W64RJ_KIND_A0 ? L"A0" : Kind == W64RJ_KIND_A1 ? L"A1" : L"A9";
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* a marked frame: its reference (step A1) and the surfaces of other processes it read (step A2)                    */

/* FALSE: another thread is initialising right now (the caller says busy) */
#define STEPB_ALL   (W64UMD_CFG_STEPB | W64UMD_CFG_REPLAY_LOOP | W64UMD_CFG_REPLAY_KEEP)
#define STEPB_ON()  ((gUmdConfig & STEPB_ALL) == STEPB_ALL && !(gUmdConfig & W64UMD_CFG_NO_REPLAY))

#define DIRECT_ON() (STEPB_ON() && (gUmdConfig & W64UMD_CFG_DIRECT) != 0)

/* the direct path's first cut (W64UMD_CFG_DIRECT): the marked frame's job, sent from its present, publishes its
   target when the whole frame is in it; the scanout of that frame's flip waits a little and shows it */
#define DIR_NONE        0
#define DIR_FLYING      1               /* its job was accepted */
#define DIR_READY       2               /* the target is the frame's picture */
#define DIR_NOT         3               /* the job failed, or was not the whole frame */
#define DIR_WAIT_MS     40
static struct {
    KEVENT          Lock;               /* the target: the job writes it, the scanout reads it (set: free) */
    KEVENT          Done;
    volatile LONG   State;
    ULONG           Frame;
    const UCHAR    *Target;
    ULONG           Width, Height, Stride;
    ULONG64         SentUs;
    ULONG           Armed, Shown, NotWhole, Failed, TimedOut, Other, Runs;
    W64RJ_RANGE     WaitUs, ReadyMs;    /* the scanout's wait; the job's escape to its picture ready */
    /* the spot check: every 4th shown frame against the rasterizer's flip buffer, every 8th row */
    ULONG           Checked, CheckedOff, CheckedWorst, CheckedWorstFrame;
    ULONG64         CheckedPixels, CheckedDifferent;
    W64RJ_RANGE     CheckUs;
} gDir;

static BOOLEAN CycleInit(VOID)
{
    if (InterlockedCompareExchange(&gCycleInit, 1, 0) == 0) {
        KeInitializeEvent(&gRefDone, NotificationEvent, FALSE);
        KeInitializeEvent(&gDir.Done, NotificationEvent, FALSE);
        KeInitializeEvent(&gDir.Lock, SynchronizationEvent, TRUE);
        KeInitializeEvent(&gSurfDone, NotificationEvent, TRUE);
        ExInitializeFastMutex(&gCycleLock);
        (VOID)ExInitializeResourceLite(&gPinLock);
        InterlockedExchange(&gCycleInit, 2);
    }
    return gCycleInit == 2;
}

/* every pinned surface's pages unlocked; FALSE when a reader holds them and Wait is FALSE (nothing done). Not with
   gPinLock held */
static BOOLEAN SurfUnpin(BOOLEAN Wait)
{
    ULONG i;

    if (gCycleInit != 2) {
        return TRUE;
    }
    if (gPins == 0) {
        return TRUE;
    }
    KeEnterCriticalRegion();
    if (!ExAcquireResourceExclusiveLite(&gPinLock, Wait)) {
        KeLeaveCriticalRegion();
        return FALSE;
    }
    for (i = 0; i < W64UMD_MARK_SURFACES; i++) {
        if (gSurf[i].Pin != NULL) {
            MmUnlockPages(gSurf[i].Pin);            /* (and its system mapping, if one was made) */
            IoFreeMdl(gSurf[i].Pin);
            gSurf[i].Pin = NULL;
            gSurf[i].PinVa = NULL;
            InterlockedDecrement(&gPins);
        }
    }
    ExReleaseResourceLite(&gPinLock);
    KeLeaveCriticalRegion();
    return TRUE;
}

/* the mark (gPinLock exclusive, the marking process's thread): surface S's pages at Va there locked. The surface is
   described from the miniport's own record of the allocation the process opened; Va is only trusted as far as the
   probe of a user range goes */
static NTSTATUS SurfPin(RPL_SURF *S, ULONG64 Va)
{
    W64_SURFACE_DESC D;
    ULONG64 Bytes;
    PMDL Mdl;
    NTSTATUS Status;

    Status = W64SurfaceDescribe(PsGetCurrentProcess(), S->Km, &D);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    if ((D.Bpp != 4 && D.Bpp != 1) || D.Width == 0 || D.Height == 0 || D.Width > 8192 || D.Height > 8192 ||
        D.Pitch < D.Width * D.Bpp || (D.Bpp == 4 && (D.Pitch & 3) != 0)) {
        return STATUS_NOT_SUPPORTED;
    }
    Bytes = (ULONG64)D.Pitch * (D.Height - 1) + (ULONG64)D.Width * D.Bpp;
    if (Va == 0 || (D.Bpp == 4 && (Va & 3) != 0) || Bytes > ((ULONG64)W64CSF_IMPORT_MOST << PAGE_SHIFT) - PAGE_SIZE ||
        Va + Bytes < Va || Va + Bytes > (ULONG64)(ULONG_PTR)MmUserProbeAddress) {
        return STATUS_INVALID_ADDRESS;
    }
    Mdl = IoAllocateMdl((PVOID)(ULONG_PTR)Va, (ULONG)Bytes, FALSE, FALSE, NULL);
    if (Mdl == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    __try {
        MmProbeAndLockPages(Mdl, UserMode, IoReadAccess);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        IoFreeMdl(Mdl);
        return GetExceptionCode();
    }
    /* mapped now, once (readers only share the lock: no two may make the mapping) */
    S->PinVa = (const UCHAR *)MmGetSystemAddressForMdlSafe(Mdl, NormalPagePriority | MdlMappingNoExecute);
    if (S->PinVa == NULL) {
        MmUnlockPages(Mdl);
        IoFreeMdl(Mdl);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    S->Pin = Mdl;
    S->PinWidth = D.Width;
    S->PinHeight = D.Height;
    S->PinPitch = D.Pitch;
    S->PinBpp = D.Bpp;
    InterlockedIncrement(&gPins);
    return STATUS_SUCCESS;
}

/* the pinned surface Km of Width x Height (gPinLock held shared) and its mapping (cached, as the process maps it);
   NULL: none */
static const RPL_SURF *SurfPinned(ULONG Km, ULONG Width, ULONG Height, const UCHAR **Va)
{
    ULONG i;

    for (i = 0; i < gSurfN; i++) {
        RPL_SURF *S = &gSurf[i];

        if (S->Km == Km && S->Pin != NULL && S->PinWidth == Width && S->PinHeight == Height) {
            *Va = S->PinVa;
            return S;
        }
    }
    return NULL;
}

static VOID PinShared(VOID)
{
    KeEnterCriticalRegion();
    (VOID)ExAcquireResourceSharedLite(&gPinLock, TRUE);
}

static VOID PinRelease(VOID)
{
    ExReleaseResourceLite(&gPinLock);
    KeLeaveCriticalRegion();
}

/* a row of a surface as 32-bit pixels (Bpp 1: an A8 texture's row) */
static VOID RplRow(UCHAR *Dst, const UCHAR *Src, ULONG Width, ULONG Bpp)
{
    ULONG x;

    if (Bpp == 4) {
        RtlCopyMemory(Dst, Src, (SIZE_T)Width * 4);
        return;
    }
    for (x = 0; x < Width; x++) {
        ((ULONG UNALIGNED *)Dst)[x] = (ULONG)Src[x] << 24;
    }
}

/* a pinned surface read into Dst (Pitch bytes a row); FALSE: not pinned (gPinLock held shared) */
static BOOLEAN SurfPinRead(ULONG Km, UCHAR *Dst, ULONG Pitch, ULONG Width, ULONG Height)
{
    const UCHAR *Va;
    const RPL_SURF *S = SurfPinned(Km, Width, Height, &Va);
    ULONG y;

    if (S == NULL) {
        return FALSE;
    }
    for (y = 0; y < Height; y++) {
        RplRow(Dst + (SIZE_T)y * Pitch, Va + (SIZE_T)y * S->PinPitch, Width, S->PinBpp);
    }
    return TRUE;
}

static ULONG RplCrc(const UCHAR *P, ULONG Pitch, ULONG Width, ULONG Height);
static ULONG RplCrcPin(const RPL_SURF *S);

/* each pinned surface's content at point Which (RPL_CRC_*), once. Held: the caller holds gPinLock shared; else it is
   taken shared here, waiting only if Wait (a present or the scanout worker must not wait for a job) */
static VOID SurfCrcTake(ULONG Which, BOOLEAN Held, BOOLEAN Wait)
{
    ULONG i;
    ULONG64 T0;

    if (DIRECT_ON()) {
        return;                                 /* (the direct path compares nothing: 1.7 ms a point, five a frame) */
    }

    if (gCycleInit != 2 || gPins == 0 || Which >= RPL_CRCS) {
        return;
    }
    if (!Held) {
        KeEnterCriticalRegion();
        if (!ExAcquireResourceSharedLite(&gPinLock, Wait)) {
            KeLeaveCriticalRegion();
            return;
        }
    }
    for (i = 0; i < gSurfN; i++) {
        RPL_SURF *S = &gSurf[i];

        if (S->Pin != NULL && S->PinVa != NULL && !(S->CrcHave & (1L << Which))) {
            T0 = Us();
            S->Crc[Which] = RplCrcPin(S);
            S->CrcAt[Which] = (ULONG)(T0 - gRefMarkUs);
            S->CrcCost[Which] = (ULONG)(Us() - T0);
            KeMemoryBarrier();
            (VOID)InterlockedOr(&S->CrcHave, 1L << Which);
        }
    }
    if (!Held) {
        ExReleaseResourceLite(&gPinLock);
        KeLeaveCriticalRegion();
    }
}

/* the copy the job draws from (the mark's copy thread): its CRC as point RPL_CRC_COPY */
static VOID SurfCrcCopy(RPL_SURF *S, ULONG64 CopiedAt)
{
    ULONG64 T0 = Us();

    S->Crc[RPL_CRC_COPY] = RplCrc(S->Data, S->Width * 4, S->Width, S->Height);
    S->CrcAt[RPL_CRC_COPY] = (ULONG)(CopiedAt - gRefMarkUs);
    S->CrcCost[RPL_CRC_COPY] = (ULONG)(Us() - T0);
    KeMemoryBarrier();
    (VOID)InterlockedOr(&S->CrcHave, 1L << RPL_CRC_COPY);
}

/* the replay judged by its surfaces (after the reference's wait: every point that will be taken is) */
static VOID RplJudge(RPL_OUT *O)
{
    ULONG i, Cls = RPL_SC_NONE, Src = RPL_SRC_NONE, c, s;

    for (i = 0; i < gSurfN; i++) {
        const RPL_SURF *S = &gSurf[i];
        LONG Have = S->CrcHave;
        LONG Three = (1L << RPL_CRC_MARK) | (1L << RPL_CRC_PRESENT) | (1L << RPL_CRC_SCAN);
        BOOLEAN SrcKnown;
        ULONG SrcCrc = 0;

        KeMemoryBarrier();
        if ((Have & Three) != Three) {
            c = RPL_SC_UNKNOWN;
        } else if (S->Crc[RPL_CRC_MARK] != S->Crc[RPL_CRC_PRESENT]) {
            c = RPL_SC_EARLY;
        } else if (S->Crc[RPL_CRC_PRESENT] != S->Crc[RPL_CRC_SCAN]) {
            c = RPL_SC_LATE;
        } else {
            c = RPL_SC_STABLE;
        }
        if (O->Snap) {
            SrcKnown = (Have & (1L << RPL_CRC_COPY)) != 0;
            SrcCrc = S->Crc[RPL_CRC_COPY];
        } else {
            SrcKnown = (Have & ((1L << RPL_CRC_JOB0) | (1L << RPL_CRC_JOB1))) ==
                       ((1L << RPL_CRC_JOB0) | (1L << RPL_CRC_JOB1));
            SrcCrc = S->Crc[RPL_CRC_JOB0];
        }
        if (!SrcKnown || !(Have & (1L << RPL_CRC_MARK))) {
            s = RPL_SRC_UNKNOWN;
        } else if (!O->Snap && S->Crc[RPL_CRC_JOB0] != S->Crc[RPL_CRC_JOB1]) {
            s = RPL_SRC_MOVING;
        } else if (SrcCrc == S->Crc[RPL_CRC_MARK]) {
            s = RPL_SRC_MARK;
        } else if ((Have & (1L << RPL_CRC_SCAN)) && SrcCrc == S->Crc[RPL_CRC_SCAN]) {
            s = RPL_SRC_SCAN;
        } else {
            s = RPL_SRC_OTHER;
        }
        Cls = c > Cls ? c : Cls;
        Src = s > Src ? s : Src;
    }
    O->SurfClass = Cls;
    O->SrcClass = Src;
    O->Fair = Cls == RPL_SC_NONE || (Cls == RPL_SC_STABLE && Src == RPL_SRC_MARK);
    O->Judged = TRUE;
}

/* the marking process is going away (DxgkDdiDestroyProcess, or our own process notification, its last thread): none
   of its pages stay locked. Waits for a job that reads them (at most its timeout) */
VOID W64ReplayProcessGone(PEPROCESS Process)
{
    if (gCycleInit == 2 && gPins != 0 && gSurfProcess == Process) {
        (VOID)SurfUnpin(TRUE);
    }
}

/*
 * The pins' bounds. (1) Process exit: dxgkrnl tears a process's DXGPROCESS down from its own process-exit
 * notification (PsSetCreateProcessNotifyRoutineEx; its exit branch takes the process's DXGPROCESS and destroys it),
 * and the miniport's DxgkDdiDestroyProcess is reached from there only through its core interface, where its wrapper
 * may first attach to another process, so neither the call's timing nor PsGetCurrentProcess there is something to
 * rely on. Process-exit notifications run in the exiting process's last thread before its address space is
 * cleaned (where pages still locked are PROCESS_HAS_LOCKED_PAGES): ours (registered at the first mark, by process
 * id) lets the pins go there. (2) Time: pins are held at most W64_PIN_MOST_MS after the mark (a job that never
 * comes), released by a work item the timer queues.
 */
#define W64_PIN_MOST_MS         2000
static volatile LONG    gNotifySet;     /* 1: our process notification is registered */
static HANDLE           gSurfProcessId;
static KTIMER           gPinTimer;
static KDPC             gPinDpc;
static WORK_QUEUE_ITEM  gPinWork;
static volatile LONG    gPinWorkQueued;
static volatile LONG    gPinGeneration; /* a mark's pins; the timer's work item only ends its own mark's */
static volatile LONG    gPinTimedOut;   /* pins the timer let go */

static VOID PinExpire(PVOID Context)
{
    LONG Gen = (LONG)(LONG_PTR)Context;

    if (gPinGeneration == Gen && gPins != 0 && Us() - gRefMarkUs >= W64_PIN_MOST_MS * 1000ull && SurfUnpin(TRUE)) {
        InterlockedIncrement(&gPinTimedOut);
    }
    InterlockedExchange(&gPinWorkQueued, 0);
}

static VOID PinTimerDpc(PKDPC Dpc, PVOID Context, PVOID A1, PVOID A2)
{
    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(A1);
    UNREFERENCED_PARAMETER(A2);
    if (InterlockedCompareExchange(&gPinWorkQueued, 1, 0) == 0) {
#pragma warning(suppress: 4996)     /* (ExQueueWorkItem: no device object of ours to hand IoQueueWorkItem) */
        ExInitializeWorkItem(&gPinWork, PinExpire, (PVOID)(LONG_PTR)gPinGeneration);
#pragma warning(suppress: 4996)
        ExQueueWorkItem(&gPinWork, DelayedWorkQueue);
    }
}

NTKERNELAPI NTSTATUS PsGetProcessExitStatus(_In_ PEPROCESS Process);

static VOID ProcessNotify(HANDLE ParentId, HANDLE ProcessId, BOOLEAN Create)
{
    UNREFERENCED_PARAMETER(ParentId);
    if (!Create && ProcessId == gSurfProcessId) {
        /* the marking process (the compositor) ends: with what status, at which frame, in whose thread */
        static volatile LONG Once;
        ULONG X[8] = { 0 };

        X[0] = (ULONG)PsGetProcessExitStatus(PsGetCurrentProcess());
        X[1] = gRefFrame;
        X[2] = (ULONG)(Us() / 1000);
        X[3] = (ULONG)gDir.State;
        X[4] = gDir.Frame;
        X[5] = gDir.Runs;
        X[6] = (ULONG)(ULONG_PTR)ProcessId;
        X[7] = (ULONG)gLoopBusy;
        if (InterlockedIncrement(&Once) == 1) {
            (VOID)RplWrite(L"B0-exit", L"bin", X, sizeof(X));
        }
    }
    if (!Create && gPins != 0 && ProcessId == gSurfProcessId) {
        (VOID)SurfUnpin(TRUE);
    }
}

/* the bounds armed for a mark's pins (PASSIVE_LEVEL) */
static VOID PinBoundsArm(VOID)
{
    LARGE_INTEGER Due;

    if (InterlockedCompareExchange(&gNotifySet, 2, 0) == 0) {
        KeInitializeTimer(&gPinTimer);
        KeInitializeDpc(&gPinDpc, PinTimerDpc, NULL);
        InterlockedExchange(&gNotifySet, NT_SUCCESS(PsSetCreateProcessNotifyRoutine(ProcessNotify, FALSE)) ? 1 : 3);
    }
    if (gNotifySet == 1 || gNotifySet == 3) {
        InterlockedIncrement(&gPinGeneration);
        Due.QuadPart = -10000ll * W64_PIN_MOST_MS;
        (VOID)KeSetTimer(&gPinTimer, Due, &gPinDpc);
    }
}

static VOID BaseFree(VOID);

/* the driver goes (DxgkDdiUnload): our notification and timer gone first */
VOID W64ReplayUnload(VOID)
{
    if (gNotifySet == 1 || gNotifySet == 3) {
        (VOID)KeCancelTimer(&gPinTimer);
        KeFlushQueuedDpcs();
        if (gNotifySet == 1) {
            (VOID)PsSetCreateProcessNotifyRoutine(ProcessNotify, TRUE);
        }
        while (gPinWorkQueued != 0) {
            LARGE_INTEGER T;
            T.QuadPart = -10000ll * 10;
            (VOID)KeDelayExecutionThread(KernelMode, FALSE, &T);
        }
    }
    (VOID)SurfUnpin(TRUE);
    BaseFree();
}

static VOID BaseLetGo(VOID);

/* the cycle's memory freed and its state back to REF_NONE; FALSE (nothing done) when a copy is under way and Wait
   is FALSE, or it did not end in time. The caller holds gCycleLock */
static BOOLEAN CycleReset(BOOLEAN Wait)
{
    LARGE_INTEGER T;
    LONG s;
    ULONG i;

    if (gCycleInit != 2) {
        return TRUE;
    }
    T.QuadPart = -10000ll * 5000;
    if (gSurfCopying) {
        if (!Wait || KeWaitForSingleObject(&gSurfDone, Executive, KernelMode, FALSE, &T) != STATUS_SUCCESS ||
            gSurfCopying) {
            return FALSE;
        }
    }
    if (!SurfUnpin(Wait)) {
        return FALSE;
    }
    for (;;) {
        s = gRefState;
        if (s == REF_NONE) {
            break;
        }
        if (s == REF_COPYING) {
            if (!Wait || KeWaitForSingleObject(&gRefDone, Executive, KernelMode, FALSE, &T) != STATUS_SUCCESS) {
                return FALSE;
            }
            continue;
        }
        if (InterlockedCompareExchange(&gRefState, REF_NONE, s) == s) {
            break;
        }
    }
    KeMemoryBarrier();
    BaseLetGo();                                /* (step B: a base held for a job that did not take it) */
    if (gRef != NULL) {
        ExFreePoolWithTag(gRef, W64_RPL_TAG);
        gRef = NULL;
    }
    for (i = 0; i < gSurfN; i++) {
        if (gSurf[i].Data != NULL) {
            ExFreePoolWithTag(gSurf[i].Data, W64_RPL_TAG);
        }
        RtlZeroMemory(&gSurf[i], sizeof(gSurf[i]));
    }
    gSurfN = 0;
    return TRUE;
}

/* the mark's thread: each surface described and copied now, as close to the frame as can be */
static VOID W64SurfThread(PVOID Context)
{
    ULONG i;

    UNREFERENCED_PARAMETER(Context);
    /* above dwm's threads (its compile thread builds the job now, for 100 ms and more: r156's copy ran 336 ms after
       the mark at our default priority), for the few milliseconds of the copies */
    (VOID)KeSetPriorityThread(KeGetCurrentThread(), LOW_REALTIME_PRIORITY);
    PinShared();
    for (i = 0; i < gSurfN; i++) {
        RPL_SURF *S = &gSurf[i];
        W64_SURFACE_DESC D;

        if (S->Pin != NULL) {
            ULONG64 T0 = Us();

            /* the pages the mark locked */
            S->Data = (UCHAR *)ExAllocatePool2 (POOL_FLAG_PAGED, (SIZE_T)S->PinWidth * 4 * S->PinHeight, W64_RPL_TAG);
            if (S->Data != NULL && SurfPinRead(S->Km, S->Data, S->PinWidth * 4, S->PinWidth, S->PinHeight)) {
                S->Width = S->PinWidth;
                S->Height = S->PinHeight;
                S->Status = STATUS_SUCCESS;
                SurfCrcCopy(S, T0);
            } else {
                if (S->Data != NULL) {
                    ExFreePoolWithTag(S->Data, W64_RPL_TAG);
                    S->Data = NULL;
                }
                S->Status = STATUS_NO_MEMORY;
            }
            S->Ms = (ULONG)((Us() - gRefMarkUs) / 1000);
            continue;
        }
        S->Status = W64SurfaceDescribe(gSurfProcess, S->Km, &D);
        if (NT_SUCCESS(S->Status) && ((D.Bpp != 4 && D.Bpp != 1) || D.Width == 0 || D.Height == 0 || D.Width > 8192 ||
                                      D.Height > 8192)) {
            S->Status = STATUS_NOT_SUPPORTED;
        }
        if (NT_SUCCESS(S->Status)) {
            S->Data = (UCHAR *)ExAllocatePool2 (POOL_FLAG_PAGED, (SIZE_T)D.Width * 4 * D.Height, W64_RPL_TAG);
            S->Status = S->Data != NULL ? W64SurfaceCopy(gSurfProcess, S->Km, S->Data, D.Width * 4, D.Width, D.Height)
                                        : STATUS_NO_MEMORY;
            if (NT_SUCCESS(S->Status)) {
                S->Width = D.Width;
                S->Height = D.Height;
            } else if (S->Data != NULL) {
                ExFreePoolWithTag(S->Data, W64_RPL_TAG);
                S->Data = NULL;
            }
        }
        S->Ms = (ULONG)((Us() - gRefMarkUs) / 1000);
    }
    PinRelease();
    if (!(gUmdConfig & W64UMD_CFG_REPLAY_SNAP)) {
        (VOID)SurfUnpin(TRUE);                  /* (copied: the process's pages are let go at once) */
    }                                           /* (SNAP: kept for the present's and the scanout's checks) */
    KeMemoryBarrier();
    InterlockedExchange(&gSurfCopying, 0);
    KeSetEvent(&gSurfDone, 0, FALSE);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* escape W64UMD_ESC_MARK (PASSIVE_LEVEL, the sender's thread): the captured frame's present is about to go on */
static VOID BaseHold(PVOID Alloc);

NTSTATUS W64ReplayMark(const DXGKARG_ESCAPE *p, ULONG Size, BOOLEAN User, ULONG64 Name)
{
    W64UMD_MARK M;
    BOOLEAN Loop = (gUmdConfig & W64UMD_CFG_REPLAY_LOOP) != 0;
    OBJECT_ATTRIBUTES Oa;
    HANDLE Thread;
    ULONG i;

    ULONG Pinned = 0;
    NTSTATUS PinFirst = STATUS_SUCCESS;

    if ((Size != sizeof(M) && Size != W64UMD_MARK_SIZE_A2) || Name != W64_DWM_NAME ||
        (gUmdConfig & W64UMD_CFG_NO_REPLAY)) {
        return STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(&M, sizeof(M));
    __try {
        if (User) {
            ProbeForRead(p->pPrivateDriverData, Size, sizeof(UCHAR));
        }
        RtlCopyMemory(&M, p->pPrivateDriverData, Size);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return STATUS_INVALID_PARAMETER;
    }
    if (M.Size != Size) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!CycleInit() || !ExTryToAcquireFastMutex(&gCycleLock)) {
        return STATUS_DEVICE_BUSY;
    }
    if (!Loop) {
        if (InterlockedCompareExchange(&gRefOnce, 1, 0) != 0) {
            ExReleaseFastMutex(&gCycleLock);
            return STATUS_NOT_SUPPORTED;
        }
    } else {
        /* B0: one cycle at a time; a mark whose job never came is given up after a while */
        if (gLoopStop != 0 || gLoopBusy != 0 || gSurfCopying != 0 ||
            (gRefState != REF_NONE && (Us() - gRefMarkUs < W64_MARK_STALE_US || !CycleReset(FALSE)))) {
            ExReleaseFastMutex(&gCycleLock);
            return STATUS_DEVICE_BUSY;
        }
    }
    KeClearEvent(&gRefDone);
    gRefFrame = M.Frame;
    gRefMarkUs = Us();
    gRefAlloc = NULL;
    InterlockedExchange(&gRefEarly, 0);
    gRefTie = 0;
    gRefMs = 0;
    gRefWidth = gRefHeight = 0;
    InterlockedExchange(&gRefOnPanel, 0);
    /* the surfaces: copied on a thread of their own, now */
    gSurfN = M.Surfaces < W64UMD_MARK_SURFACES ? M.Surfaces : W64UMD_MARK_SURFACES;
    for (i = 0; i < gSurfN; i++) {
        RtlZeroMemory(&gSurf[i], sizeof(gSurf[i]));
        gSurf[i].Km = M.Km[i];
        gSurf[i].Status = STATUS_PENDING;
        gSurf[i].PinStatus = STATUS_PENDING;
    }
    gSurfProcess = PsGetCurrentProcess();
    gSurfProcessTime = PsGetProcessCreateTimeQuadPart(gSurfProcess);
    gSurfProcessId = PsGetCurrentProcessId();
    /* their pages, from the addresses the UMD's locks gave (the cycle was reset: no reader, nothing pinned) */
    KeEnterCriticalRegion();
    if (gSurfN != 0 && ExAcquireResourceExclusiveLite(&gPinLock, FALSE)) {
        for (i = 0; i < gSurfN; i++) {
            if (M.Va[i] != 0) {
                gSurf[i].PinStatus = SurfPin(&gSurf[i], M.Va[i]);
                Pinned += NT_SUCCESS(gSurf[i].PinStatus);
                if (!NT_SUCCESS(gSurf[i].PinStatus) && NT_SUCCESS(PinFirst)) {
                    PinFirst = gSurf[i].PinStatus;
                }
            }
        }
        ExReleaseResourceLite(&gPinLock);
    }
    KeLeaveCriticalRegion();
    if (Pinned != 0) {
        PinBoundsArm();
        /* their content now, as the present goes on to the rasterizer (the follow-up of r163) */
        SurfCrcTake(RPL_CRC_MARK, FALSE, TRUE);
    }
    if (Loop) {
        for (i = 0; i < gSurfN; i++) {
            gLoop.Pinned += NT_SUCCESS(gSurf[i].PinStatus);
            gLoop.PinNoAddress += gSurf[i].PinStatus == STATUS_PENDING;
            if (!NT_SUCCESS(gSurf[i].PinStatus) && gSurf[i].PinStatus != STATUS_PENDING) {
                if (gLoop.PinFailed++ == 0) {
                    gLoop.PinStatus = gSurf[i].PinStatus;
                }
            }
        }
    }
    if (gSurfN != 0 && (gUmdConfig & W64UMD_CFG_REPLAY_KEEP) && !(gUmdConfig & W64UMD_CFG_REPLAY_SNAP) && Loop) {
        /* KEEP: the job maps the surfaces in place (or reads them then): nothing copied now (SNAP: copied now) */
    } else if (gSurfN != 0) {
        KeClearEvent(&gSurfDone);
        InterlockedExchange(&gSurfCopying, 1);
        InitializeObjectAttributes(&Oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
        if (NT_SUCCESS(PsCreateSystemThread(&Thread, THREAD_ALL_ACCESS, &Oa, NULL, NULL, W64SurfThread, NULL))) {
            ZwClose(Thread);
        } else {
            for (i = 0; i < gSurfN; i++) {
                gSurf[i].Status = STATUS_INSUFFICIENT_RESOURCES;
            }
            (VOID)SurfUnpin(FALSE);             /* (nobody reads them yet) */
            InterlockedExchange(&gSurfCopying, 0);
            KeSetEvent(&gSurfDone, 0, FALSE);
        }
    }
    if (DIRECT_ON() && M.Target != 0) {
        /* the direct path: the frame's flip buffer from the UMD, its copy held now (the job does not wait for the
           flip; a flip of another buffer after all leaves the frame to the rasterizer) */
        PVOID Early = W64SurfaceKey(PsGetCurrentProcess(), M.Target);

        gEarlySent++;
        if (Early != NULL) {
            gEarlyKnown++;
            gRefAlloc = Early;
            BaseHold(Early);
            InterlockedExchange(&gRefEarly, 1);
        }
    }
    InterlockedExchange(&gRefState, REF_MARKED);
    ExReleaseFastMutex(&gCycleLock);
    if (!Loop) {
        RPL_TRACE("RPLM", ((ULONG64)M.Frame << 32) | (ULONG)M.TickMs,
                  ((ULONG64)(ULONG)PinFirst << 32) | (Pinned << 8) | M.Surfaces);
    }
    return STATUS_SUCCESS;
}

/* Present with Flags.Flip (PASSIVE_LEVEL): the first after the mark is the captured frame's */
static VOID SbFlip(PVOID Alloc, BOOLEAN Marked);

VOID W64ReplayFlip(PVOID Alloc)
{
    if (gRefState == REF_MARKED && gRefEarly != 0) {
        SbFlip(Alloc, FALSE);                           /* (held at the mark) */
        if (Alloc != gRefAlloc) {
            gEarlyWrong++;
            InterlockedExchange(&gRefEarly, 2);
        }
    } else {
        SbFlip(Alloc, gRefState == REF_MARKED);         /* (step B: before this flip's scanout can copy over it) */
    }
    if (gRefState == REF_MARKED) {
        SurfCrcTake(RPL_CRC_PRESENT, FALSE, FALSE);     /* (not if a job or a release holds the pins) */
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
    SurfCrcTake(RPL_CRC_SCAN, FALSE, FALSE);            /* (the frame is on the panel: the rasterizer is done) */
    if (!DIRECT_ON() &&                             /* (the direct path compares nothing) */
        Va != NULL && Bpp == 4 && Width != 0 && Height != 0 && Width <= 8192 && Height <= 8192 && Pitch >= Width * 4) {
        B = (UCHAR *)ExAllocatePool2 (POOL_FLAG_PAGED, (SIZE_T)Width * 4 * Height, W64_RPL_TAG);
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

/* cut 1 (the scanout worker, right after it copied the reference's flip to the panel) */
VOID W64ReplayOnPanel(LONG PanelSeq)
{
    if (gRefState == REF_DONE) {
        InterlockedExchange(&gRefPanel, PanelSeq);
        InterlockedExchange(&gRefOnPanel, 1);
    }
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* step B, stage 1 (W64UMD_CFG_STEPB with LOOP and KEEP): the Mali draws dwm's marked frame over what the frame's     */
/* flip buffer held before it (the base), and the frame goes to the panel when it is the rasterizer's within 1.      */
/*                                                                                                                  */
/* The base: dwm draws a frame into the back buffer over the picture that buffer had at its own last flip, so the    */
/* scanout worker keeps a copy of each flip buffer as it puts it on the panel (W64ReplayBase), keyed by allocation.  */
/* The marked frame's flip holds its buffer's copy (BaseHold, in Present, before that flip's own scanout); the job    */
/* takes it into its base buffer (BaseBind), then lets it go. A scanout of a held buffer goes to a second copy        */
/* (Next), which becomes the copy when the hold ends, so the buffer's newest picture is always kept. A wrong base     */
/* (a flip the worker skipped, the rasterizer still drawing) only makes the comparison refuse the frame.            */
/* ---------------------------------------------------------------------------------------------------------------- */

#define RPL_BASES       3u
#define BASE_IDLE       0
#define BASE_COPYING    1               /* the scanout worker writes it */
#define BASE_HELD       2               /* the marked frame's: kept as it is for its job */
#define BASE_JOB        3               /* the job reads it (only the job lets it go) */
#define BASE_WAIT_US    100000u         /* the job waits this long for its frame's flip, and for a copy under way */

typedef struct _RPL_BASE {
    PVOID           Alloc;              /* the flip's allocation (a key only) */
    UCHAR          *Data, *Next;        /* Width * 4 bytes a row, PagedPool */
    ULONG           Width, Height;
    ULONG           Stamp, NextStamp;   /* gBaseSeq at their copy (0: nothing in it) */
    ULONG64         Us;                 /* the last copy (the least recent slot is reused) */
    volatile LONG   State, NextState;   /* BASE_*; Next: BASE_IDLE or BASE_COPYING / BASE_JOB */
    volatile LONG   Want;               /* the marked frame's flip asked for it */
    LONG            NextFlips;          /* Flips when Next's copy began */
    volatile LONG   Flips, Copied;      /* its flips; Flips when its last copy began (equal: the copy is its last
                                           flip's picture) */
} RPL_BASE;

/* why a step B job had no base (RPL_OUT.SbWhy) */
#define RPL_SB_BOUND        0u
#define RPL_SB_NO_FLIP      1u          /* its frame's flip did not come in time */
#define RPL_SB_NO_COPY      2u          /* no copy of that flip buffer (never on the panel since the boot) */
#define RPL_SB_BUSY         3u          /* the copy was still being written */
#define RPL_SB_WRONG        4u          /* the copy is of another buffer or size, or stale */
#define RPL_SB_NO_BUFFER    5u          /* the job has no base buffer, or not the target's size */
#define RPL_SB_WHYS         6u

static const CHAR *const gSbWhyName[RPL_SB_WHYS] = {
    "bound", "its flip not in time", "no copy of its buffer", "copy busy", "copy of another buffer or stale",
    "no base buffer in the job" };

static RPL_BASE         gBase[RPL_BASES];
static volatile LONG    gBaseHeld = -1;     /* the slot the marked frame's flip holds */
static volatile LONG    gBaseHeldFlips;     /* that slot's flips when it was held */
/* W64RJ_F_INPLACE: what RPL_GPU.Tgt[slot] holds: the Mali's picture of flip number Flips of allocation Alloc (-1:
   nothing to keep). The next frame into that buffer draws over it when no other flip of the buffer came between;
   otherwise the target is filled from the rasterizer's copy first */
static struct {
    PVOID           Alloc;
    volatile LONG   Flips;
} gTgt[4];
static ULONG gTgtKept, gTgtSeeded;
/* a kept target as the scanout reads it: when gTgt[slot].Flips is the flip buffer's flips, it is the picture of the
   flip being put on the panel. Showing: the scanout reads it (a job into the same buffer waits a little) */
static struct {
    const UCHAR    *Cpu;
    ULONG           Width, Height, Stride;
    USHORT          Box[4];             /* what its last job drew in (0s: all of it) */
    volatile LONG   Showing;
} gTgtPic[4];
static LONG  gShowSlot = -1;                /* the scanout worker's: the slot it shows */
static ULONG gSlotShown;
static struct {
    const UCHAR *Target;
    ULONG        Width, Height, Stride;
} gShow;                                    /* what W64DirectBegin gave (W64DirectCheck looks at it) */
static ULONG gTgtWhy[4];                    /* not kept: no buffer yet or a new one, another allocation, its flips
                                               not the picture's, given up (-1) */
static LONG  gTgtFlipsSeen[8];              /* (the first four mismatches: kept, held) */
static USHORT gDirBox[4];                   /* the shown picture's box (0s: all of the target) */
static USHORT gJobBox[4];                   /* the running job's */
/* how the shown picture came about, for the check: 1 its target was drawn over as it was (not seeded), 4 it read
   surfaces; the first frames found off */
static ULONG gTgtHow[RPL_BASES], gTgtFrame[RPL_BASES], gShowHow, gShowFrame, gChkOffHow[8], gChkOffN;
static struct { ULONG Frame, In, Out, How; } gChkOff[6];
static ULONG gChkIn, gChkOut;               /* different pixels inside / outside the box, over the checked frames */
static USHORT gChkBox[4], gChkWorstBox[8];  /* the different pixels' bounds (this frame; the worst's, then its box) */
C_ASSERT(RPL_BASES <= 4);
static volatile LONG    gBaseSeq;
static ULONG64          gBaseFlipUs;        /* that flip's Present */

/* the counters (C:\Data\Woa64Replay-B0.txt, "step B") */
#define SB_HIST     6u                      /* < 8, < 16, < 33, < 50, < 100, >= 100 ms */
static struct {
    volatile ULONG  Flips;                  /* dwm's flips (Present, Flags.Flip) */
    ULONG   Copies, NextCopies, CopyBusy, CopyNoSlot, CopyNoMemory;
    W64RJ_RANGE CopyUs;
    ULONG   Holds, HoldNone;                /* marked frames' flips: their buffer's copy held, or none there */
    ULONG   Jobs, Clears, NoBase[RPL_SB_WHYS];
    W64RJ_RANGE WaitUs, BindUs;
    ULONG   NotRun, Failed, NoVerdict, Verdict[3];
    ULONG   Shown, Late, OtherShow, Refused;
    W64RJ_RANGE ShownMs;                    /* the frame's Present to the Mali's picture on the panel */
    ULONG   Hist[SB_HIST];
    W64RJ_RANGE JobMs;                      /* the job's whole run (set-up, GPU, read-back), every bound job */
    ULONG   JobHist[SB_HIST];
} gSb;

static ULONG SbBucket(ULONG Ms)
{
    return Ms < 8 ? 0 : Ms < 16 ? 1 : Ms < 33 ? 2 : Ms < 50 ? 3 : Ms < 100 ? 4 : 5;
}

/* the scanout worker (PASSIVE_LEVEL), about to put the marked frame's flip on the panel: TRUE with the Mali's picture
   of that frame (Width x Height, rows of *Stride bytes), to be let go with W64DirectEnd once it is on the panel */
BOOLEAN W64DirectBegin(PVOID Alloc, ULONG Width, ULONG Height, const UCHAR **Va, ULONG *Stride)
{
    LARGE_INTEGER Wait, Zero = { 0 };
    ULONG64 T0 = Us();
    ULONG s;

    if (!DIRECT_ON() || gCycleInit != 2 || gDir.State == DIR_NONE) {
        return FALSE;
    }
    if (gDir.State == DIR_FLYING) {
        Wait.QuadPart = -10000ll * DIR_WAIT_MS;
        (VOID)KeWaitForSingleObject(&gDir.Done, Executive, KernelMode, FALSE, &Wait);
    }
    w64rj_range_add(&gDir.WaitUs, (ULONG)(Us() - T0));
    /* a kept target that holds this flip's picture */
    for (s = 0; s < RPL_BASES && Alloc != NULL; s++) {
        if (gBase[s].Alloc == Alloc && gTgt[s].Alloc == Alloc) {
            InterlockedExchange(&gTgtPic[s].Showing, 1);
            KeMemoryBarrier();
            if (gTgt[s].Flips == gBase[s].Flips && gTgtPic[s].Cpu != NULL && gTgtPic[s].Width == Width &&
                gTgtPic[s].Height == Height) {
                gShow.Target = *Va = gTgtPic[s].Cpu;
                gShow.Stride = *Stride = gTgtPic[s].Stride;
                gShow.Width = Width;
                gShow.Height = Height;
                gShowSlot = (LONG)s;
                gShowHow = gTgtHow[s];
                gShowFrame = gTgtFrame[s];
                RtlCopyMemory(gDirBox, gTgtPic[s].Box, sizeof(gDirBox));
                gDir.Shown++;
                gSlotShown++;
                return TRUE;
            }
            InterlockedExchange(&gTgtPic[s].Showing, 0);
            break;
        }
    }
    /* (a job still running keeps the lock: never waited for here) */
    if (gDir.State != DIR_READY || gDir.Frame != gRefFrame || gRefEarly == 2 ||
        KeWaitForSingleObject(&gDir.Lock, Executive, KernelMode, FALSE, &Zero) != STATUS_SUCCESS) {
        if (gDir.State == DIR_FLYING) {
            gDir.TimedOut++;
        } else if (gDir.State != DIR_NOT) {
            gDir.Other++;
        }
        return FALSE;
    }
    if (gDir.State == DIR_READY && gDir.Frame == gRefFrame && gDir.Target != NULL && gDir.Width == Width &&
        gDir.Height == Height) {
        gShow.Target = *Va = gDir.Target;
        gShow.Stride = *Stride = gDir.Stride;
        gShow.Width = Width;
        gShow.Height = Height;
        gDir.Shown++;
        return TRUE;                            /* (the lock held: the next job waits) */
    }
    gDir.Other++;
    KeSetEvent(&gDir.Lock, 0, FALSE);
    return FALSE;
}

/* between W64DirectBegin and W64DirectEnd: the Mali's picture on its way to the panel against the rasterizer's of
   the same frame (rows of Pitch bytes, 4 bytes a pixel). Nothing here is checked in full otherwise: the direct path
   does not compare. Every 4th shown frame, every 8th row; a pixel differs when a colour is more than 2 off. */
VOID W64DirectCheck(const UCHAR *Ref, ULONG Pitch)
{
    ULONG64 T0 = Us();
    ULONG x, y, Different = 0, Rows = 0, In = 0, Out = 0;

    if (Ref == NULL || gShow.Target == NULL || (gDir.Shown & 3) != 1) {
        return;
    }
    gChkBox[0] = gChkBox[1] = 0xFFFF;
    gChkBox[2] = gChkBox[3] = 0;
    for (y = 3; y < gShow.Height; y += 8, Rows++) {
        const UCHAR *a = gShow.Target + (SIZE_T)y * gShow.Stride, *r = Ref + (SIZE_T)y * Pitch;

        if (RtlCompareMemory(a, r, (SIZE_T)gShow.Width * 4) == (SIZE_T)gShow.Width * 4) {
            continue;
        }
        for (x = 0; x < gShow.Width; x++, a += 4, r += 4) {
            LONG d0 = (LONG)a[0] - r[0], d1 = (LONG)a[1] - r[1], d2 = (LONG)a[2] - r[2];

            if (d0 > 2 || d0 < -2 || d1 > 2 || d1 < -2 || d2 > 2 || d2 < -2) {
                Different++;
                if (gDirBox[2] != 0 && x >= gDirBox[0] && x < gDirBox[2] && y >= gDirBox[1] && y < gDirBox[3]) {
                    gChkIn++;
                    In++;
                } else {
                    gChkOut++;
                    Out++;
                }
                gChkBox[0] = (USHORT)(x < gChkBox[0] ? x : gChkBox[0]);
                gChkBox[1] = (USHORT)(y < gChkBox[1] ? y : gChkBox[1]);
                gChkBox[2] = (USHORT)(x >= gChkBox[2] ? x + 1 : gChkBox[2]);
                gChkBox[3] = (USHORT)(y >= gChkBox[3] ? y + 1 : gChkBox[3]);
            }
        }
    }
    gDir.Checked++;
    gDir.CheckedPixels += (ULONG64)Rows * gShow.Width;
    gDir.CheckedDifferent += Different;
    if ((ULONG64)Different * 1000 > (ULONG64)Rows * gShow.Width) {
        ULONG k;

        gDir.CheckedOff++;                      /* (more than 1/1000 of what was looked at) */
        gChkOffHow[gShowSlot >= 0 ? gShowHow & 7 : 0]++;
        if (gChkOffN < ARRAYSIZE(gChkOff)) {
            gChkOff[gChkOffN].Frame = gShowSlot >= 0 ? gShowFrame : gDir.Frame;
            gChkOff[gChkOffN].In = In;
            gChkOff[gChkOffN].Out = Out;
            gChkOff[gChkOffN++].How = gShowSlot >= 0 ? gShowHow : 8;
        }
        for (k = 0; k < RPL_BASES; k++) {
            InterlockedExchange(&gTgt[k].Flips, -1);        /* (kept targets start again from the rasterizer's) */
        }
        InterlockedExchange(&gOffDrop, 1);      /* (and the other targets from their next clear: the next job) */
    }
    if (Different > gDir.CheckedWorst) {
        RtlCopyMemory(gChkWorstBox, gChkBox, sizeof(gChkBox));
        RtlCopyMemory(gChkWorstBox + 4, gDirBox, sizeof(gDirBox));
        gDir.CheckedWorst = Different;
        gDir.CheckedWorstFrame = gDir.Frame;
    }
    w64rj_range_add(&gDir.CheckUs, (ULONG)(Us() - T0));
}

VOID W64DirectEnd(VOID)
{
    if (gShowSlot >= 0) {
        InterlockedExchange(&gTgtPic[gShowSlot].Showing, 0);
        gShowSlot = -1;
        return;
    }
    InterlockedExchange(&gDir.State, DIR_NONE);
    KeSetEvent(&gDir.Lock, 0, FALSE);
}

/* the scanout worker (PASSIVE_LEVEL), every whole flip it puts on the panel while step B is on: Va its pixels */
VOID W64ReplayBase(PVOID Alloc, const UCHAR *Va, ULONG Width, ULONG Height, ULONG Pitch, ULONG Bpp)
{
    RPL_BASE *b = NULL;
    ULONG i, y;
    ULONG64 T0 = Us();
    UCHAR **Into;
    ULONG *Stamp;
    volatile LONG *State;
    LONG Flips;

    if (!STEPB_ON() || Alloc == NULL || Va == NULL || Bpp != 4 || Width == 0 || Height == 0 || Width > 8192 ||
        Height > 8192 || Pitch < Width * 4) {
        return;
    }
    for (i = 0; i < RPL_BASES; i++) {
        if (gBase[i].Alloc == Alloc) {
            b = &gBase[i];
            break;
        }
    }
    if (b == NULL) {
        /* a buffer not seen yet: the least recently copied idle slot */
        for (i = 0; i < RPL_BASES; i++) {
            if (gBase[i].State == BASE_IDLE && gBase[i].NextState == BASE_IDLE && !gBase[i].Want &&
                (b == NULL || gBase[i].Us < b->Us)) {
                b = &gBase[i];
            }
        }
        if (b == NULL || InterlockedCompareExchange(&b->State, BASE_COPYING, BASE_IDLE) != BASE_IDLE) {
            gSb.CopyNoSlot++;
            return;
        }
        b->Alloc = Alloc;
        b->Stamp = 0;
        b->NextStamp = 0;
        InterlockedExchange(&b->Flips, 1);      /* (the flip this is the picture of) */
        InterlockedExchange(&gTgt[b - gBase].Flips, -1);    /* (a kept target of the slot's buffer before) */
        InterlockedExchange(&b->Copied, 0);
        Into = &b->Data;
        Stamp = &b->Stamp;
        State = &b->State;
    } else if (!b->Want && InterlockedCompareExchange(&b->State, BASE_COPYING, BASE_IDLE) == BASE_IDLE) {
        Into = &b->Data;
        Stamp = &b->Stamp;
        State = &b->State;
    } else if (InterlockedCompareExchange(&b->NextState, BASE_COPYING, BASE_IDLE) == BASE_IDLE) {
        Into = &b->Next;                        /* (held for a job: this picture is the buffer's next base) */
        Stamp = &b->NextStamp;
        State = &b->NextState;
    } else {
        gSb.CopyBusy++;
        return;
    }
    Flips = b->Flips;
    if (b->Width != Width || b->Height != Height) {
        if (b->Data != NULL && State == &b->State) {        /* (sizes change only while the slot is ours) */
            ExFreePoolWithTag(b->Data, W64_RPL_TAG);
            b->Data = NULL;
            b->Stamp = 0;
        }
        if (b->Next != NULL && (State == &b->NextState || b->NextState == BASE_IDLE)) {
            ExFreePoolWithTag(b->Next, W64_RPL_TAG);
            b->Next = NULL;
            b->NextStamp = 0;
        }
        if (State == &b->State) {
            b->Width = Width;
            b->Height = Height;
        }
    }
    if (b->Width != Width || b->Height != Height) {
        *Stamp = 0;                             /* (the slot's size is the held copy's: nothing for this one) */
    } else {
        if (*Into == NULL) {
            *Into = (UCHAR *)ExAllocatePool2 (POOL_FLAG_PAGED, (SIZE_T)Width * 4 * Height, W64_RPL_TAG);
        }
        if (*Into == NULL) {
            *Stamp = 0;
            gSb.CopyNoMemory++;
        } else {
            for (y = 0; y < Height; y++) {
                RtlCopyMemory(*Into + (SIZE_T)y * Width * 4, Va + (SIZE_T)y * Pitch, (SIZE_T)Width * 4);
            }
            *Stamp = (ULONG)InterlockedIncrement(&gBaseSeq);
            if (State == &b->State) {
                InterlockedExchange(&b->Copied, Flips);
                gSb.Copies++;
            } else if (State == &b->NextState) {
                b->NextFlips = Flips;
                gSb.NextCopies++;
            }
        }
    }
    b->Us = Us();
    w64rj_range_add(&gSb.CopyUs, (ULONG)(b->Us - T0));
    KeMemoryBarrier();
    if (State == &b->State && b->Want) {
        InterlockedExchange(State, BASE_HELD);  /* (the marked frame's flip came meanwhile: an earlier picture) */
    } else {
        InterlockedExchange(State, BASE_IDLE);
    }
}

/* Present of the marked frame's flip (PASSIVE_LEVEL): its buffer's copy kept for the job */
static VOID BaseHold(PVOID Alloc)
{
    ULONG i;

    gBaseFlipUs = Us();
    for (i = 0; i < RPL_BASES; i++) {
        if (Alloc != NULL && gBase[i].Alloc == Alloc) {
            InterlockedExchange(&gBaseHeldFlips, gBase[i].Flips);
            InterlockedExchange(&gBase[i].Want, 1);
            (VOID)InterlockedCompareExchange(&gBase[i].State, BASE_HELD, BASE_IDLE);
            InterlockedExchange(&gBaseHeld, (LONG)i);
            gSb.Holds++;
            return;
        }
    }
    InterlockedExchange(&gBaseHeld, -1);
    gSb.HoldNone++;
}

static VOID SbFlip(PVOID Alloc, BOOLEAN Marked)
{
    ULONG i;

    if (STEPB_ON()) {
        InterlockedIncrement((volatile LONG *)&gSb.Flips);
        for (i = 0; i < RPL_BASES && Alloc != NULL; i++) {
            if (gBase[i].Alloc == Alloc) {
                InterlockedIncrement(&gBase[i].Flips);      /* (its copy is an earlier picture until the scanout's) */
                break;
            }
        }
        if (Marked) {
            BaseHold(Alloc);
        }
    }
}

/* the holder (BASE_JOB) lets slot b go: a newer picture copied meanwhile becomes its copy */
static VOID BaseRelease(RPL_BASE *b)
{
    UCHAR *t;
    ULONG s;

    if (InterlockedCompareExchange(&b->NextState, BASE_JOB, BASE_IDLE) == BASE_IDLE) {
        if (b->NextStamp > b->Stamp && b->Next != NULL) {
            t = b->Data;
            b->Data = b->Next;
            b->Next = t;
            s = b->Stamp;
            b->Stamp = b->NextStamp;
            b->NextStamp = s;
            InterlockedExchange(&b->Copied, b->NextFlips);
        }
        InterlockedExchange(&b->NextState, BASE_IDLE);
    } else {
        b->Stamp = 0;                           /* (a newer one is being copied: this one is stale) */
    }
    InterlockedExchange(&b->Want, 0);
    KeMemoryBarrier();
    InterlockedExchange(&b->State, BASE_IDLE);
}

/* the cycle ends: a hold no job took (a job's own is let go by the job) */
static VOID BaseLetGo(VOID)
{
    LONG i = InterlockedExchange(&gBaseHeld, -1);
    RPL_BASE *b;

    if (i < 0 || i >= (LONG)RPL_BASES) {
        return;
    }
    b = &gBase[i];
    if (InterlockedCompareExchange(&b->State, BASE_JOB, BASE_HELD) == BASE_HELD) {
        BaseRelease(b);
    } else if (b->State != BASE_JOB) {
        InterlockedExchange(&b->Want, 0);       /* (still being copied: it goes idle when done) */
    }
}

/* the job's base buffer (write-combined, Stride bytes a row) filled from its frame's flip buffer's copy; RPL_SB_* */
/* (Slot >= 0: only that slot; Skip: Dst holds the picture already, nothing is copied) */
static ULONG BaseBind(ULONG Frame, UCHAR *Dst, ULONG Width, ULONG Height, ULONG Stride, RPL_OUT *O, BOOLEAN Skip,
                      LONG Slot)
{
    LARGE_INTEGER Ms1;
    ULONG64 T0 = Us(), T1;
    RPL_BASE *b;
    LONG i;
    ULONG y, Why = RPL_SB_BOUND;

    Ms1.QuadPart = -10000ll;
    /* its frame's flip (the job is usually built after it) */
    while (gCycleInit == 2 && gRefFrame == Frame && gRefState == REF_MARKED && gRefEarly == 0 &&
           Us() - T0 < BASE_WAIT_US) {
        (VOID)KeDelayExecutionThread(KernelMode, FALSE, &Ms1);
    }
    if (gCycleInit != 2 || gRefFrame != Frame || gRefState == REF_NONE ||
        (gRefState == REF_MARKED && gRefEarly == 0)) {
        O->SbWaitUs = (ULONG)(Us() - T0);
        return RPL_SB_NO_FLIP;
    }
    i = gBaseHeld;
    if (i < 0 || i >= (LONG)RPL_BASES || (Slot >= 0 && i != Slot)) {
        O->SbWaitUs = (ULONG)(Us() - T0);
        return RPL_SB_NO_COPY;
    }
    b = &gBase[i];
    while (b->State == BASE_COPYING && Us() - T0 < BASE_WAIT_US) {
        (VOID)KeDelayExecutionThread(KernelMode, FALSE, &Ms1);
    }
    T1 = Us();
    O->SbWaitUs = (ULONG)(T1 - T0);
    if (InterlockedCompareExchange(&b->State, BASE_JOB, BASE_HELD) != BASE_HELD) {
        return RPL_SB_BUSY;
    }
    (VOID)InterlockedCompareExchange(&gBaseHeld, -1, i);
    KeMemoryBarrier();
    if (b->Alloc != gRefAlloc || gRefAlloc == NULL || b->Stamp == 0 || b->Data == NULL || b->Width != Width ||
        b->Height != Height) {
        Why = RPL_SB_WRONG;
    } else if (!Skip) {
        for (y = 0; y < Height; y++) {
            RtlCopyMemory(Dst + (SIZE_T)y * Stride, b->Data + (SIZE_T)y * Width * 4, (SIZE_T)Width * 4);
        }
    }
    BaseRelease(b);
    O->SbCopyUs = (ULONG)(Us() - T1);
    return Why;
}

/* the job's copies into the target before its first draw (W64RJ_A1COPY), done on its base buffer from the copy of
   the source's flip buffer, which must be that buffer's last flip's picture (waited for a little: the scanout of the
   frame before may still be copying it). FALSE: not done, the job is not run */
#define BASE_COPY_WAIT_US   30000u
static ULONG gCopyDone, gCopyNoSlot, gCopyStale, gCopyBad;
static W64RJ_RANGE gCopyUs;

static BOOLEAN BaseCopies(const W64RJ_A1INFO *A1, UCHAR *Dst, ULONG Width, ULONG Height, ULONG Stride)
{
    LARGE_INTEGER Ms1;
    ULONG64 T0 = Us();
    ULONG k, i, y;

    Ms1.QuadPart = -10000ll;
    for (k = 0; k < A1->Copies && k < W64RJ_A1_COPIES; k++) {
        const W64RJ_A1COPY *c = &A1->Copy[k];
        PVOID Key = W64SurfaceKey(gSurfProcess, c->Km);
        RPL_BASE *b = NULL;
        BOOLEAN Got = FALSE;

        if (c->X1 <= c->X0 || c->Y1 <= c->Y0 || c->X1 > Width || c->Y1 > Height ||
            (ULONG)c->Dx + (c->X1 - c->X0) > Width || (ULONG)c->Dy + (c->Y1 - c->Y0) > Height) {
            gCopyBad++;
            return FALSE;
        }
        for (i = 0; i < RPL_BASES && Key != NULL; i++) {
            if (gBase[i].Alloc == Key) {
                b = &gBase[i];
                break;
            }
        }
        if (b == NULL) {
            gCopyNoSlot++;                      /* (not a flip buffer, or one not on the panel yet) */
            return FALSE;
        }
        do {
            if (b->Copied == b->Flips && InterlockedCompareExchange(&b->State, BASE_JOB, BASE_IDLE) == BASE_IDLE) {
                Got = TRUE;
                break;
            }
            (VOID)KeDelayExecutionThread(KernelMode, FALSE, &Ms1);
        } while (Us() - T0 < BASE_COPY_WAIT_US);
        if (!Got) {
            gCopyStale++;
            return FALSE;
        }
        if (b->Copied != b->Flips || b->Alloc != Key || b->Stamp == 0 || b->Data == NULL || b->Width != Width ||
            b->Height != Height) {
            BaseRelease(b);
            gCopyStale++;
            return FALSE;
        }
        for (y = 0; y < (ULONG)(c->Y1 - c->Y0); y++) {
            RtlCopyMemory(Dst + (SIZE_T)(c->Dy + y) * Stride + (SIZE_T)c->Dx * 4,
                          b->Data + ((SIZE_T)(c->Y0 + y) * Width + c->X0) * 4, (SIZE_T)(c->X1 - c->X0) * 4);
        }
        BaseRelease(b);
        gCopyDone++;
    }
    if (A1->Copies != 0) {
        w64rj_range_add(&gCopyUs, (ULONG)(Us() - T0));
    }
    return TRUE;
}

/* the driver goes (no scanout, no job any more) */
static VOID BaseFree(VOID)
{
    ULONG i;

    for (i = 0; i < RPL_BASES; i++) {
        if (gBase[i].Data != NULL) {
            ExFreePoolWithTag(gBase[i].Data, W64_RPL_TAG);
        }
        if (gBase[i].Next != NULL) {
            ExFreePoolWithTag(gBase[i].Next, W64_RPL_TAG);
        }
        RtlZeroMemory(&gBase[i], sizeof(gBase[i]));
    }
}

/* STEPB_MARK: a 32 x 32 green square at the top right of a Mali frame about to go to the panel */
static VOID SbMark(UCHAR *Target, ULONG Width, ULONG Height, ULONG Stride)
{
    ULONG x, y;

    if (Width < 96 || Height < 96) {
        return;
    }
    for (y = 32; y < 64; y++) {
        ULONG *Row = (ULONG *)(Target + (SIZE_T)y * Stride);
        for (x = Width - 64; x < Width - 32; x++) {
            Row[x] = 0xFF00FF00u;
        }
    }
}

/* a W64RJ_R_SURFACE record's content: the mark's copy of the surface, or (KEEP) the surface read now; Dst NULL: its
   buffer is the surface itself, mapped in place */
static int RplSurfRead(void *Ctx, ULONG Km, UCHAR *Dst, ULONG Pitch, ULONG Width, ULONG Height)
{
    const RPL_READ *Rd = (const RPL_READ *)Ctx;
    ULONG i, y;

    if (Dst == NULL) {
        return 1;
    }
    if (Rd == NULL || !Rd->Marked || gSurfCopying) {
        return 0;
    }
    if (Rd->Direct) {
        /* (the job holds gPinLock shared from its load to its read-back) */
        return SurfPinRead(Km, Dst, Pitch, Width, Height) ||
               NT_SUCCESS(W64SurfaceCopy(gSurfProcess, Km, Dst, Pitch, Width, Height));
    }
    for (i = 0; i < gSurfN; i++) {
        const RPL_SURF *S = &gSurf[i];

        if (S->Km == Km && S->Data != NULL && NT_SUCCESS(S->Status) && S->Width == Width && S->Height == Height) {
            for (y = 0; y < Height; y++) {
                RtlCopyMemory(Dst + (SIZE_T)y * Pitch, S->Data + (SIZE_T)y * Width * 4, (SIZE_T)Width * 4);
            }
            return 1;
        }
    }
    return 0;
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

/* zlib's CRC-32 of a picture's rows (Width * 4 bytes each) */
static ULONG RplCrc(const UCHAR *P, ULONG Pitch, ULONG Width, ULONG Height)
{
    ULONG y, Crc = 0;

    for (y = 0; y < Height; y++) {
        Crc = w64rj_crc32(Crc, P + (SIZE_T)y * Pitch, (ULONG64)Width * 4);
    }
    return Crc;
}

/* a pinned surface's CRC, as RplCrc of its copy (32-bit pixels) gives it */
static ULONG RplCrcPin(const RPL_SURF *S)
{
    ULONG Row[64], x, y, k, n, Crc = 0;

    if (S->PinBpp == 4) {
        return RplCrc(S->PinVa, S->PinPitch, S->PinWidth, S->PinHeight);
    }
    for (y = 0; y < S->PinHeight; y++) {
        const UCHAR *P = S->PinVa + (SIZE_T)y * S->PinPitch;

        for (x = 0; x < S->PinWidth; x += n) {
            n = S->PinWidth - x < ARRAYSIZE(Row) ? S->PinWidth - x : ARRAYSIZE(Row);
            for (k = 0; k < n; k++) {
                Row[k] = (ULONG)P[x + k] << 24;
            }
            Crc = w64rj_crc32(Crc, (const UCHAR *)Row, (ULONG64)n * 4);
        }
    }
    return Crc;
}

static VOID SayCounts(RPL_TEXT *T, const W64RJ_COUNTS *N)
{
    Say(T, "compared %u exact %u near %u different %u (max %u) tainted %u unwritten %u alpha %u\r\n", N->Compared,
        N->Exact, N->Near, N->Different, N->MaxDiff, N->Tainted, N->Unwritten, N->AlphaDiff);
}

/* T1, T2: the passes' targets as read back (H's stride). Returns the verdict; *Files gets bits 3.. of what it wrote
   (3 .txt, 4 .tiles, 5 .gpu4.bgra, 6 .ref4.bgra, 7 .mask4, 8 .pass2.bgra, 9 .ref.bgra). Loop (B0): no traces, and
   files only for replays of verdict 0 (B0-bad, then a few of each class, B0-bad-<class><n>) */
static ULONG RplA1(const W64RJ_HEADER *H, const W64RJ_A1INFO *I, const UCHAR *T1, const UCHAR *T2,
                   const W64RJ_RESULT *Res, ULONG *Files, BOOLEAN Loop, RPL_OUT *O)
{
    LARGE_INTEGER Wait;
    W64RJ_COMPARE *C;
    W64RJ_TILES_HEADER *Th = NULL;
    W64RJ_TILE *Tiles = NULL;
    ULONG *Gpu4 = NULL, *Ref4 = NULL, Tx, Ty, W4, H4, State, Verdict = 0, i, x, y;
    UCHAR *Mask4 = NULL;
    const UCHAR *Ref = NULL;
    const WCHAR *Name = L"A1";
    RPL_TEXT T;

    /* the reference, as far as it got (only the marked frame's) */
    State = (ULONG)gRefState;
    if (gCycleInit == 2 && gRefFrame == H->Frame && State != REF_NONE && State != REF_DONE && State != REF_FAILED) {
        Wait.QuadPart = -10000ll * W64_REF_WAIT_MS;
        (VOID)KeWaitForSingleObject(&gRefDone, Executive, KernelMode, FALSE, &Wait);
        State = (ULONG)gRefState;
    }
    if (State == REF_DONE && gRefFrame == H->Frame) {
        KeMemoryBarrier();
        Ref = gRef;
    }
    if (gCycleInit == 2 && gRefFrame == H->Frame) {
        RplJudge(O);                                /* (every point that will be taken is, now) */
    }
    if (!Loop) {
        RPL_TRACE("RPLW", ((ULONG64)State << 32) | gRefTie,
                  Ref != NULL ? ((ULONG64)gRefWidth << 32) | gRefHeight : 0);
    }

    w64rj_tiles_of(H->TargetWidth, H->TargetHeight, &Tx, &Ty);
    W4 = H->TargetWidth / W64RJ_REDUCE;
    H4 = H->TargetHeight / W64RJ_REDUCE;
    C = (W64RJ_COMPARE *)ExAllocatePool2 (POOL_FLAG_PAGED, sizeof(*C), W64_RPL_TAG);
    Th = (W64RJ_TILES_HEADER *)ExAllocatePool2 (POOL_FLAG_PAGED, sizeof(*Th) + (SIZE_T)Tx * Ty * sizeof(W64RJ_TILE),
                                                     W64_RPL_TAG);
    Gpu4 = (ULONG *)ExAllocatePool2 (POOL_FLAG_PAGED, (SIZE_T)W4 * H4 * 4 + 4, W64_RPL_TAG);
    Ref4 = (ULONG *)ExAllocatePool2 (POOL_FLAG_PAGED, (SIZE_T)W4 * H4 * 4 + 4, W64_RPL_TAG);
    Mask4 = (UCHAR *)ExAllocatePool2 (POOL_FLAG_PAGED, (SIZE_T)W4 * H4 + 4, W64_RPL_TAG);
    T.Size = 0x10000;
    T.At = 0;
    T.Buf = (CHAR *)ExAllocatePool2 (POOL_FLAG_PAGED, T.Size, W64_RPL_TAG);
    if (C == NULL || Th == NULL || Gpu4 == NULL || Ref4 == NULL || Mask4 == NULL || T.Buf == NULL) {
        RPL_FAIL(RPLX_MEMORY, (SIZE_T)Tx * Ty);
        goto Out;
    }
    T.Buf[0] = 0;
    Tiles = (W64RJ_TILE *)(Th + 1);
    /* the counts; the tiles' CRCs and the reductions only for the files (below) */
    w64rj_compare_counts(H, T1, T2, Ref, gRefWidth, gRefHeight, gRefWidth * 4, C, Tiles);
    Verdict = w64rj_a1_verdict(&C->All);
    if (Ref != NULL && (gUmdConfig & W64UMD_CFG_REPLAY_SHOW)) {
        O->RefCrc = RplCrc(Ref, gRefWidth * 4, gRefWidth, gRefHeight);     /* (cut 1's trace) */
    }
    O->Compared = TRUE;
    O->HaveRef = Ref != NULL;
    O->RefMs = gRefMs;
    O->All = C->All;
    O->Verdict = Verdict;
    if (Loop) {
        /* B0: no files but bad replays': the first as "B0-bad", then up to RPL_BAD_EACH of each class --
           nearly every pixel different ("all"), fair (no surface, or stable and read as at the mark), other */
        static volatile LONG Kept[3];
        static WCHAR Names[3][RPL_BAD_EACH][16];
        static const WCHAR *const Cls[3] = { L"all", L"fair", L"other" };
        ULONG k, n, j;

        if (Verdict != 0) {
            goto Out;
        }
        if (InterlockedCompareExchange(&gLoopBadWritten, 1, 0) == 0) {
            Name = L"B0-bad";
        } else {
            k = (ULONG64)C->All.Different * 2 > C->All.Compared ? 0 : O->Fair ? 1 : 2;
            n = (ULONG)InterlockedIncrement(&Kept[k]);
            if (n > RPL_BAD_EACH) {
                goto Out;
            }
            RtlCopyMemory(Names[k][n - 1], L"B0-bad-", 7 * sizeof(WCHAR));
            for (j = 0; Cls[k][j] != 0; j++) {
                Names[k][n - 1][7 + j] = Cls[k][j];
            }
            Names[k][n - 1][7 + j] = (WCHAR)(L'0' + n);
            Names[k][n - 1][8 + j] = 0;
            Name = Names[k][n - 1];
        }
    } else {
        RPL_TRACE("RPLQ", ((ULONG64)Verdict << 32) | C->All.Compared, ((ULONG64)C->All.Exact << 32) | C->All.Near);
        RPL_TRACE("RPLD", ((ULONG64)C->All.Different << 32) | C->All.MaxDiff,
                  ((ULONG64)C->All.Tainted << 32) | C->All.Unwritten);
    }
    w64rj_compare_extras(H, I, T1, T2, Ref, gRefWidth * 4, C, Tiles, Gpu4, Ref4, Mask4);

    /* the summary */
    Say(&T, "Woa64Replay %s: frame %u (marked %u), %u draws in the stream of %u listed (the frame had %u), target "
        "%ux%u format %u, job crc %08x flags %x\r\n", Loop ? "B0 (a replay of the loop)" : "A1", H->Frame, gRefFrame,
        I->Drawn, I->Draws, I->FrameDraws, H->TargetWidth, H->TargetHeight, I->Format, H->Crc32, H->Flags);
    Say(&T, "capture: %u snapshots (%u bytes), %u unknown, %u dropped, %u shadows (%u refused), %u surfaces of other "
        "processes\r\n", I->Snaps, I->SnapBytes, I->SnapsUnknown, I->SnapsDropped, I->Shadows, I->ShadowsRefused,
        I->Surfaces);
    Say(&T, "job: stage %d status %08x job status %d, %u us on the GPU, fault %x at %llx, extract %x; pass 1: crc %08x "
        "sentinels %u; job pass %u\r\n", Res->Stage, (ULONG)Res->Status, Res->JobStatus, Res->Microseconds, Res->Fault,
        Res->FaultAddress, Res->Extract, Res->TargetCrc, Res->Sentinels, w64rj_passed(H, Res));
    Say(&T, "reference: state %u (5 copied), tie %u (1 the flip of the present's own allocation, 2 the first flip "
        "after it), %ux%u, copied %u ms after the mark\r\n", State, gRefTie, Ref != NULL ? gRefWidth : 0,
        Ref != NULL ? gRefHeight : 0, gRefMs);
    for (i = 0; i < gSurfN; i++) {
        Say(&T, "surface %u: handle %08x, %ux%u, lock status %08x (103: no address sent), copy status %08x, %u ms "
            "after the mark (its content can be this much newer than what the frame drew)\r\n", i, gSurf[i].Km,
            gSurf[i].Width, gSurf[i].Height, (ULONG)gSurf[i].PinStatus, (ULONG)gSurf[i].Status, gSurf[i].Ms);
    }
    for (i = 0; i < gSurfN; i++) {
        static const CHAR *const Pt[RPL_CRCS] = { "mark", "present", "scanout", "copy", "GPU before", "GPU after" };
        ULONG k;

        Say(&T, "surface %u content (CRC, us after the mark, us to take; - not taken):", i);
        for (k = 0; k < RPL_CRCS; k++) {
            if (gSurf[i].CrcHave & (1L << k)) {
                Say(&T, " %s %08x at %u (%u)", Pt[k], gSurf[i].Crc[k], gSurf[i].CrcAt[k], gSurf[i].CrcCost[k]);
            } else {
                Say(&T, " %s -", Pt[k]);
            }
        }
        Say(&T, "\r\n");
    }
    if (O->Judged) {
        Say(&T, "surfaces over the cycle: class %u (0 none, 1 the same at mark, present and scanout, 2 changed after the "
            "present, 3 changed before it, 4 not every point taken), the GPU read %u (1 the mark's content, 2 the "
            "scanout's, 3 neither, 4 changing, 5 unknown), %s\r\n", O->SurfClass, O->SrcClass,
            O->Fair ? "a fair verdict" : "left out of the fair verdicts");
    }
    Say(&T, "surface records: %u, filled from the surfaces %u (the others: the pass's pattern)\r\n", O->SurfWanted,
        O->SurfRead);
    Say(&T, "verdict %u (2: every compared pixel within 1; 1: at most 1 in 1000 more than 1 apart; 0: fail or fewer "
        "than 4096 compared)\r\n", Verdict);
    Say(&T, "all (%ux%u): ", C->Width, C->Height);
    SayCounts(&T, &C->All);
    Say(&T, "draws (flags: 1 drawn, 2 pattern, 4 missing, 8 zeroed, 0x10 approximate, 0x20 clear, 0x40 surface; why: "
        "w64rj.h W64RJ_W_*):\r\n");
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
    if (NT_SUCCESS(RplWrite(Name, L"txt", T.Buf, (ULONG)T.At))) {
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
    if (NT_SUCCESS(RplWrite(Name, L"tiles", Th, sizeof(*Th) + C->TilesX * C->TilesY * sizeof(W64RJ_TILE)))) {
        *Files |= 1u << 4;
    }
    W4 = C->Width / W64RJ_REDUCE;
    H4 = C->Height / W64RJ_REDUCE;
    if (NT_SUCCESS(RplWrite(Name, L"gpu4.bgra", Gpu4, W4 * H4 * 4))) {
        *Files |= 1u << 5;
    }
    if (Ref != NULL && NT_SUCCESS(RplWrite(Name, L"ref4.bgra", Ref4, W4 * H4 * 4))) {
        *Files |= 1u << 6;
    }
    if (NT_SUCCESS(RplWrite(Name, L"mask4", Mask4, W4 * H4))) {
        *Files |= 1u << 7;
    }
    if (!Loop && (gUmdConfig & W64UMD_CFG_REPLAY_FILES)) {
        if (NT_SUCCESS(RplWrite(Name, L"pass2.bgra", T2, H->TargetStride * H->TargetHeight))) {
            *Files |= 1u << 8;
        }
        if (Ref != NULL && NT_SUCCESS(RplWrite(Name, L"ref.bgra", Ref, gRefWidth * 4 * gRefHeight))) {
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

/* ---------------------------------------------------------------------------------------------------------------- */
/* a job, start to end (our thread, PASSIVE_LEVEL). Loop (B0): no traces but failures, no files but a bad one's      */

static VOID RplClean(PVOID Ctx, PVOID Va, SIZE_T Bytes)
{
    w64csf_cache_sync((const W64CSF_INTERFACE *)Ctx, Va, Bytes);
}

/* the interface, an address space (and checks the GPU is up) */
static NTSTATUS GpuOpen(RPL_GPU *G, W64GPU_INFO *Info, LONG *Why)
{
    UNICODE_STRING U;
    OBJECT_ATTRIBUTES Oa;
    IO_STATUS_BLOCK Io;
    NTSTATUS Status;

    if (G->Gpu == NULL) {
        RtlInitUnicodeString(&U, L"\\??\\Woa64Gpu");
        InitializeObjectAttributes(&Oa, &U, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
        Status = ZwCreateFile(&G->Gpu, GENERIC_READ | GENERIC_WRITE | SYNCHRONIZE, &Oa, &Io, NULL, 0, 0, FILE_OPEN,
                              FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0);
        if (!NT_SUCCESS(Status)) {
            G->Gpu = NULL;
            *Why = RPLX_OPEN;
            return Status;
        }
        RtlZeroMemory(&G->If, sizeof(G->If));
        Status = ZwDeviceIoControlFile(G->Gpu, NULL, NULL, NULL, &Io, IOCTL_W64GPU_KERNEL_INTERFACE, NULL, 0, &G->If,
                                       sizeof(G->If));
        if (NT_SUCCESS(Status) && (G->If.Size != sizeof(G->If) || G->If.Version != W64CSF_VERSION ||
                                   G->If.Submit == NULL || G->If.CacheSync == NULL)) {
            Status = STATUS_REVISION_MISMATCH;      /* (an older Woa64Gpu.sys) */
        }
        if (!NT_SUCCESS(Status)) {
            ZwClose(G->Gpu);
            G->Gpu = NULL;
            *Why = RPLX_INTERFACE;
            return Status;
        }
    }
    Status = w64csf_info(&G->If, Info);
    if (!NT_SUCCESS(Status)) {
        *Why = RPLX_INTERFACE;
        return Status;
    }
    if (!Info->Ready) {
        *Why = RPLX_NOT_READY;
        return STATUS_DEVICE_NOT_READY;
    }
    if (G->Vm == NULL) {
        Status = w64csf_vm_create(&G->If, &G->Vm);
        if (!NT_SUCCESS(Status)) {
            G->Vm = NULL;
            *Why = RPLX_VM;
            return Status;
        }
    }
    return STATUS_SUCCESS;
}

/* everything given back (the address space takes its buffers, heap and imports with it) */
static VOID KeepMapDrop(RPL_GPU *G, RPL_KEEPMAP *K)
{
    if (K->Pfn != NULL) {
        (VOID)w64csf_bo_free(&G->If, G->Vm, K->GpuVa);
        ExFreePoolWithTag(K->Pfn, W64_RPL_TAG);
        K->Pfn = NULL;
    }
}

/* the kept mapping of these pages (made now if there is none): its GPU address, 0: none (the caller maps) */
static ULONG64 KeepMapFind(RPL_GPU *G, ULONG Km, const PFN_NUMBER *Pfn, ULONG Pages)
{
    RPL_KEEPMAP *K, *Old = &gKeepMap[0];
    W64CSF_BO B = { 0 };
    ULONG i;

    if (G != &gKeep || G->Vm == NULL) {
        return 0;
    }
    for (i = 0; i < RPL_KEEPMAP_MOST; i++) {
        K = &gKeepMap[i];
        if (K->Pfn != NULL && K->Km == Km) {
            if (K->Pages == Pages && RtlCompareMemory(K->Pfn, Pfn, (SIZE_T)Pages * sizeof(*Pfn)) ==
                                     (SIZE_T)Pages * sizeof(*Pfn)) {
                K->Used = ++gKeepMapUse;
                gKeepMapHits++;
                return K->GpuVa;
            }
            KeepMapDrop(G, K);                  /* (other pages under the same handle) */
        }
        if (Old->Pfn != NULL && (K->Pfn == NULL || K->Used < Old->Used)) {
            Old = K;
        }
    }
    gKeepMapMisses++;
    KeepMapDrop(G, Old);
    Old->Pfn = (PFN_NUMBER *)ExAllocatePool2(POOL_FLAG_NON_PAGED, (SIZE_T)Pages * sizeof(*Pfn), W64_RPL_TAG);
    if (Old->Pfn == NULL) {
        return 0;
    }
    if (!NT_SUCCESS(w64csf_bo_import(&G->If, G->Vm, (PFN_NUMBER *)Pfn, Pages, W64CSF_BO_READONLY, &B))) {
        ExFreePoolWithTag(Old->Pfn, W64_RPL_TAG);
        Old->Pfn = NULL;
        return 0;
    }
    RtlCopyMemory(Old->Pfn, Pfn, (SIZE_T)Pages * sizeof(*Pfn));
    Old->Km = Km;
    Old->Pages = Pages;
    Old->GpuVa = B.GpuVa;
    Old->Used = ++gKeepMapUse;
    return B.GpuVa;
}

static VOID GpuClose(RPL_GPU *G)
{
    if (G == &gKeep) {
        /* the kept targets go with the space: no picture of them is shown any more */
        LARGE_INTEGER Ms1;
        ULONG64 Tw = Us();
        ULONG k;

        Ms1.QuadPart = -10000ll;
        for (k = 0; k < RPL_BASES; k++) {
            InterlockedExchange(&gTgt[k].Flips, -1);
        }
        KeMemoryBarrier();
        for (k = 0; k < RPL_BASES; k++) {
            while (gTgtPic[k].Showing && Us() - Tw < 50000) {
                (VOID)KeDelayExecutionThread(KernelMode, FALSE, &Ms1);
            }
            gTgtPic[k].Cpu = NULL;
        }
        for (k = 0; k < W64RJ_KEPT_MOST; k++) {
            RtlZeroMemory(&gOff[k], sizeof(gOff[k]));   /* (the other targets' buffers go with the space too) */
            gOff[k].Gen = -1;
        }
    }
    if (G == &gKeep && G->Vm != NULL) {
        ULONG i;

        for (i = 0; i < RPL_KEEPMAP_MOST; i++) {
            KeepMapDrop(G, &gKeepMap[i]);
        }
    }
    if (G->Vm != NULL) {
        w64csf_vm_destroy(&G->If, G->Vm);
    }
    if (G->Gpu != NULL) {
        ZwClose(G->Gpu);
    }
    RtlZeroMemory(G, sizeof(*G));
}

/* buffer i at least Bytes (a kept one reused when big enough and alike), cached for the processors or (Cached
   FALSE: one only the GPU reads, filled once a job) write-combined, which needs no cleaning */
static NTSTATUS GpuBuffer(RPL_GPU *G, ULONG i, ULONG Bytes, ULONG Flags, BOOLEAN Cached)
{
    W64CSF_BO *B = &G->Bo[i];
    ULONG Want = Flags | (Cached ? W64CSF_BO_CACHED : 0);
    NTSTATUS Status;

    if (B->Bytes != 0 && (B->Bytes < Bytes || B->Flags != Want)) {
        (VOID)w64csf_bo_free(&G->If, G->Vm, B->GpuVa);
        RtlZeroMemory(B, sizeof(*B));
    }
    if (B->Bytes == 0) {
        Status = w64csf_bo_create(&G->If, G->Vm, Bytes, Want, B);
        G->Fresh[i] = NT_SUCCESS(Status);
        return Status;
    }
    return STATUS_SUCCESS;
}

static VOID GpuBufferFree(RPL_GPU *G, ULONG i)
{
    if (G->Bo[i].Bytes != 0) {
        (VOID)w64csf_bo_free(&G->If, G->Vm, G->Bo[i].GpuVa);
        RtlZeroMemory(&G->Bo[i], sizeof(G->Bo[i]));
    }
}

/* what the job's records and relocations do to each buffer: Recs[i] records fill it, Rels[i] relocations are in it,
   Surf[i] the one SURFACE record (at its start) when that is all that fills it */
static VOID BufferUse(const W64RJ_VIEW *V, ULONG *Recs, ULONG *Rels, const W64RJ_RECORD **Surf)
{
    const UCHAR *P = V->Rec;
    ULONG i;

    RtlZeroMemory(Recs, sizeof(ULONG) * W64RJ_BUFFERS_MOST);
    RtlZeroMemory(Rels, sizeof(ULONG) * W64RJ_BUFFERS_MOST);
    RtlZeroMemory((PVOID)Surf, sizeof(*Surf) * W64RJ_BUFFERS_MOST);
    for (i = 0; i < V->H->Records; i++) {
        const W64RJ_RECORD *R = (const W64RJ_RECORD *)P;

        if (R->Type != W64RJ_R_INFO && R->Buffer < W64RJ_BUFFERS_MOST) {
            Recs[R->Buffer]++;
            Surf[R->Buffer] = R->Type == W64RJ_R_SURFACE && R->Offset == 0 && Recs[R->Buffer] == 1 ? R : NULL;
        }
        P += sizeof(*R) + (R->Type == W64RJ_R_DATA || R->Type == W64RJ_R_INFO ? (((ULONG64)R->Bytes + 7) & ~7ull) : 0);
    }
    for (i = 0; i < V->H->Relocs; i++) {
        if (V->Rel[i].Buffer < W64RJ_BUFFERS_MOST) {
            Rels[V->Rel[i].Buffer]++;
        }
    }
    for (i = 0; i < W64RJ_BUFFERS_MOST; i++) {
        if (Recs[i] != 1 || Rels[i] != 0) {
            Surf[i] = NULL;
        }
    }
}

/* a SURFACE record's surface mapped in place (KEEP): its pages, cleaned, imported read-only; FALSE: not possible */
static BOOLEAN GpuImport(RPL_GPU *G, const W64RJ_RECORD *R, ULONG64 *Va, RPL_IMPORT *Imp, ULONG *CleanUs)
{
    ULONG Most = (ULONG)(((ULONG64)R->D * R->C) >> PAGE_SHIFT) + 2, Pages = 0, Offset = 0, Pitch = 0;
    PFN_NUMBER *Pfn;
    W64CSF_BO B = { 0 };
    LONG Moves = 0;
    NTSTATUS Status;

    const UCHAR *PinVa;
    const RPL_SURF *S;

    if (Most > W64CSF_IMPORT_MOST) {
        return FALSE;
    }
    /* pinned by the mark (gPinLock held shared by the job): its locked pages, which cannot move */
    S = SurfPinned(R->A, R->B, R->C, &PinVa);
    if (S != NULL) {
        Pages = (ULONG)ADDRESS_AND_SIZE_TO_SPAN_PAGES(MmGetMdlVirtualAddress(S->Pin), MmGetMdlByteCount(S->Pin));
        if (S->PinBpp != 4 || S->PinPitch != R->D || Pages > W64CSF_IMPORT_MOST) {
            return FALSE;                           /* (the job's texture has another pitch) */
        }
        ULONG64 Tc = Us();

        RplClean(&G->If, (PVOID)PinVa, MmGetMdlByteCount(S->Pin));     /* what the process wrote, to memory */
        *CleanUs += (ULONG)(Us() - Tc);
        B.GpuVa = KeepMapFind(G, R->A, MmGetMdlPfnArray(S->Pin), Pages);
        if (B.GpuVa != 0) {
            *Va = B.GpuVa + MmGetMdlByteOffset(S->Pin);
            Imp->GpuVa = B.GpuVa;
            Imp->Km = 0;
            Imp->Moves = 0;
            Imp->Kept = TRUE;
            return TRUE;
        }
        Imp->Kept = FALSE;
        Status = w64csf_bo_import(&G->If, G->Vm, MmGetMdlPfnArray(S->Pin), Pages, W64CSF_BO_READONLY, &B);
        if (!NT_SUCCESS(Status)) {
            return FALSE;
        }
        *Va = B.GpuVa + MmGetMdlByteOffset(S->Pin);
        Imp->GpuVa = B.GpuVa;
        Imp->Km = 0;                                /* (not looked up again after the job) */
        Imp->Moves = 0;
        return TRUE;
    }
    Pfn = (PFN_NUMBER *)ExAllocatePool2 (POOL_FLAG_NON_PAGED, (SIZE_T)Most * sizeof(PFN_NUMBER), W64_RPL_TAG);
    if (Pfn == NULL) {
        return FALSE;
    }
    Status = W64SurfacePages(gSurfProcess, R->A, R->B, R->C, Pfn, Most, &Pages, &Offset, &Pitch, &Moves, RplClean,
                             &G->If);
    if (NT_SUCCESS(Status) && Pitch == R->D) {
        Status = w64csf_bo_import(&G->If, G->Vm, Pfn, Pages, W64CSF_BO_READONLY, &B);
    } else if (NT_SUCCESS(Status)) {
        Status = STATUS_NOT_SUPPORTED;              /* (the job's texture has another pitch) */
    }
    ExFreePoolWithTag(Pfn, W64_RPL_TAG);
    if (!NT_SUCCESS(Status)) {
        return FALSE;
    }
    *Va = B.GpuVa + Offset;
    Imp->GpuVa = B.GpuVa;
    Imp->Kept = FALSE;
    Imp->Km = R->A;
    Imp->Moves = Moves;
    return TRUE;
}

/*
 * Cut 1: a replay on the panel, once, for the flip it belongs to. Only a complete and verified one: the job ran
 * without fault or timeout (the caller), it is the marked frame's, compared with that frame's own flip as it went to
 * the panel, verdict 1 or 2, every pixel of the target compared (nothing tainted, unwritten or outside the
 * reference), every surface read (or mapped) and not moved. Anything else leaves the panel to the rasterizer's
 * picture, as it is. The first two go to the panel with a full read-back, later ones read back every 16th line.
 */
static volatile LONG gShowCount;

static VOID RplShow(const W64RJ_HEADER *H, const UCHAR *Target, const W64RJ_RESULT *Res, RPL_OUT *O, ULONG Verdict,
                    BOOLEAN Marked)
{
    W64_SHOW_RESULT S;
    ULONG Why = 0;
    LONG Panel = gRefPanel;

    if (!Marked || !O->Compared || !O->HaveRef || gRefFrame != H->Frame) {
        Why = RPL_SHOW_NO_REFERENCE;
    } else if (Verdict == 0 || (O->StepB && Verdict != 2)) {
        Why = RPL_SHOW_VERDICT;                 /* (step B: every pixel within 1 of the rasterizer's) */
    } else if (O->All.Tainted != 0 || O->All.Unwritten != 0 ||
               O->All.Compared != H->TargetWidth * H->TargetHeight || gRefWidth != H->TargetWidth ||
               gRefHeight != H->TargetHeight) {
        Why = RPL_SHOW_PARTIAL;
    } else if (O->SurfRead < O->SurfWanted || O->ImportMoved != 0) {
        Why = RPL_SHOW_UNVERIFIED;
    } else if (!gRefOnPanel) {
        Why = RPL_SHOW_NOT_ON_PANEL;
    }
    if (Why != 0) {
        O->Show = RPL_SHOW_REFUSED + Why;
        RplTraceOn(&gShowTraces, TAG4('R', 'P', 'L', 'K'), ((ULONG64)O->Show << 32) | Verdict,
                   ((ULONG64)O->All.Tainted << 32) | O->All.Unwritten);
        return;
    }
    if (O->StepB && (gUmdConfig & W64UMD_CFG_STEPB_MARK)) {
        SbMark((UCHAR *)Target, H->TargetWidth, H->TargetHeight, H->TargetStride);   /* (compared already) */
    }
    W64Show(Target, H->TargetWidth, H->TargetHeight, H->TargetStride, Panel, O->RefCrc,
            InterlockedIncrement(&gShowCount) <= 2 ? 1 : 16, &S);
    if (O->StepB && S.Outcome == W64_SHOW_SHOWN) {
        ULONG Ms = (ULONG)((Us() - gBaseFlipUs) / 1000);
        w64rj_range_add(&gSb.ShownMs, Ms);
        gSb.Hist[SbBucket(Ms)]++;
    }
    O->ShowChecked = S.Checked;
    O->ShowSame = S.Same;
    O->ShowSameUs = S.SameUs;
    O->Show = S.Outcome;
    O->ShowWriteUs = S.WriteUs;
    O->ShowReadUs = S.ReadUs;
    O->ShowMatch = S.Outcome == W64_SHOW_SHOWN && S.Expect == S.Panel;
    RplTraceOn(&gShowTraces, TAG4('R', 'P', 'L', 'Y'), ((ULONG64)Res->TargetCrc << 32) | O->RefCrc,
               ((ULONG64)S.Expect << 32) | S.Panel);
    RplTraceOn(&gShowTraces, TAG4('R', 'P', 'L', 'K'), ((ULONG64)S.Outcome << 32) | S.Every,
               ((ULONG64)S.WriteUs << 32) | S.ReadUs);
}

static ULONG gNotWhole[7], gNotWholeWhy[16];
static ULONG gCopyWhyNot[8];                    /* W64RJ_A1INFO.Pad's bits, jobs */    /* by W64RJ_NW_* bit; NW_DRAW by the draw's reason */
static ULONG gPatternWhy[12];                   /* W64RJ_A1INFO.PatternWhy's bits (W64RJ_PW_*), jobs */
static ULONG gSnapsDroppedMax, gSnapsDroppedSum, gShadowsRefusedMax;
static ULONG gWholeJobs[2];             /* the loop's jobs: [1] with W64RJ_F_WHOLE (the whole frame is the job's) */

static VOID RplRun(UCHAR *Job, ULONG Bytes, BOOLEAN Loop, RPL_OUT *O)
{
    RPL_GPU *G, Own;
    UCHAR *Cpu[W64RJ_BUFFERS_MOST];
    ULONG64 Va[W64RJ_BUFFERS_MOST], T0 = Us(), T1 = 0, Tp;
    ULONG Recs[W64RJ_BUFFERS_MOST], Rels[W64RJ_BUFFERS_MOST];
    const W64RJ_RECORD *Surf[W64RJ_BUFFERS_MOST];
    RPL_IMPORT Imp[W64RJ_BUFFERS_MOST];
    BOOLEAN Alias[W64RJ_BUFFERS_MOST];
    ULONG NImp = 0;
    BOOLEAN Wc[W64RJ_BUFFERS_MOST];
    W64RJ_LOADED Ld;
    W64GPU_INFO Info, After;
    W64GPU_RESULT R;
    W64RJ_RESULT Res;
    W64RJ_VIEW V;
    const W64RJ_HEADER *H = (const W64RJ_HEADER *)Job;
    UCHAR *Target = NULL, *Target2 = NULL;
    const W64RJ_A1INFO *A1 = NULL;
    BOOLEAN Keep = Loop && (gUmdConfig & W64UMD_CFG_REPLAY_KEEP) != 0, Failed = FALSE, Pinned = FALSE;
    BOOLEAN Snap = Keep && (gUmdConfig & W64UMD_CFG_REPLAY_SNAP) != 0;
    BOOLEAN Direct = Keep && DIRECT_ON() && Bytes >= sizeof(*H) && gDir.State == DIR_FLYING && gDir.Frame == H->Frame;
    ULONG64 Tq;
    RPL_READ Rd;
    ULONG i, Files = 0, TargetBytes = 0, Verdict = 0, Bb = ~0u;
    LONG Slot = -1, HeldFlips = 0, TgtFlipsWas = -1;
    BOOLEAN InPlace = FALSE, Swapped = FALSE, TgtValid = FALSE;
    const W64RJ_RECORD *KRec[W64RJ_KEPT_MOST];
    ULONG KSlot[W64RJ_KEPT_MOST], NK = 0, KMissing = 0;
    BOOLEAN KValid[W64RJ_KEPT_MOST];
    ULONG64 KVa[W64RJ_KEPT_MOST];
    W64CSF_BO KTmp;
    PVOID SlotAlloc = NULL;
    ULONG64 TgtVa = 0;
    W64CSF_BO TgtTmp;
    LARGE_INTEGER Wait;
    NTSTATUS Status;
    LONG Why = 0;
    int Check;

    RtlZeroMemory(O, sizeof(*O));
    RtlZeroMemory(&Res, sizeof(Res));
    RtlZeroMemory(&R, sizeof(R));
    RtlZeroMemory(&Info, sizeof(Info));
    RtlZeroMemory(&After, sizeof(After));
    RtlZeroMemory(Alias, sizeof(Alias));
    RtlZeroMemory(Wc, sizeof(Wc));
    RtlZeroMemory(&Ld, sizeof(Ld));
    RtlZeroMemory(Cpu, sizeof(Cpu));
    RtlZeroMemory(Va, sizeof(Va));
    RtlZeroMemory(&Own, sizeof(Own));
    RtlZeroMemory(&Rd, sizeof(Rd));
    G = Keep ? &gKeep : &Own;
    if (Direct) {
        (VOID)KeWaitForSingleObject(&gDir.Lock, Executive, KernelMode, FALSE, NULL);    /* (the scanout may still
                                                                                           read the last target) */
    }
    O->Kept = Keep;
    O->Snap = Snap;
    O->Passes = 2;
    Res.Magic = W64RJ_RESULT_MAGIC;
    Res.Kind = H->Kind;
    Res.Stage = W64RJ_S_RECEIVED;
    O->Frame = Bytes >= sizeof(*H) ? H->Frame : 0;
    if (!Loop) {
        RPL_TRACE("RPLR", ((ULONG64)H->Kind << 32) | Bytes, ((ULONG64)H->Crc32 << 32) | H->Flags);
    }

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
        O->Passes = A1->Passes == 1 ? 1 : 2;
        O->SurfWanted = O->Passes * A1->Surfaces;
    }
    Res.Stage = W64RJ_S_CHECKED;
    if (Loop && A1 != NULL) {
        gWholeJobs[(H->Flags & W64RJ_F_WHOLE) != 0]++;
        for (i = 0; i < 7; i++) {
            gNotWhole[i] += (A1->Reserved >> i) & 1;
        }
        for (i = 0; i < 8; i++) {
            gCopyWhyNot[i] += (A1->Pad >> i) & 1;
        }
        for (i = 0; i < 12; i++) {
            gPatternWhy[i] += (A1->PatternWhy >> i) & 1;
        }
        gSnapsDroppedSum += A1->SnapsDropped;
        gSnapsDroppedMax = A1->SnapsDropped > gSnapsDroppedMax ? A1->SnapsDropped : gSnapsDroppedMax;
        gShadowsRefusedMax = A1->ShadowsRefused > gShadowsRefusedMax ? A1->ShadowsRefused : gShadowsRefusedMax;
        if (A1->Reserved & W64RJ_NW_DRAW) {
            gNotWholeWhy[(A1->Reserved >> 8) & 15]++;
        }
    }

    /* Woa64Gpu's kernel interface and our address space (kept ones as they are) */
    Tq = Us();
    Status = GpuOpen(G, &Info, &Why);
    O->OpenUs = (ULONG)(Us() - Tq);
    if (!NT_SUCCESS(Status)) {
        Res.Stage = -W64RJ_S_INTERFACE;
        Res.Status = Status;
        RPL_FAIL(Why, Status);
        Failed = TRUE;
        goto Done;
    }
    Res.GpuJobsBefore = Info.Jobs;
    if (H->TilerFeatures != 0 && Info.TilerFeatures != H->TilerFeatures) {
        Res.Stage = -W64RJ_S_INTERFACE;
        Res.Status = STATUS_REVISION_MISMATCH;
        RPL_FAIL(RPLX_NOT_READY, ((ULONG64)Info.TilerFeatures << 8) | Info.Ready);
        Failed = TRUE;
        goto Done;
    }
    Res.Stage = W64RJ_S_INTERFACE;

    /* the buffers: in place (KEEP: a surface's pages), not used (a one-pass job's second target and surface copies:
       given the first target's address), or ours (kept ones reused) */
    BufferUse(&V, Recs, Rels, Surf);
    RtlZeroMemory(Imp, sizeof(Imp));
    /* the mark's pinned pages stay as they are until the read-back (a process going away waits for it) */
    PinShared();
    Pinned = TRUE;
    Bb = ~0u;
    for (i = 0; i < H->Buffers; i++) {
        if (V.Buf[i].Flags & W64RJ_B_BASE) {
            Bb = i;                                 /* (step B: no records, only the preload's descriptor names it) */
        }
    }
    O->StepB = (H->Flags & W64RJ_F_STEPB) != 0;
    O->Clears = O->StepB && Bb == ~0u && (H->Flags & W64RJ_F_CLEARS) != 0;
    InPlace = (H->Flags & W64RJ_F_INPLACE) != 0;
    if (InPlace) {
        if (!Keep || !STEPB_ON() || A1 == NULL || !O->StepB || Bb != ~0u || H->TargetBuffer >= H->Buffers) {
            O->SbWhy = RPL_SB_NO_BUFFER;
            Res.Stage = -W64RJ_S_BUFFERS;
            Res.Status = STATUS_NOT_SUPPORTED;
            goto Done;
        }
        Slot = gBaseHeld;
        HeldFlips = gBaseHeldFlips;
        if (gCycleInit != 2 || gRefFrame != H->Frame || gRefEarly != 1 || Slot < 0 || Slot >= (LONG)RPL_BASES) {
            O->SbWhy = RPL_SB_NO_COPY;          /* (the target is its flip buffer's: known with the mark only) */
            Res.Stage = -W64RJ_S_BUFFERS;
            Res.Status = STATUS_NOT_FOUND;
            Slot = -1;
            goto Done;
        }
        SlotAlloc = gBase[Slot].Alloc;
        TgtTmp = G->Bo[H->TargetBuffer];
        G->Bo[H->TargetBuffer] = G->Tgt[Slot];
        G->Tgt[Slot] = TgtTmp;
        TgtVa = G->Bo[H->TargetBuffer].GpuVa;
        Swapped = TRUE;
        /* from here the target is not a picture (its buffer may be made anew, then it is written): the scanout
           must not start on it, and one reading it is waited for a little */
        TgtFlipsWas = InterlockedExchange(&gTgt[Slot].Flips, -1);
        {
            LARGE_INTEGER Ms1;
            ULONG64 Tw = Us();

            Ms1.QuadPart = -10000ll;
            KeMemoryBarrier();
            while (gTgtPic[Slot].Showing && Us() - Tw < 50000) {
                (VOID)KeDelayExecutionThread(KernelMode, FALSE, &Ms1);
            }
        }
    }
    if (Bb != ~0u && (!Keep || !STEPB_ON() || A1 == NULL || !O->StepB ||
                      V.Buf[Bb].Bytes < W64RJ_BASE_STRIDE(H->TargetWidth) * H->TargetHeight)) {
        O->SbWhy = RPL_SB_NO_BUFFER;            /* (a base only the step B loop fills) */
        Res.Stage = -W64RJ_S_BUFFERS;
        Res.Status = STATUS_NOT_SUPPORTED;
        goto Done;
    }
    if (O->StepB && Bb == ~0u && !O->Clears && !InPlace) {
        O->SbWhy = RPL_SB_NO_BUFFER;
        Res.Stage = -W64RJ_S_BUFFERS;
        Res.Status = STATUS_NOT_SUPPORTED;
        goto Done;
    }
    /* the frame's other targets that live on between jobs (W64RJ_R_KEPT): their kept buffers into the job's */
    if (Keep && G == &gKeep) {
        const UCHAR *P = V.Rec;
        ULONG k, s;

        if (gOffProcess != gSurfProcess || gOffProcessTime != gSurfProcessTime ||
            InterlockedExchange(&gOffDrop, 0) != 0) {
            for (s = 0; s < W64RJ_KEPT_MOST; s++) {
                gOff[s].Gen = -1;                   /* (another process's resources: none of these) */
                gOff[s].Id = gOff[s].Serial = 0;
            }
            gOffProcess = gSurfProcess;
            gOffProcessTime = gSurfProcessTime;
        }
        for (k = 0; k < H->Records; k++) {
            const W64RJ_RECORD *Kr = (const W64RJ_RECORD *)P;

            P += sizeof(*Kr) + (Kr->Type == W64RJ_R_DATA || Kr->Type == W64RJ_R_INFO ? (((ULONG64)Kr->Bytes + 7) & ~7ull) : 0);
            if (Kr->Type != W64RJ_R_KEPT) {
                continue;
            }
            if (!Direct || NK == W64RJ_KEPT_MOST || Kr->Buffer >= H->Buffers || Kr->Buffer == H->TargetBuffer ||
                Kr->Buffer == H->StreamBuffer) {
                /* (not the direct path after all, or not a record of ours: its buffer is the job's own, without
                   the earlier content) */
                KMissing += (Kr->D & W64RJ_K_NEEDS) != 0;
                continue;
            }
            gOffStat.Records++;
            gOffStat.Needs += (Kr->D & W64RJ_K_NEEDS) != 0;
            for (s = 0; s < W64RJ_KEPT_MOST && (gOff[s].Id != Kr->A || gOff[s].Serial != Kr->B); s++) {
            }
            if (s == W64RJ_KEPT_MOST && !(Kr->D & W64RJ_K_NEEDS)) {
                /* started by this job: the slot longest not named, none of this job's */
                ULONG q, j, Total = 0;

                for (q = 0; q < W64RJ_KEPT_MOST; q++) {
                    for (j = 0; j < NK && KSlot[j] != q; j++) {
                    }
                    if (j == NK && (s == W64RJ_KEPT_MOST || gOff[q].Us < gOff[s].Us)) {
                        s = q;
                    }
                }
                if (s != W64RJ_KEPT_MOST) {
                    gOffStat.Evicted += gOff[s].Id != 0;
                    gOff[s].Id = Kr->A;
                    gOff[s].Serial = Kr->B;
                    gOff[s].Gen = -1;
                    /* (room: the others longest not named go while all of them are too much) */
                    for (;;) {
                        ULONG Old = W64RJ_KEPT_MOST;

                        Total = Kr->Bytes;
                        for (q = 0; q < W64RJ_KEPT_MOST; q++) {
                            for (j = 0; j < NK && KSlot[j] != q; j++) {
                            }
                            if (j != NK) {
                                Total += KRec[j]->Bytes;    /* (this job's: its buffer is in Bo[] now) */
                                continue;
                            }
                            if (q == s || G->Off[q].Bytes == 0) {
                                continue;
                            }
                            Total += (ULONG)G->Off[q].Bytes;
                            if (j == NK && (Old == W64RJ_KEPT_MOST || gOff[q].Us < gOff[Old].Us)) {
                                Old = q;
                            }
                        }
                        if (Total <= RPL_OFF_BYTES_MOST || Old == W64RJ_KEPT_MOST) {
                            break;
                        }
                        (VOID)w64csf_bo_free(&G->If, G->Vm, G->Off[Old].GpuVa);
                        RtlZeroMemory(&G->Off[Old], sizeof(G->Off[Old]));
                        RtlZeroMemory(&gOff[Old], sizeof(gOff[Old]));
                        gOff[Old].Gen = -1;
                        gOffStat.Evicted++;
                    }
                }
            }
            if (s == W64RJ_KEPT_MOST) {
                gOffStat.NoSlot++;
                KMissing += (Kr->D & W64RJ_K_NEEDS) != 0;
                continue;
            }
            for (i = 0; i < NK && KSlot[i] != s; i++) {
            }
            if (i != NK) {
                KMissing++;                         /* (one resource named twice: not a job of ours) */
                continue;
            }
            KRec[NK] = Kr;
            KSlot[NK] = s;
            KValid[NK] = gOff[s].Gen >= 0 && gOff[s].Gen == (LONG)Kr->C && G->Off[s].Bytes >= Kr->Bytes;
            KVa[NK] = G->Off[s].GpuVa;
            if (Kr->D & W64RJ_K_NEEDS) {
                if (KValid[NK]) {
                    gOffStat.Valid++;
                } else {
                    if (gOffStat.GenOff < 4) {
                        gOffStat.GenSeen[gOffStat.GenOff * 2] = gOff[s].Gen;
                        gOffStat.GenSeen[gOffStat.GenOff * 2 + 1] = (LONG)Kr->C;
                    }
                    gOffStat.GenOff++;
                    KMissing++;
                }
            }
            gOff[s].Gen = -1;                       /* (written from here, or its buffer made anew) */
            gOff[s].Us = Us();
            KTmp = G->Bo[Kr->Buffer];
            G->Bo[Kr->Buffer] = G->Off[s];
            G->Off[s] = KTmp;
            NK++;
        }
        gOffStat.Jobs += NK != 0 || KMissing != 0;
        if (A1 != NULL) {
            gOffStat.Sent += A1->Kept;
            gOffStat.SentNeeds += A1->KeptNeeds;
            gOffStat.SentWrites += A1->KeptWrites;
        }
    }
    for (i = 0; i < H->Buffers; i++) {
        /* (a kept buffer not used by this job stays for the next: B0 r161, one-pass and two-pass replays freeing
           and making each other's 18 MB buffers took much of the set-up) */
        if (A1 != NULL && Keep && !Snap && Surf[i] != NULL && i != H->TargetBuffer && i != H->StreamBuffer) {
            BOOLEAN Mapped;

            Tq = Us();
            Mapped = GpuImport(G, Surf[i], &Va[i], &Imp[NImp], &O->ImportCleanUs);
            O->ImportUs += (ULONG)(Us() - Tq);
            if (Mapped) {
                NImp++;
                O->Imported++;
                continue;
            }
            O->ImportFailed++;
        }
        if (O->Passes == 1 && Recs[i] == 0 && Rels[i] == 0 && i != H->TargetBuffer && i != H->StreamBuffer &&
            i != Bb) {
            Alias[i] = TRUE;
            continue;
        }
        Tq = Us();
        /* (SNAP: a surface's buffer is filled from the mark's copy and only the GPU reads it: write-combined, no
           cleaning of its 18 MB; B0 r163/r164: the live surface's cleaning and mapping took most of the set-up) */
        Wc[i] = (Snap && Surf[i] != NULL && i != H->TargetBuffer && i != H->StreamBuffer) || i == Bb;
        Ld.Kept[i] = Keep && G->Bo[i].Bytes != 0;
        Status = GpuBuffer(G, i, V.Buf[i].Bytes, (V.Buf[i].Flags & W64RJ_B_EXECUTE) ? W64CSF_BO_EXECUTE : 0, !Wc[i]);
        if (Status == STATUS_QUOTA_EXCEEDED || Status == STATUS_INSUFFICIENT_RESOURCES || Status == STATUS_NO_MEMORY) {
            ULONG q, j;

            /* no room: the other targets no record of this job names go, and once more */
            for (q = 0; q < W64RJ_KEPT_MOST; q++) {
                for (j = 0; j < NK && KSlot[j] != q; j++) {
                }
                if (j == NK && G->Off[q].Bytes != 0) {
                    (VOID)w64csf_bo_free(&G->If, G->Vm, G->Off[q].GpuVa);
                    RtlZeroMemory(&G->Off[q], sizeof(G->Off[q]));
                    RtlZeroMemory(&gOff[q], sizeof(gOff[q]));
                    gOff[q].Gen = -1;
                    gOffStat.Evicted++;
                }
            }
            Status = GpuBuffer(G, i, V.Buf[i].Bytes, (V.Buf[i].Flags & W64RJ_B_EXECUTE) ? W64CSF_BO_EXECUTE : 0, !Wc[i]);
        }
        Ld.Kept[i] = Ld.Kept[i] && !G->Fresh[i];
        O->BuffersUs += (ULONG)(Us() - Tq);
        if (!NT_SUCCESS(Status)) {
            Res.Stage = -W64RJ_S_BUFFERS;
            Res.Status = Status;
            RPL_FAIL(RPLX_BO, ((ULONG64)i << 32) | (ULONG)Status);
            Failed = TRUE;
            goto Done;
        }
        Cpu[i] = (UCHAR *)G->Bo[i].Cpu;
        Va[i] = G->Bo[i].GpuVa;
    }
    for (i = 0; i < NK; i++) {
        if (KValid[i] && (G->Bo[KRec[i]->Buffer].GpuVa != KVa[i] || G->Fresh[KRec[i]->Buffer])) {
            KValid[i] = FALSE;                      /* (made anew: what it held is gone) */
            gOffStat.Fresh++;
            KMissing += (KRec[i]->D & W64RJ_K_NEEDS) != 0;
        }
    }
    for (i = 0; i < H->Buffers; i++) {
        if (Alias[i]) {
            Va[i] = Va[H->TargetBuffer];            /* (named only by the descriptors of the pass not run) */
        }
    }
    for (; i < W64RJ_BUFFERS_MOST; i++) {
        if (Keep) {
            GpuBufferFree(G, i);                    /* (a kept buffer this job has not) */
        }
    }
    Tq = Us();
    if (H->HeapChunks != 0) {
        if (G->HeapMade && G->Heap.ChunkBytes != H->HeapChunkBytes) {
            Status = STATUS_REVISION_MISMATCH;      /* (one heap a space: the next replay starts a new one) */
        } else if (G->HeapMade) {
            Status = w64csf_heap_reset(&G->If, G->Vm, &G->Heap);
        } else {
            Status = w64csf_heap_create(&G->If, G->Vm, H->HeapChunkBytes, H->HeapChunks, &G->Heap);
            G->HeapMade = NT_SUCCESS(Status);
        }
        if (!NT_SUCCESS(Status)) {
            Res.Stage = -W64RJ_S_BUFFERS;
            Res.Status = Status;
            RPL_FAIL(RPLX_HEAP, Status);
            Failed = TRUE;
            goto Done;
        }
    }
    O->HeapUs = (ULONG)(Us() - Tq);
    /* step B: the target's earlier content, from the copy of its frame's flip buffer (none: the job is not run, its
       picture could not be right) */
    if (InPlace) {
        UCHAR *T = Cpu[H->TargetBuffer];
        ULONG k;

        TgtValid = TgtVa != 0 && G->Bo[H->TargetBuffer].GpuVa == TgtVa && gTgt[Slot].Alloc == SlotAlloc &&
                   TgtFlipsWas == HeldFlips;
        if (!TgtValid) {
            ULONG w = TgtVa == 0 || G->Bo[H->TargetBuffer].GpuVa != TgtVa ? 0 : gTgt[Slot].Alloc != SlotAlloc ? 1 :
                      TgtFlipsWas != -1 ? 2 : 3;

            if (w == 2 && gTgtWhy[2] < 4) {
                gTgtFlipsSeen[gTgtWhy[2] * 2] = TgtFlipsWas;
                gTgtFlipsSeen[gTgtWhy[2] * 2 + 1] = HeldFlips;
            }
            gTgtWhy[w]++;
        }
        RtlZeroMemory(gJobBox, sizeof(gJobBox));
        if (!O->Clears && A1->Draws != 0) {
            gJobBox[0] = A1->Draw[0].X0;
            gJobBox[1] = A1->Draw[0].Y0;
            gJobBox[2] = A1->Draw[0].X1;
            gJobBox[3] = A1->Draw[0].Y1;
        }
        if (!O->Clears) {
            O->SbWhy = BaseBind(H->Frame, T, H->TargetWidth, H->TargetHeight, H->TargetStride, O, TgtValid, Slot);
            if (O->SbWhy == RPL_SB_BOUND && A1->Copies != 0 &&
                !BaseCopies(A1, T, H->TargetWidth, H->TargetHeight, H->TargetStride)) {
                O->SbWhy = RPL_SB_WRONG;
            }
            if (O->SbWhy != RPL_SB_BOUND) {
                Res.Stage = -W64RJ_S_BUFFERS;
                Res.Status = STATUS_NOT_FOUND;
                goto Done;
            }
            /* (what the processors wrote, to memory before the GPU reads it) */
            if (!TgtValid) {
                w64csf_cache_sync(&G->If, T, H->TargetStride * H->TargetHeight);
            } else {
                for (k = 0; k < A1->Copies && k < W64RJ_A1_COPIES; k++) {
                    const W64RJ_A1COPY *c = &A1->Copy[k];

                    w64csf_cache_sync(&G->If, T + (SIZE_T)c->Dy * H->TargetStride + (SIZE_T)c->Dx * 4,
                                      (ULONG)(c->Y1 - c->Y0 - 1) * H->TargetStride + (ULONG)(c->X1 - c->X0) * 4);
                }
            }
        }
        if (TgtValid) {
            gTgtKept++;
        } else {
            gTgtSeeded++;
        }
    }
    if (Bb != ~0u) {
        O->SbWhy = BaseBind(H->Frame, Cpu[Bb], H->TargetWidth, H->TargetHeight, W64RJ_BASE_STRIDE(H->TargetWidth), O,
                            FALSE, -1);
        if (O->SbWhy == RPL_SB_BOUND && A1 != NULL && A1->Copies != 0 &&
            !BaseCopies(A1, Cpu[Bb], H->TargetWidth, H->TargetHeight, W64RJ_BASE_STRIDE(H->TargetWidth))) {
            O->SbWhy = RPL_SB_WRONG;
        }
        if (O->SbWhy != RPL_SB_BOUND) {
            Res.Stage = -W64RJ_S_BUFFERS;
            Res.Status = STATUS_NOT_FOUND;
            goto Done;
        }
    }
    Res.Stage = W64RJ_S_BUFFERS;
    if (!Loop) {
        RPL_TRACE("RPLB", ((ULONG64)H->Buffers << 32) | H->Relocs, G->Heap.ContextVa);
    }
    Tp = Us();
    O->AllocUs = (ULONG)(Tp - T0);
    /* A2: the marked frame's surfaces, once their copy is done */
    Rd.Marked = gCycleInit == 2 && gRefFrame == H->Frame;
    Rd.Direct = Keep && !Snap;
    if (A1 != NULL && A1->Surfaces != 0 && Rd.Marked && gSurfCopying) {
        Wait.QuadPart = -10000ll * W64_SURF_WAIT_MS;
        (VOID)KeWaitForSingleObject(&gSurfDone, Executive, KernelMode, FALSE, &Wait);
    }
    O->WaitUs = (ULONG)(Us() - Tp);
    Tp = Us();
    w64rj_load_kept(&V, Cpu, Va, G->Heap.ContextVa, G->Heap.FirstChunkVa, RplSurfRead, &Rd, &O->SurfRead, &Ld);
    O->LoadedUs = (ULONG)(Us() - Tp);
    /* what the processors wrote, in memory for the GPU (it does not snoop their caches): a new buffer whole (its
       zeroes), a kept one over what this load wrote; write-combined ones not at all */
    for (i = 0; i < H->Buffers; i++) {
        if (Cpu[i] == NULL || Wc[i]) {
            continue;
        }
        if (G->Fresh[i]) {
            w64csf_cache_sync(&G->If, Cpu[i], G->Bo[i].Bytes);
            O->CleanBytes += G->Bo[i].Bytes;
            G->Fresh[i] = FALSE;
        } else if (Ld.Hi[i] > Ld.Lo[i]) {
            w64csf_cache_sync(&G->If, Cpu[i] + Ld.Lo[i], Ld.Hi[i] - Ld.Lo[i]);
            O->CleanBytes += Ld.Hi[i] - Ld.Lo[i];
        }
    }
    O->CopiedBytes = (ULONG)Ld.Copied;
    O->SameBytes = (ULONG)Ld.Same;
    O->FilledBytes = (ULONG)Ld.Filled;
    Res.Stage = W64RJ_S_RELOCATED;
    O->LoadUs = (ULONG)(Us() - Tp);
    Res.SetupUs = (ULONG)(Us() - T0);
    if (!Loop && A1 != NULL && A1->Surfaces != 0) {
        RPL_TRACE("RPLV", ((ULONG64)O->SurfWanted << 32) | O->SurfRead,
                  gSurfN != 0 ? ((ULONG64)gSurf[0].Km << 32) | gSurf[0].Ms : 0);
    }

    /* the surfaces the GPU reads live: their content just before and (below) just after it does */
    if (A1 != NULL && A1->Surfaces != 0 && Rd.Marked && Keep && !Snap) {
        SurfCrcTake(RPL_CRC_JOB0, TRUE, TRUE);
    }

    /* the one submission */
    Status = w64csf_submit(&G->If, G->Vm, Va[H->StreamBuffer] + H->StreamOffset, H->StreamBytes, H->TimeoutMs, &R);
    T1 = Us();
    Res.Status = Status;
    Res.JobStatus = R.Status;
    Res.Microseconds = R.Microseconds;
    Res.Fault = R.Fault;
    Res.Extract = R.Extract;
    Res.FaultAddress = R.FaultAddress;
    if (!NT_SUCCESS(Status)) {
        Res.Stage = -W64RJ_S_SUBMITTED;
        RPL_FAIL(RPLX_SUBMIT, Status);
        Failed = TRUE;
        goto Done;
    }
    Res.Stage = W64RJ_S_SUBMITTED;
    if (!Loop) {
        RPL_TRACE("RPLS", ((ULONG64)(ULONG)R.Status << 32) | R.Microseconds, ((ULONG64)R.Fault << 32) | R.Extract);
    }
    if (R.Status != 0 || R.FaultAddress != 0) {
        RPL_TRACE("RPLF", R.FaultAddress, R.Fault);
        Failed = TRUE;
    }
    if (A1 != NULL && A1->Surfaces != 0 && Rd.Marked && Keep && !Snap) {
        SurfCrcTake(RPL_CRC_JOB1, TRUE, TRUE);
    }
    (VOID)w64csf_info(&G->If, &After);
    Res.Restarts = After.Restarts;
    /* the surfaces mapped in place: still where they were while the GPU read them (pinned ones cannot move) */
    for (i = 0; i < NImp; i++) {
        if (Imp[i].Km != 0 && !W64SurfaceStill(gSurfProcess, Imp[i].Km, Imp[i].Moves)) {
            O->ImportMoved++;
        }
    }

    /* the target(s), read back whatever the job's status (what it wrote so far is the evidence): their lines
       dropped from the processors' caches (the GPU wrote memory), then read where they are, in the buffers, which
       stay until the comparison is done (B0 r161: copying 2 x 18 MB out first cost 0.3 s) */
    TargetBytes = H->TargetStride * H->TargetHeight;
    if (A1 != NULL && A1->Target2Buffer != H->TargetBuffer && Cpu[A1->Target2Buffer] != NULL) {
        w64csf_cache_sync(&G->If, Cpu[A1->Target2Buffer], TargetBytes);
        Target2 = Cpu[A1->Target2Buffer];
    }
    if (Cpu[H->TargetBuffer] != NULL) {
        if (InPlace && Direct && !O->Clears && gJobBox[3] > gJobBox[1] && gJobBox[3] <= H->TargetHeight) {
            /* (in place the GPU wrote the box only: its rows) */
            w64csf_cache_sync(&G->If, Cpu[H->TargetBuffer] + (SIZE_T)gJobBox[1] * H->TargetStride,
                              (ULONG)(gJobBox[3] - gJobBox[1]) * H->TargetStride);
        } else {
            w64csf_cache_sync(&G->If, Cpu[H->TargetBuffer], TargetBytes);
        }
        Target = Cpu[H->TargetBuffer];
        if (!Direct) {
            w64rj_stats(H, Target, &Res);
        }
        if (!Loop) {
            RPL_TRACE("RPLC", ((ULONG64)Res.TargetCrc << 32) | Res.Expected, ((ULONG64)Res.Clear << 32) | Res.Other);
        }
    } else {
        RPL_FAIL(RPLX_MEMORY, TargetBytes);
    }
    Res.Stage = W64RJ_S_DONE;
    O->ReadUs = (ULONG)(Us() - T1);

Done:
    for (i = 0; i < NK; i++) {
        /* the other targets go back to their slots, a generation on when the job carried the frame's writes */
        const W64RJ_RECORD *Kr = KRec[i];
        /* (a surface not read, or one that moved under the GPU, gave a draw into it something else: not the
           frame's content either; a job with a target missing may have drawn from that one into this) */
        BOOLEAN Good = !Failed && Res.Stage == W64RJ_S_DONE && (KValid[i] || !(Kr->D & W64RJ_K_NEEDS)) &&
                       G->Bo[Kr->Buffer].Bytes >= Kr->Bytes && KMissing == 0 && O->SurfRead >= O->SurfWanted &&
                       O->ImportMoved == 0;

        if (KValid[i] && !Failed && G->Bo[Kr->Buffer].Bytes >= Kr->Bytes &&
            (T1 == 0 || !(Kr->D & W64RJ_K_WRITES))) {
            gOff[KSlot[i]].Gen = (LONG)Kr->C;   /* (not written: never submitted, or only read: as it was) */
        } else if (Good && (Kr->D & W64RJ_K_WRITES)) {
            gOff[KSlot[i]].Gen = (LONG)((Kr->C + 1) & 0x7FFFFFFF);
            gOffStat.Advanced++;
            gOffStat.Started += !(Kr->D & W64RJ_K_NEEDS);
        } else {
            gOff[KSlot[i]].Gen = -1;
            gOffStat.Lost++;
        }
        gOff[KSlot[i]].Bytes = Kr->Bytes;
        KTmp = G->Bo[Kr->Buffer];
        G->Bo[Kr->Buffer] = G->Off[KSlot[i]];
        G->Off[KSlot[i]] = KTmp;
    }
    gOffStat.JobsMissing += KMissing != 0;
    if (Swapped) {
        /* the target goes back to its slot; what it holds is that flip's picture when the whole frame was drawn */
        if (!Failed && Res.Stage == W64RJ_S_DONE && (H->Flags & W64RJ_F_WHOLE) != 0 && KMissing == 0) {
            gTgtHow[Slot] = (TgtValid ? 1u : 0) | (O->SurfWanted != 0 ? 4u : 0);
            gTgtFrame[Slot] = O->Frame;
            gTgtPic[Slot].Cpu = (const UCHAR *)G->Bo[H->TargetBuffer].Cpu;
            gTgtPic[Slot].Width = H->TargetWidth;
            gTgtPic[Slot].Height = H->TargetHeight;
            gTgtPic[Slot].Stride = H->TargetStride;
            RtlCopyMemory(gTgtPic[Slot].Box, gJobBox, sizeof(gJobBox));
            gTgt[Slot].Alloc = SlotAlloc;
            InterlockedExchange(&gTgt[Slot].Flips, HeldFlips + 1);
        }
        TgtTmp = G->Bo[H->TargetBuffer];
        G->Bo[H->TargetBuffer] = G->Tgt[Slot];
        G->Tgt[Slot] = TgtTmp;
    }
    /* the imports go with each job (the pins with the cycle); the rest after the comparison */
    for (i = 0; i < NImp; i++) {
        if (!Imp[i].Kept) {
            (VOID)w64csf_bo_free(&G->If, G->Vm, Imp[i].GpuVa);
        }
    }
    if (Pinned) {
        PinRelease();
    }
    Tp = Us();
    if (Direct) {
        /* the direct path: the target is the frame's picture, or the rasterizer's stays; nothing is compared */
        /* (a kept other target that was not there: the picture is not the frame's) */
        BOOLEAN Ok = !Failed && Res.Stage == W64RJ_S_DONE && Target != NULL && (H->Flags & W64RJ_F_WHOLE) != 0 &&
                     KMissing == 0;

        gDir.Target = Target;
        gDir.Width = H->TargetWidth;
        gDir.Height = H->TargetHeight;
        gDir.Stride = H->TargetStride;
        if (Ok) {
            w64rj_range_add(&gDir.ReadyMs, (ULONG)((Us() - gDir.SentUs) / 1000));
        } else if (Failed || Res.Stage != W64RJ_S_DONE) {
            gDir.Failed++;
        } else {
            gDir.NotWhole++;
        }
        InterlockedExchange(&gDir.State, Ok ? DIR_READY : DIR_NOT);
        KeSetEvent(&gDir.Lock, 0, FALSE);
        KeSetEvent(&gDir.Done, 0, FALSE);
        Res.Pass = 0;
    } else {
    Res.Pass = Target != NULL ? w64rj_passed(H, &Res) : 0;
    if (A1 != NULL && Target != NULL && (Target2 != NULL || A1->Target2Buffer == H->TargetBuffer)) {
        Verdict = RplA1(H, A1, Target, Target2 != NULL ? Target2 : Target, &Res, &Files, Loop, O);
        Res.Pass = Res.Pass ? Verdict : 0;
        Res.Reserved[0] = Verdict;
        Res.Reserved[1] = (ULONG)gRefState;
    } else if (A1 != NULL) {
        Res.Pass = 0;
    }
    }
    O->CmpUs = (ULONG)(Us() - Tp);
    O->Stage = Res.Stage;
    O->Status = Res.Status;
    O->JobStatus = Res.JobStatus;
    O->Fault = Res.Fault;
    O->FaultAddress = Res.FaultAddress;
    O->Pass = Res.Pass;
    O->SetupUs = Res.SetupUs;
    O->GpuUs = Res.Microseconds;
    O->CompareUs = T1 != 0 ? (ULONG)(Us() - T1) : 0;
    if (!Loop) {
        if (Target != NULL && (A1 == NULL || (gUmdConfig & W64UMD_CFG_REPLAY_FILES)) &&
            NT_SUCCESS(RplWrite(KindName(H->Kind), L"bgra", Target, TargetBytes))) {
            Files |= 1;
        }
        if (NT_SUCCESS(RplWrite(KindName(H->Kind), L"res", &Res, sizeof(Res)))) {
            Files |= 2;
        }
        if (NT_SUCCESS(RplWrite(KindName(H->Kind), L"job", Job, Bytes))) {
            Files |= 4;
        }
        RPL_TRACE("RPLP", ((ULONG64)Res.Pass << 32) | Res.Sentinels, ((ULONG64)(ULONG)Res.Stage << 32) | Files);
        RPL_TRACE("RPLT", ((ULONG64)Res.SetupUs << 32) | Res.GpuJobsBefore,
                  ((ULONG64)After.Restarts << 32) | After.HeapGrows);
    }
    /* cut 1: a complete, verified replay on the panel, once (while its frame's flip is still what it shows) */
    if (Target != NULL && Keep && !Failed && !Direct && (gUmdConfig & W64UMD_CFG_REPLAY_SHOW)) {
        RplShow(H, Target, &Res, O, Verdict, Rd.Marked);
    }
    /* the targets were read in place: the buffers go only now, with the run, or (KEEP) after a failure */
    if (!Keep || Failed) {
        GpuClose(G);
    }
}

static VOID W64ReplayThread(PVOID Context)
{
    RPL_OUT O;

    UNREFERENCED_PARAMETER(Context);
    RplRun(gRplBuf, gRplTotal, FALSE, &O);
    ExFreePoolWithTag(gRplBuf, W64_RPL_TAG);
    gRplBuf = NULL;
    if (gCycleInit == 2) {
        ExAcquireFastMutex(&gCycleLock);
        (VOID)CycleReset(TRUE);                         /* the reference and the surfaces: not needed any more */
        ExReleaseFastMutex(&gCycleLock);
    }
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
    C = (W64UMD_CHUNK *)ExAllocatePool2 (POOL_FLAG_NON_PAGED, Size, W64_RPL_TAG);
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
        Buf = (UCHAR *)ExAllocatePool2 (POOL_FLAG_NON_PAGED, C->Total, W64_RPL_TAG);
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

/* ---------------------------------------------------------------------------------------------------------------- */
/* step B0: the loop                                                                                                */

typedef struct _RPL_LOOPJOB {
    UCHAR  *Job;
    ULONG   Bytes;
    ULONG64 Us;                         /* its escape */
} RPL_LOOPJOB;

static VOID SayRange(RPL_TEXT *T, const CHAR *What, const W64RJ_RANGE *R)
{
    Say(T, "  %-34s n %5u  min %8u  avg %8u  max %8u\r\n", What, R->N, R->N != 0 ? R->Min : 0, w64rj_range_avg(R),
        R->Max);
}

/* C:\Data\Woa64Replay-B0.txt from the statistics (the loop's thread) */
static VOID LoopSummary(VOID)
{
    static const CHAR *const Stops[] = { "running", "stopped: a job faulted", "stopped: a job timed out",
                                         "stopped: a job could not be run", "stopped: switched off" };
    const W64RJ_LOOP *L = &gLoop;
    RPL_TEXT T;
    ULONG i;

    T.Size = 0x4000;
    T.At = 0;
    T.Buf = (CHAR *)ExAllocatePool2 (POOL_FLAG_PAGED, T.Size, W64_RPL_TAG);
    if (T.Buf == NULL) {
        return;
    }
    T.Buf[0] = 0;
    Say(&T, "Woa64Replay B0: every %u frames of dwm; %s\r\n", L->Every, Stops[L->Stopped <= 4 ? L->Stopped : 0]);
    Say(&T, "jobs %u, replays run %u, dropped %u (busy, or their frame not marked), last frame %u\r\n", L->Jobs,
        L->Replays, L->Busy, L->LastFrame);
    Say(&T, "verdicts: 2 (all within 1) %u, 1 (at most 1/1000 off) %u, 0 %u; without a reference %u\r\n",
        L->Verdict[2], L->Verdict[1], L->Verdict[0], L->NoReference);
    Say(&T, "pixels over all replays: compared %llu, different %llu, tainted %llu; worst replay: %u different "
        "(frame %u)\r\n", L->Compared, L->Different, L->Tainted, L->WorstDifferent, L->WorstFrame);
    Say(&T, "surface records %u, filled from the surface %u (mapped in place %u, not mappable %u, moved under the GPU "
        "%u)\r\n", L->SurfacesWanted, L->SurfacesRead, L->Imported, L->ImportFailed, L->ImportMoved);
    Say(&T, "surfaces at the marks: locked from the UMD's address %u, not lockable %u (first status %08x), no address "
        "sent %u\r\n", L->Pinned, L->PinFailed, (ULONG)L->PinStatus, L->PinNoAddress);
    Say(&T, "kept address space: %u replays; drawn once (nothing stood in): %u; one-pass replays without a verdict "
        "(a surface not read): %u\r\n", L->Kept, L->OnePass, L->Unverified);
    Say(&T, "surfaces of other processes over the cycle (%s): the same at mark, present and scanout %u, changed after "
        "the present %u, changed before it %u, not every point taken %u, no surface %u; not the marked frame's %u\r\n",
        (gUmdConfig & W64UMD_CFG_REPLAY_SNAP) ? "SNAP: drawn from a copy made at the mark" : "drawn from the live pages",
        L->SurfClass[RPL_SC_STABLE], L->SurfClass[RPL_SC_LATE], L->SurfClass[RPL_SC_EARLY],
        L->SurfClass[RPL_SC_UNKNOWN], L->SurfClass[RPL_SC_NONE], L->NotJudged);
    Say(&T, "  what the GPU read: the mark's content %u, the scanout's %u, neither %u, changing under it %u, unknown %u"
        "\r\n", L->SrcClass[RPL_SRC_MARK], L->SrcClass[RPL_SRC_SCAN], L->SrcClass[RPL_SRC_OTHER],
        L->SrcClass[RPL_SRC_MOVING], L->SrcClass[RPL_SRC_UNKNOWN]);
    Say(&T, "  verdicts 2/1/0 by change: same %u/%u/%u, after the present %u/%u/%u, before it %u/%u/%u, unknown "
        "%u/%u/%u, none %u/%u/%u\r\n",
        L->ClassVerdict[1][2], L->ClassVerdict[1][1], L->ClassVerdict[1][0], L->ClassVerdict[2][2],
        L->ClassVerdict[2][1], L->ClassVerdict[2][0], L->ClassVerdict[3][2], L->ClassVerdict[3][1],
        L->ClassVerdict[3][0], L->ClassVerdict[4][2], L->ClassVerdict[4][1], L->ClassVerdict[4][0],
        L->ClassVerdict[0][2], L->ClassVerdict[0][1], L->ClassVerdict[0][0]);
    Say(&T, "  verdicts 2/1/0 by what the GPU read: the mark's %u/%u/%u, the scanout's %u/%u/%u, neither %u/%u/%u, "
        "changing %u/%u/%u, unknown %u/%u/%u\r\n",
        L->SrcVerdict[1][2], L->SrcVerdict[1][1], L->SrcVerdict[1][0], L->SrcVerdict[2][2], L->SrcVerdict[2][1],
        L->SrcVerdict[2][0], L->SrcVerdict[3][2], L->SrcVerdict[3][1], L->SrcVerdict[3][0], L->SrcVerdict[4][2],
        L->SrcVerdict[4][1], L->SrcVerdict[4][0], L->SrcVerdict[5][2], L->SrcVerdict[5][1], L->SrcVerdict[5][0]);
    Say(&T, "fair verdicts (no surface, or the same throughout and read as at the mark): 2 %u, 1 %u, 0 %u; left out "
        "%u; pins let go by the time bound %u\r\n", L->Fair[2], L->Fair[1], L->Fair[0], L->Unfair, L->PinsTimedOut);
    if (gUmdConfig & W64UMD_CFG_REPLAY_SHOW) {
        Say(&T, "on the panel (cut 1): shown %u (read back as written %u), late (the panel changed) %u, panel off %u, "
            "size %u, worker timeout %u, no adapter %u; not tried: no own reference %u, verdict 0 %u, not every pixel "
            "compared %u, a surface not read or moved %u, its flip not on the panel %u\r\n", L->ShowOutcome[1],
            L->ShowMatched, L->ShowOutcome[2], L->ShowOutcome[3], L->ShowOutcome[4], L->ShowOutcome[5],
            L->ShowOutcome[6], L->ShowRefused[1], L->ShowRefused[2], L->ShowRefused[3], L->ShowRefused[4],
            L->ShowRefused[5]);
        Say(&T, "  later flips checked against the reference %u, the same picture (shown) %u\r\n", L->ShowChecked,
            L->ShowSame);
    }
    if (STEPB_ON()) {
        static const CHAR *const Buckets[SB_HIST] = { "<8", "<16", "<33", "<50", "<100", ">=100" };
        const W64RJ_RANGE *R;

        Say(&T, "surface mappings kept across jobs: used again %u, made %u\r\n", gKeepMapHits, gKeepMapMisses);
        Say(&T, "copies into the target done on the base: %u; not done: source not a known flip buffer %u, its copy "
            "not its last flip's in time %u, bad rectangle %u; us a job avg %u max %u\r\n", gCopyDone, gCopyNoSlot,
            gCopyStale, gCopyBad, w64rj_range_avg(&gCopyUs), gCopyUs.Max);
        Say(&T, "targets kept between a flip buffer's frames: drawn over as they were %u, filled from the "
            "rasterizer's copy first %u; put on the panel by their flip buffer %u\r\n", gTgtKept, gTgtSeeded, gSlotShown);
        Say(&T, "  not kept: no buffer or one made anew %u, another allocation %u, flips not the picture's %u (kept/held: "
            "%d/%d %d/%d %d/%d %d/%d), given up %u\r\n", gTgtWhy[0], gTgtWhy[1], gTgtWhy[2], gTgtFlipsSeen[0],
            gTgtFlipsSeen[1], gTgtFlipsSeen[2], gTgtFlipsSeen[3], gTgtFlipsSeen[4], gTgtFlipsSeen[5], gTgtFlipsSeen[6],
            gTgtFlipsSeen[7], gTgtWhy[3]);
        Say(&T, "  checked frames' different pixels: inside the job's box %u, outside %u; the worst frame's at "
            "%u,%u..%u,%u, its box %u,%u..%u,%u\r\n", gChkIn, gChkOut, gChkWorstBox[0], gChkWorstBox[1],
            gChkWorstBox[2], gChkWorstBox[3], gChkWorstBox[4], gChkWorstBox[5], gChkWorstBox[6], gChkWorstBox[7]);
        Say(&T, "  copies not in the job (jobs): no room %u, no base %u, after a draw (in it all the same) %u, an update %u, no source noted "
            "%u, source handle not known %u, subresource %u, rectangle %u\r\n", gCopyWhyNot[0], gCopyWhyNot[1],
            gCopyWhyNot[2], gCopyWhyNot[3], gCopyWhyNot[4], gCopyWhyNot[5], gCopyWhyNot[6], gCopyWhyNot[7]);
        Say(&T, "whole frames (every draw into the target in the job, nothing standing in): %u of %u jobs\r\n",
            gWholeJobs[1], gWholeJobs[0] + gWholeJobs[1]);
        Say(&T, "  not whole: draws left out %u, a texture stood in %u, a buffer unknown %u, events not listed %u, a "
            "copy into the target %u (a discard of it, not counted: %u), a draw into the target not drawn %u (by reason",
            gNotWhole[0], gNotWhole[1], gNotWhole[2], gNotWhole[3], gNotWhole[5], gNotWhole[6], gNotWhole[4]);
        for (i = 0; i < 16; i++) {
            if (gNotWholeWhy[i] != 0) {
                Say(&T, " %u: %u", i, gNotWholeWhy[i]);
            }
        }
        Say(&T, ")\r\n");
        Say(&T, "  other targets kept between jobs: records %u (reading their earlier content %u: there %u, another "
            "generation %u, buffer made anew %u; no slot %u), started by a job %u, a generation on %u, lost %u, "
            "put out for room %u; jobs with them %u, of them not the frame's picture %u; first generations apart "
            "(ours/the job's): %d/%d %d/%d %d/%d %d/%d; the jobs' own counts %u, reading %u, writing %u\r\n", gOffStat.Records, gOffStat.Needs, gOffStat.Valid,
            gOffStat.GenOff, gOffStat.Fresh, gOffStat.NoSlot, gOffStat.Started, gOffStat.Advanced, gOffStat.Lost,
            gOffStat.Evicted, gOffStat.Jobs, gOffStat.JobsMissing, gOffStat.GenSeen[0], gOffStat.GenSeen[1],
            gOffStat.GenSeen[2], gOffStat.GenSeen[3], gOffStat.GenSeen[4], gOffStat.GenSeen[5], gOffStat.GenSeen[6],
            gOffStat.GenSeen[7], gOffStat.Sent, gOffStat.SentNeeds, gOffStat.SentWrites);
        Say(&T, "  checked frames off, by how the picture came about (+1 target drawn over as it was, +4 surfaces "
            "read): 0: %u 1: %u 4: %u 5: %u; the first (frame in/out how):", gChkOffHow[0], gChkOffHow[1],
            gChkOffHow[4], gChkOffHow[5]);
        for (i = 0; i < gChkOffN; i++) {
            Say(&T, " %u %u/%u %u", gChkOff[i].Frame, gChkOff[i].In, gChkOff[i].Out, gChkOff[i].How);
        }
        Say(&T, "\r\n");
        Say(&T, "  a texture stood in, why (jobs): snap missing %u, own texture unknown %u, other target not "
            "initialised %u, other target dead or its format %u, surface format %u, surface not read %u, no surface "
            "slot %u, its shape or format %u, other target no room %u, S full %u, other target's draw fell out %u, "
            "its own target %u; snapshots dropped max %u sum %u, shadows refused max %u\r\n", gPatternWhy[0],
            gPatternWhy[1], gPatternWhy[2], gPatternWhy[3], gPatternWhy[4], gPatternWhy[5], gPatternWhy[6],
            gPatternWhy[7], gPatternWhy[8], gPatternWhy[9], gPatternWhy[10], gPatternWhy[11], gSnapsDroppedMax,
            gSnapsDroppedSum, gShadowsRefusedMax);
        if (DIRECT_ON()) {
            Say(&T, "direct: jobs %u; the Mali's picture on the panel %u, not the whole frame %u, failed %u, not ready "
                "in %u ms %u, other %u; scanout wait us min/avg/max %u/%u/%u; escape to ready ms %u/%u/%u\r\n",
                gDir.Armed, gDir.Shown, gDir.NotWhole, gDir.Failed, DIR_WAIT_MS, gDir.TimedOut, gDir.Other,
                gDir.WaitUs.N ? gDir.WaitUs.Min : 0, w64rj_range_avg(&gDir.WaitUs), gDir.WaitUs.Max,
                gDir.ReadyMs.N ? gDir.ReadyMs.Min : 0, w64rj_range_avg(&gDir.ReadyMs), gDir.ReadyMs.Max);
            Say(&T, "  target sent with the mark %u, known %u, the flip was of another buffer %u\r\n", gEarlySent,
                gEarlyKnown, gEarlyWrong);
            Say(&T, "  shown frames checked against the rasterizer's (every 4th, every 8th row): %u, more than 1/1000 "
                "off %u; pixels looked at %I64u, different %I64u; worst %u (frame %u); check us avg %u\r\n",
                gDir.Checked, gDir.CheckedOff, gDir.CheckedPixels, gDir.CheckedDifferent, gDir.CheckedWorst,
                gDir.CheckedWorstFrame, w64rj_range_avg(&gDir.CheckUs));
        }
        Say(&T, "step B (stage 1%s): dwm flips %u; by the Mali on the panel %u, by the rasterizer %u\r\n",
            (gUmdConfig & W64UMD_CFG_STEPB_MARK) ? ", marked green" : "", gSb.Flips, gSb.Shown,
            gSb.Flips - gSb.Shown);
        Say(&T, "  the rasterizer's frames by reason: not replayed (no job, busy, not marked) %u, no base",
            gSb.Flips - gSb.Jobs);
        for (i = 1; i < RPL_SB_WHYS; i++) {
            Say(&T, "%s %s %u", i == 1 ? ":" : ",", gSbWhyName[i], gSb.NoBase[i]);
        }
        Say(&T, "; bound %u (of them cleared first %u): not run %u, failed %u, no reference %u, verdict 0 %u, "
            "verdict 1 %u, verdict 2 %u; of verdict 2: refused %u, late (the panel changed) %u, other %u\r\n",
            gSb.NoBase[RPL_SB_BOUND], gSb.Clears, gSb.NotRun, gSb.Failed, gSb.NoVerdict, gSb.Verdict[0],
            gSb.Verdict[1], gSb.Verdict[2], gSb.Refused, gSb.Late, gSb.OtherShow);
        Say(&T, "  copies of flip buffers %u, next copies (held) %u, busy %u, no slot %u, no memory %u; holds %u, "
            "none %u\r\n", gSb.Copies, gSb.NextCopies, gSb.CopyBusy, gSb.CopyNoSlot, gSb.CopyNoMemory, gSb.Holds,
            gSb.HoldNone);
        R = &gSb.CopyUs;
        Say(&T, "  copy us min/avg/max %u/%u/%u", R->N ? R->Min : 0, R->N ? (ULONG)(R->Sum / R->N) : 0, R->Max);
        R = &gSb.WaitUs;
        Say(&T, "; base wait us %u/%u/%u", R->N ? R->Min : 0, R->N ? (ULONG)(R->Sum / R->N) : 0, R->Max);
        R = &gSb.BindUs;
        Say(&T, "; base bind us %u/%u/%u\r\n", R->N ? R->Min : 0, R->N ? (ULONG)(R->Sum / R->N) : 0, R->Max);
        R = &gSb.JobMs;
        Say(&T, "  job ms (escape to its end) min/avg/max %u/%u/%u, by ms:", R->N ? R->Min : 0,
            R->N ? (ULONG)(R->Sum / R->N) : 0, R->Max);
        for (i = 0; i < SB_HIST; i++) {
            Say(&T, " %s %u", Buckets[i], gSb.JobHist[i]);
        }
        R = &gSb.ShownMs;
        Say(&T, "\r\n  shown frames, present to panel ms min/avg/max %u/%u/%u, by ms:", R->N ? R->Min : 0,
            R->N ? (ULONG)(R->Sum / R->N) : 0, R->Max);
        for (i = 0; i < SB_HIST; i++) {
            Say(&T, " %s %u", Buckets[i], gSb.Hist[i]);
        }
        Say(&T, "\r\n");
    }
    Say(&T, "no job (the UMD's reasons, w64umd_esc.h):");
    for (i = 0; i < W64RJ_WHYS; i++) {
        if (L->Refused[i] != 0) {
            Say(&T, " why %u: %u", i, L->Refused[i]);
        }
    }
    Say(&T, "\r\ntimes (us; ms where said):\r\n");
    SayRange(&T, "UMD capture on the present path", &L->CaptureUs);
    SayRange(&T, "UMD build (compile thread)", &L->BuildUs);
    SayRange(&T, "UMD job escape (previous job)", &L->SendUs);
    SayRange(&T, "buffers made, filled, relocated", &L->SetupUs);
    SayRange(&T, "  of it: space, buffers, heap", &L->AllocUs);
    SayRange(&T, "    of that: interface and space", &L->OpenUs);
    SayRange(&T, "    of that: surfaces mapped in place", &L->ImportUs);
    SayRange(&T, "      of those: their caches cleaned", &L->ImportCleanUs);
    SayRange(&T, "    of that: buffers made or found", &L->BuffersUs);
    SayRange(&T, "    of that: heap made or reset", &L->HeapUs);
    SayRange(&T, "  of it: wait for surface copies", &L->WaitUs);
    SayRange(&T, "  of it: load, relocate, clean", &L->LoadUs);
    SayRange(&T, "    of that: records and relocations", &L->LoadedUs);
    SayRange(&T, "    data copied (KiB)", &L->CopiedKb);
    SayRange(&T, "    data left as it was (KiB)", &L->SameKb);
    SayRange(&T, "    filled (KiB)", &L->FilledKb);
    SayRange(&T, "    caches cleaned (KiB)", &L->CleanKb);
    SayRange(&T, "GPU", &L->GpuUs);
    SayRange(&T, "read back and compared", &L->CompareUs);
    SayRange(&T, "  of it: invalidate, read back", &L->ReadUs);
    SayRange(&T, "  of it: compare (and files)", &L->CmpUs);
    SayRange(&T, "reference copied after mark (ms)", &L->RefMs);
    SayRange(&T, "surface copied after mark (ms)", &L->SurfMs);
    SayRange(&T, "one surface's CRC at the mark", &L->CrcUs);
    if (gUmdConfig & W64UMD_CFG_REPLAY_SHOW) {
        SayRange(&T, "cut 1: target written to the panel", &L->ShowWriteUs);
        SayRange(&T, "cut 1: panel read back (CRC)", &L->ShowReadUs);
        SayRange(&T, "cut 1: a later flip checked", &L->ShowSameUs);
    }
    if (L->Stopped != 0) {
        Say(&T, "stop: frame %u, stage %d, status %08x, job status %08x, fault %08x at %llx\r\n", L->StopFrame,
            (LONG)L->StopStage, (ULONG)L->StopStatus, (ULONG)L->StopJobStatus, L->StopFault, L->StopFaultAddress);
    }
    (VOID)RplWrite(L"B0", L"txt", T.Buf, (ULONG)T.At);
    ExFreePoolWithTag(T.Buf, W64_RPL_TAG);
}

static VOID W64LoopThread(PVOID Context)
{
    RPL_LOOPJOB *J = (RPL_LOOPJOB *)Context;
    RPL_OUT O;
    ULONG Stop, i;

    BOOLEAN Unverified;

    RplRun(J->Job, J->Bytes, TRUE, &O);
    if (O.StepB) {
        ULONG Ms = (ULONG)((Us() - J->Us) / 1000);

        gSb.Jobs++;
        gSb.Clears += O.Clears;
        gSb.NoBase[O.SbWhy < RPL_SB_WHYS ? O.SbWhy : RPL_SB_WRONG]++;
        if (O.SbWhy == RPL_SB_BOUND) {
            w64rj_range_add(&gSb.WaitUs, O.SbWaitUs);
            w64rj_range_add(&gSb.BindUs, O.SbCopyUs);
            if (O.Stage < W64RJ_S_SUBMITTED) {
                gSb.NotRun++;
            } else if (O.Stage != W64RJ_S_DONE || O.JobStatus != 0 || O.Fault != 0) {
                gSb.Failed++;
            } else if (!O.Compared || !O.HaveRef) {
                gSb.NoVerdict++;
            } else {
                gSb.Verdict[O.Verdict < 3 ? O.Verdict : 0]++;
            }
            w64rj_range_add(&gSb.JobMs, Ms);
            gSb.JobHist[SbBucket(Ms)]++;
            if (O.Show == W64_SHOW_SHOWN) {
                gSb.Shown++;
            } else if (O.Show == W64_SHOW_LATE) {
                gSb.Late++;
            } else if (O.Show >= RPL_SHOW_REFUSED) {
                gSb.Refused++;
            } else if (O.Show != 0) {
                gSb.OtherShow++;
            }
        }
    }
    /* a one-pass replay whose surface was not read (or moved under the GPU): its pattern is not excluded by a second
       pass, so it says nothing -- counted apart, no verdict */
    Unverified = O.Passes == 1 && (O.SurfRead < O.SurfWanted || O.ImportMoved != 0);
    gLoop.Unverified += Unverified && O.Compared;
    /* (step B: a job without its base was not run: counted above, the loop goes on) */
    Stop = O.StepB && O.SbWhy != RPL_SB_BOUND ? 0 :
           w64rj_loop_replay(&gLoop, O.Frame, O.Stage, O.Status, O.JobStatus, O.Fault, O.FaultAddress,
                             O.Compared && !Unverified ? &O.All : NULL, O.HaveRef);
    gLoop.Kept += O.Kept;
    /* the surfaces over the cycle, and the verdict by them (a verdict counted above only) */
    if (!O.Judged) {
        gLoop.NotJudged++;
    } else {
        gLoop.SurfClass[O.SurfClass < RPL_SCS ? O.SurfClass : RPL_SC_UNKNOWN]++;
        gLoop.SrcClass[O.SrcClass < RPL_SRCS ? O.SrcClass : RPL_SRC_UNKNOWN]++;
        if (Stop == 0 && O.Compared && !Unverified && O.Verdict < 3) {
            gLoop.ClassVerdict[O.SurfClass < RPL_SCS ? O.SurfClass : RPL_SC_UNKNOWN][O.Verdict]++;
            gLoop.SrcVerdict[O.SrcClass < RPL_SRCS ? O.SrcClass : RPL_SRC_UNKNOWN][O.Verdict]++;
            if (O.Fair) {
                gLoop.Fair[O.Verdict]++;
            } else {
                gLoop.Unfair++;
            }
        }
    }
    for (i = 0; i < gSurfN; i++) {
        if (gSurf[i].CrcHave & (1L << RPL_CRC_MARK)) {
            w64rj_range_add(&gLoop.CrcUs, gSurf[i].CrcCost[RPL_CRC_MARK]);
        }
    }
    gLoop.PinsTimedOut = (ULONG)gPinTimedOut;
    gLoop.OnePass += O.Passes == 1;
    gLoop.Imported += O.Imported;
    gLoop.ImportFailed += O.ImportFailed;
    gLoop.ImportMoved += O.ImportMoved;
    if (O.Show >= RPL_SHOW_REFUSED && O.Show - RPL_SHOW_REFUSED < RPL_SHOW_WHYS) {
        gLoop.ShowRefused[O.Show - RPL_SHOW_REFUSED]++;
    } else if (O.Show != 0 && O.Show < ARRAYSIZE(gLoop.ShowOutcome)) {
        gLoop.ShowOutcome[O.Show]++;
        gLoop.ShowMatched += O.ShowMatch;
        gLoop.ShowChecked += O.ShowChecked;
        gLoop.ShowSame += O.ShowSame;
        if (O.ShowChecked) {
            w64rj_range_add(&gLoop.ShowSameUs, O.ShowSameUs);
        }
        if (O.Show == W64_SHOW_SHOWN) {
            w64rj_range_add(&gLoop.ShowWriteUs, O.ShowWriteUs);
            w64rj_range_add(&gLoop.ShowReadUs, O.ShowReadUs);
        }
    }
    if (O.Stage >= W64RJ_S_RELOCATED || O.Stage <= -W64RJ_S_SUBMITTED) {
        w64rj_range_add(&gLoop.SetupUs, O.SetupUs);
        w64rj_range_add(&gLoop.AllocUs, O.AllocUs);
        w64rj_range_add(&gLoop.WaitUs, O.WaitUs);
        w64rj_range_add(&gLoop.LoadUs, O.LoadUs);
        w64rj_range_add(&gLoop.OpenUs, O.OpenUs);
        w64rj_range_add(&gLoop.ImportUs, O.ImportUs);
        w64rj_range_add(&gLoop.ImportCleanUs, O.ImportCleanUs);
        w64rj_range_add(&gLoop.BuffersUs, O.BuffersUs);
        w64rj_range_add(&gLoop.HeapUs, O.HeapUs);
        w64rj_range_add(&gLoop.LoadedUs, O.LoadedUs);
        w64rj_range_add(&gLoop.CopiedKb, O.CopiedBytes >> 10);
        w64rj_range_add(&gLoop.SameKb, O.SameBytes >> 10);
        w64rj_range_add(&gLoop.FilledKb, O.FilledBytes >> 10);
        w64rj_range_add(&gLoop.CleanKb, O.CleanBytes >> 10);
    }
    if (O.Stage >= W64RJ_S_SUBMITTED) {
        w64rj_range_add(&gLoop.GpuUs, O.GpuUs);
        w64rj_range_add(&gLoop.CompareUs, O.CompareUs);
        w64rj_range_add(&gLoop.ReadUs, O.ReadUs);
        w64rj_range_add(&gLoop.CmpUs, O.CmpUs);
    }
    if (O.HaveRef) {
        w64rj_range_add(&gLoop.RefMs, O.RefMs);
    }
    gLoop.SurfacesWanted += O.SurfWanted;
    gLoop.SurfacesRead += O.SurfRead;
    ExAcquireFastMutex(&gCycleLock);                    /* (a mark only tries it: it says busy meanwhile) */
    if (!gSurfCopying) {
        for (i = 0; i < gSurfN; i++) {
            if (NT_SUCCESS(gSurf[i].Status) && gSurf[i].Data != NULL) {
                w64rj_range_add(&gLoop.SurfMs, gSurf[i].Ms);
            }
        }
    }
    (VOID)CycleReset(TRUE);
    ExReleaseFastMutex(&gCycleLock);
    if (Stop != 0) {
        GpuClose(&gKeep);                               /* (KEEP: nothing kept after the loop) */
        InterlockedExchange(&gLoopStop, (LONG)Stop);
        LOOP_TRACE("RPLZ", ((ULONG64)Stop << 32) | gLoop.Replays, ((ULONG64)(ULONG)O.JobStatus << 32) | O.Fault);
        LoopSummary();
    } else if (DIRECT_ON() ? (++gDir.Runs == 5 || gDir.Runs % 20 == 0) :
                             (gLoop.Replays == 1 || gLoop.Replays % 10 == 0)) {
        if (gLoop.Replays % 10 == 0) {
            LOOP_TRACE("RPLL", ((ULONG64)gLoop.Replays << 32) | gLoop.Verdict[2],
                       ((ULONG64)(gLoop.Verdict[1] + gLoop.Verdict[0]) << 32) | gLoop.WorstDifferent);
        }
        LoopSummary();
    }
    ExFreePoolWithTag(J->Job, W64_RPL_TAG);
    ExFreePoolWithTag(J, W64_RPL_TAG);
    InterlockedExchange(&gLoopBusy, 0);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* escape W64UMD_ESC_JOB (PASSIVE_LEVEL, dwm's thread): the job is copied from dwm here, run on a thread of its own */
NTSTATUS W64ReplayJob(const DXGKARG_ESCAPE *p, ULONG Size, BOOLEAN User, ULONG64 Name)
{
    W64UMD_JOB J;
    RPL_LOOPJOB *Lj = NULL;
    UCHAR *Buf = NULL;
    OBJECT_ATTRIBUTES Oa;
    HANDLE Thread;
    LONG Answer;
    NTSTATUS Status;

    if (Size != sizeof(J) || Name != W64_DWM_NAME) {
        return STATUS_INVALID_PARAMETER;
    }
    __try {
        if (User) {
            ProbeForWrite(p->pPrivateDriverData, Size, sizeof(UCHAR));
        }
        RtlCopyMemory(&J, p->pPrivateDriverData, sizeof(J));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return STATUS_INVALID_PARAMETER;
    }
    if (J.Size != sizeof(J)) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!CycleInit() || !ExTryToAcquireFastMutex(&gCycleLock)) {
        Answer = W64UMD_JOB_BUSY;                       /* (the loop's thread is ending its job) */
        goto Reply;
    }
    if (!(gUmdConfig & W64UMD_CFG_REPLAY_LOOP) || (gUmdConfig & W64UMD_CFG_NO_REPLAY)) {
        if (gLoop.Stopped == 0) {
            gLoop.Stopped = W64RJ_STOP_OFF;
        }
        Answer = W64UMD_JOB_STOPPED;
    } else if (gLoopStop != 0) {
        Answer = W64UMD_JOB_STOPPED;
    } else if (J.Bytes == 0) {
        w64rj_loop_refused(&gLoop, J.Why);
        if (gLoopBusy == 0 && gRefFrame == J.Frame) {
            (VOID)CycleReset(FALSE);                    /* its mark is done with */
        }
        Answer = W64UMD_JOB_ACCEPTED;
    } else if (J.Bytes < sizeof(W64RJ_HEADER) || J.Bytes > W64UMD_REPLAY_LIMIT || J.Data == 0) {
        Answer = W64UMD_JOB_REFUSED;
    } else {
        gLoop.Jobs++;
        gLoop.Every = W64UMD_CFG_REPLAY_EVERY(gUmdConfig);
        w64rj_range_add(&gLoop.CaptureUs, J.CaptureUs);
        w64rj_range_add(&gLoop.BuildUs, J.BuildUs);
        if (J.SendUs != 0) {
            w64rj_range_add(&gLoop.SendUs, J.SendUs);
        }
        if (InterlockedCompareExchange(&gLoopBusy, 1, 0) != 0) {
            gLoop.Busy++;
            Answer = W64UMD_JOB_BUSY;
        } else if (gRefState == REF_NONE || gRefFrame != J.Frame) {
            gLoop.Busy++;                               /* its frame was not marked (a job ran then): dropped */
            InterlockedExchange(&gLoopBusy, 0);
            Answer = W64UMD_JOB_BUSY;
        } else {
            Answer = W64UMD_JOB_ACCEPTED;
            if (DIRECT_ON()) {
                /* (from the frame's present, before its flip: the scanout of that flip waits for this job) */
                gDir.Frame = J.Frame;
                gDir.SentUs = Us();
                gDir.Armed++;
                KeClearEvent(&gDir.Done);
                InterlockedExchange(&gDir.State, DIR_FLYING);
            }
            Buf = (UCHAR *)ExAllocatePool2 (POOL_FLAG_PAGED, J.Bytes, W64_RPL_TAG);
            Lj = (RPL_LOOPJOB *)ExAllocatePool2 (POOL_FLAG_NON_PAGED, sizeof(*Lj), W64_RPL_TAG);
            Status = Buf != NULL && Lj != NULL ? STATUS_SUCCESS : STATUS_NO_MEMORY;
            if (NT_SUCCESS(Status)) {
                __try {
                    ProbeForRead((PVOID)(ULONG_PTR)J.Data, J.Bytes, sizeof(UCHAR));
                    RtlCopyMemory(Buf, (const VOID *)(ULONG_PTR)J.Data, J.Bytes);
                } __except (EXCEPTION_EXECUTE_HANDLER) {
                    Status = STATUS_INVALID_PARAMETER;
                    Answer = W64UMD_JOB_REFUSED;
                }
            }
            if (NT_SUCCESS(Status)) {
                Lj->Job = Buf;
                Lj->Bytes = J.Bytes;
                Lj->Us = Us();
                InitializeObjectAttributes(&Oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
                Status = PsCreateSystemThread(&Thread, THREAD_ALL_ACCESS, &Oa, NULL, NULL, W64LoopThread, Lj);
                if (NT_SUCCESS(Status)) {
                    ZwClose(Thread);
                    if (InterlockedCompareExchange(&gLoopStarted, 1, 0) == 0) {
                        LOOP_TRACE("RPLO", ((ULONG64)gLoop.Every << 32) | J.Frame, 0);
                    }
                } else {
                    RPL_FAIL(RPLX_THREAD, Status);
                    Answer = W64UMD_JOB_BUSY;
                }
            } else if (Answer == W64UMD_JOB_ACCEPTED) {
                Answer = W64UMD_JOB_BUSY;               /* no memory now: dropped */
            }
            if (!NT_SUCCESS(Status)) {
                if (Buf != NULL) {
                    ExFreePoolWithTag(Buf, W64_RPL_TAG);
                }
                if (Lj != NULL) {
                    ExFreePoolWithTag(Lj, W64_RPL_TAG);
                }
                (VOID)CycleReset(FALSE);
                InterlockedExchange(&gLoopBusy, 0);
                if (DIRECT_ON()) {
                    InterlockedExchange(&gDir.State, DIR_NOT);  /* (no job runs for it) */
                    KeSetEvent(&gDir.Done, 0, FALSE);
                }
            }
        }
    }
    ExReleaseFastMutex(&gCycleLock);
Reply:
    J.Answer = Answer;
    __try {
        RtlCopyMemory(p->pPrivateDriverData, &J, sizeof(J));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return STATUS_INVALID_PARAMETER;
    }
    return STATUS_SUCCESS;
}

/*
 * Woa64Wddm.c: the full WDDM miniport mode of Woa64Display (service value Parameters\FullWddm = 1).
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * No GPU and no user-mode driver: everything dxgkrnl needs so that CPU-side presents reach the panel.
 *
 * - Memory: segment 1 is an aperture (DMA and paging buffers, and surfaces wrapping system memory: GDI's
 *   EXISTINGSYSMEM and cross-adapter surfaces); its "page table" is an array of PFNs filled by the paging
 *   MAP/UNMAP_APERTURE_SEGMENT operations. Segment 2 is CPU-visible "video memory": a physically contiguous carve-out
 *   allocated at AddDevice (128 MiB, halved on failure down to 32 MiB). Primary, shadow, staging and the other GDI
 *   surfaces live there, so the CPU reaches any of them at CarveVa + segment address.
 * - Scheduling: one node, one engine. Present/BuildPagingBuffer write our own packets into the DMA buffer; Patch
 *   fills in segment addresses; SubmitCommand (DISPATCH_LEVEL) only queues; a system thread executes the packets on
 *   the CPU, then reports DMA_COMPLETED in submission order (DxgkCbSynchronizeExecution -> DxgkCbNotifyInterrupt ->
 *   DxgkCbQueueDpc; our DpcRoutine calls DxgkCbNotifyDpc).
 * - Display: FlipOnVSyncMmIo. SetVidPnSourceAddress (any IRQL up to DIRQL) only records the new primary; the worker
 *   copies the whole primary to the framebuffer (CopyRect/ScaleRect of Woa64Display.c) and then marks it displayed.
 *   A 60 Hz high-resolution timer, running while dxgkrnl enables CRTC_VSYNC, reports the displayed address. Blts
 *   into the displayed primary are copied to the framebuffer rectangle by rectangle.
 *
 * Nothing in this file is pageable: SubmitCommand, PreemptCommand, SetVidPnSourceAddress, the timer, the DPC and the
 * notify routine run at DISPATCH_LEVEL or above. Lock order: ExecMutex (worker, reset) before QueueLock; FakeIsrLock
 * is taken alone. Nothing allocates at raised IRQL.
 *
 * Trace tags (TRACE_FEW = first 4 calls of the site, TRACE_ONCE = first call):
 *
 *   Registration / start (Woa64Display.c and here)
 *   FWDM  FullWddm, WddmCaps read in DriverEntry           FINI  DxgkInitialize status, interface version
 *   FFBK  status of the display-only fallback              FIFS  DXGKRNL_INTERFACE Size, Version<<32 | our sizeof
 *   FCRV  carve-out physical address, size                 FCRX  no carve-out (status, size tried last)
 *   FSTA  RequiredDmaQueueEntry, ring size                 FSYN  SynchronizeExecution self-test: status, ran
 *   FTMR  vsync timer object                               FWRK  worker thread creation status
 *   FSTX  full start failure: status, line                 FSTP  full stop: submitted, completed fence
 *
 *   QueryAdapterInfo
 *   QAIW  first query of each type: Type, Status<<32 | OutputDataSize
 *   QCAP  DRIVERCAPS: WDDMVersion, OutputDataSize<<32 | sizeof(DXGK_DRIVERCAPS)
 *   QSG3  QUERYSEGMENT3: descriptor pointer, NbSegment<<32 | PagingBufferSegmentId
 *   QSG4  QUERYSEGMENT4: descriptor pointer, NbSegment<<32 | SegmentDescriptorStride as given
 *
 *   Device / allocation / context DDIs
 *   CDEV  CreateDevice: flags, process name (8 chars)       DDEV  DestroyDevice: device, 0
 *   GSAD  GetStandardAllocationDriverData: Format<<32 | StdType<<16 | GdiType<<8 | pass, W<<48 | H<<32 | Pitch
 *   GSAT  first time a StdType/GdiType pair is described: StdType<<8 | GdiType, Status
 *   CALC  CreateAllocation: NumAllocations | StdType<<8 | GdiType<<16 | Flags<<32, Size<<8 | segment set
 *   CALX  CreateAllocation failure: status, line
 *   DALC  DestroyAllocation: NumAllocations, flags          DSAL  DescribeAllocation: W<<32 | H, Format
 *   OALC  OpenAllocation: NumAllocations, flags<<32 | status
 *   CLAL  CloseAllocation: NumAllocations, 0
 *   CCTX  CreateContext: flags | node<<32, process name    DCTX  DestroyContext: context, 0
 *   GNMD  GetNodeMetadata: NodeOrdinalAndAdapterIndex, 0
 *
 *   Scheduling DDIs
 *   BPBF  BuildPagingBuffer: Operation, Status<<32 | DmaSize
 *   BPOP  first time each paging operation is seen: Operation, details
 *   BPMX  aperture map/unmap refused: line, offset<<32 | pages
 *   PGWO  paging buffer: DmaBufferWriteOffset disagrees with our own cursor: WriteOffset, cursor
 *   PRES  Present: Flags | SubRectCnt<<32, MultipassOffset<<32 | DmaSize
 *   PRFL  Present flip: pDmaBuffer, DmaSize                 PRSX  Present refused: status, line
 *   PBAS  Patch: DMA buffer base differs from what Present recorded: recorded, given
 *   PTCH  Patch: Start<<32 | End, AllocationListSize<<32 | SubmissionFenceId
 *   SUBM  SubmitCommand: fence | flags<<32, Start<<32 | End
 *   SUBX  SubmitCommand: submission not executable (bad private data or range): fence, line
 *   PREE  PreemptCommand: PreemptionFenceId, node           QCFN  QueryCurrentFence: fence returned, 0
 *   RSTO  ResetFromTimeout: submitted, completed            RSTR  RestartFromTimeout
 *   QDEG  QueryDependentEngineGroup: node, engine           QENS  QueryEngineStatus: node, engine
 *   RSEN  ResetEngine: node, LastAbortedFenceId             CDBG  CollectDbgInfo: Reason, BufferSize
 *   ESCP  Escape: size, flags                               REND  Render (refused): CommandLength, DmaSize
 *   RNKM  RenderKm (refused)                                NACP  NotifyAcpiEvent: type, event
 *   CINT  ControlInterrupt: type, enable                    GSCN  GetScanLine: target, scanline
 *   SVSA  SetVidPnSourceAddress: flags<<32 | segment, address
 *   CMVF  CommitVidPn primary: W<<32 | H, Pitch<<32 | StdType  SPAL  SetPalette (refused)
 *
 *   Worker / interrupts
 *   WSYX  SynchronizeExecution did not run our routine: status, ran (once; the fallback follows)
 *   WFBK  first notification through the raised-IRQL fallback: interrupt type, 0
 *   WPKX  malformed packet: reason, line                    WUNR  packet with an unresolved segment address
 *   WBLT  first blt executed: dst segment<<32 | rect count, dst address
 *   WFIL  first colour fill executed: colour, rect count    WSTR  stretched blt (copied unscaled): src w, dst w
 *   WFLP  first full-primary scanout copies: segment<<32 | gen, address
 *   WSKP  scanout skipped (surface does not cover the desktop or not in segment 2): seg, W<<32 | H
 *   WMAP  segment range not mappable: segment, address
 *   APOF  aperture address given as an offset, not base + offset: address, 0
 *   TOFS  first TRANSFER with a non-zero TransferOffset: offset, size
 *   CNT1  every ~10 s when changed: Blt<<32 | Fill, Flip<<32 | Submit
 *   CNT2  Complete<<32 | Vsync, LastCompleted<<32 | LastSubmitted
 *   CNT3  Sva<<32 | PagingPackets, Preempt<<32 | Reset
 */

#include "Woa64Display.h"

NTKERNELAPI PCHAR PsGetProcessImageFileName(_In_ PEPROCESS Process);

#define W64_SEG_APERTURE        1u
#define W64_SEG_MEMORY          2u
#define W64_SEGSET_APERTURE     (1u << (W64_SEG_APERTURE - 1))
#define W64_SEGSET_MEMORY       (1u << (W64_SEG_MEMORY - 1))
#define W64_APERTURE_BASE       0xC0000000ULL           /* GPU logical base of the aperture: any constant */
#define W64_APERTURE_CPU        0xFFFFFFFE00000000ULL   /* never used, but a CPU-visible aperture needs one */
#define W64_APERTURE_SIZE       (128u << 20)
#define W64_CARVE_MAX           (128u << 20)
#define W64_CARVE_MIN           (32u << 20)
#define W64_DMA_SIZE            (64u << 10)
#define W64_PAGING_SIZE         PAGE_SIZE
#define W64_LIST_SIZE           256u                    /* allocation and patch-location list entries */
#define W64_RING                1024u
#define W64_VSYNC_PERIOD        166667LL                /* 100 ns units: 60 Hz */
#define W64_MAX_DIM             16384u                  /* MaxTextureWidthShift/HeightShift = 3 */
#define W64_DUMP_PERIOD         (10LL * 10000000LL)

#define W64_MAGIC_ALLOC         TAG4('W', '6', 'A', 'L')
#define W64_MAGIC_ALLOCINFO     TAG4('W', '6', 'A', 'I')
#define W64_MAGIC_RESINFO       TAG4('W', '6', 'R', 'I')
#define W64_MAGIC_RESOURCE      TAG4('W', '6', 'R', 'S')
#define W64_MAGIC_DEVICE        TAG4('W', '6', 'D', 'V')
#define W64_MAGIC_OPENALLOC     TAG4('W', '6', 'O', 'A')
#define W64_MAGIC_CONTEXT       TAG4('W', '6', 'C', 'X')
#define W64_MAGIC_PRIV          TAG4('W', '6', 'P', 'V')
#define W64_MAGIC_PACKET        TAG4('W', '6', 'P', 'K')
#define W64_DEAD                TAG4('d', 'e', 'a', 'd')

/* packet operations */
#define W64_OP_BLT              1u
#define W64_OP_FILL             2u
#define W64_OP_PAGE_FILL        3u
#define W64_OP_PAGE_TRANSFER    4u

/* ---------------------------------------------------------------------------------------------------------------- */

typedef struct _W64_SURF {
    ULONG   Width;
    ULONG   Height;
    ULONG   Pitch;
    ULONG   Bpp;
    ULONG64 Size;                   /* bytes the allocation spans, page-rounded */
} W64_SURF;

/* the private data GetStandardAllocationDriverData hands to CreateAllocation, one per allocation */
typedef struct _W64_ALLOC_INFO {
    ULONG           Magic;
    ULONG           StdType;        /* D3DKMDT_STANDARDALLOCATION_TYPE */
    ULONG           GdiType;        /* D3DKMDT_GDISURFACETYPE for GDISURFACE, else 0 */
    ULONG           SegmentSet;
    D3DDDIFORMAT    Format;
    ULONG           VidPnSourceId;
    D3DDDI_RATIONAL Refresh;
    W64_SURF        Surf;
} W64_ALLOC_INFO;

/* the resource private data: nothing to say, but it must not be empty */
typedef struct _W64_RES_INFO {
    ULONG   Magic;
    ULONG   Reserved;
} W64_RES_INFO;

typedef struct _W64_ALLOC {         /* DXGK_ALLOCATIONINFO.hAllocation */
    ULONG           Magic;
    ULONG           Reserved;
    W64_ALLOC_INFO  Info;
} W64_ALLOC;

typedef struct _W64_RESOURCE {      /* DXGKARG_CREATEALLOCATION.hResource */
    ULONG   Magic;
    ULONG   Reserved;
} W64_RESOURCE;

typedef struct _W64_DEVICE {
    ULONG           Magic;
    ULONG           Flags;
    PWOA64_DISPLAY  Dev;
    HANDLE          hRtDevice;
} W64_DEVICE;

typedef struct _W64_OPENALLOC {     /* DXGK_OPENALLOCATIONINFO.hDeviceSpecificAllocation */
    ULONG           Magic;
    D3DKMT_HANDLE   hKmAllocation;
    W64_ALLOC      *Alloc;
} W64_OPENALLOC;

typedef struct _W64_CONTEXT {
    ULONG           Magic;
    ULONG           Flags;
    ULONG           Node;
    ULONG           Reserved;
    W64_DEVICE     *Device;
    PWOA64_DISPLAY  Dev;
} W64_CONTEXT;

/*
 * DMA buffer private data (the same size for every context and for paging buffers). SubmitCommand only gets the
 * DMA buffer's segment address, so the CPU address is recorded here when the buffer is written.
 */
typedef struct _W64_DMA_PRIV {
    ULONG   Magic;
    ULONG   Size;                   /* bytes of the DMA buffer from Base */
    ULONG   Cursor;                 /* bytes written so far */
    ULONG   Paging;
    PUCHAR  Base;                   /* CPU address of the DMA buffer's first byte */
} W64_DMA_PRIV;

typedef struct _W64_PKT_HDR {
    ULONG   Magic;
    ULONG   Op;
    ULONG   Size;                   /* bytes, header included, a multiple of 8 */
    ULONG   Reserved;
} W64_PKT_HDR;

/* Present: a blt or a colour fill; segment addresses are filled in by Patch (or by Present when already known) */
typedef struct _W64_PKT_PRESENT {
    W64_PKT_HDR Hdr;
    ULONG       SrcIdx;             /* allocation list indices */
    ULONG       DstIdx;
    ULONG       SrcSeg;             /* 0 = address not known yet */
    ULONG       DstSeg;
    LONGLONG    SrcAddr;
    LONGLONG    DstAddr;
    W64_SURF    Src;
    W64_SURF    Dst;
    RECT        SrcRect;
    RECT        DstRect;
    ULONG       Color;
    ULONG       PresentFlags;
    ULONG       NumRects;
    ULONG       Reserved;
    RECT        Rects[1];           /* destination space */
} W64_PKT_PRESENT;

#define W64_PKT_PRESENT_SIZE(n) ((ULONG)((FIELD_OFFSET(W64_PKT_PRESENT, Rects) + (n) * sizeof(RECT) + 7) & ~7u))

/* BuildPagingBuffer FILL / TRANSFER */
typedef struct _W64_PKT_PAGING {
    W64_PKT_HDR Hdr;
    ULONG       SrcSeg;             /* 0 = Src is an MDL */
    ULONG       DstSeg;             /* 0 = Dst is an MDL */
    ULONG64     Src;                /* segment address or PMDL */
    ULONG64     Dst;
    ULONG64     Size;
    ULONG       TransferOffset;     /* applies to segment locations only */
    ULONG       MdlOffset;          /* pages, applies to the MDL location only */
    ULONG       Pattern;
    ULONG       Reserved;
} W64_PKT_PAGING;

typedef struct _W64_SUBMISSION {
    PUCHAR  Base;                   /* NULL: nothing to execute, only complete the fence */
    ULONG   Start;
    ULONG   End;
    UINT    Fence;
    ULONG   Flags;
} W64_SUBMISSION;

typedef struct _W64_SCANOUT {
    ULONG       Seg;
    ULONG       Gen;
    LONGLONG    Addr;
    ULONG       Flags;              /* DXGK_SETVIDPNSOURCEADDRESS_FLAGS */
    ULONG       Valid;              /* Surf comes from one of our allocations */
    W64_SURF    Surf;
} W64_SCANOUT;

typedef struct _W64_COUNTERS {
    volatile LONG Blt;
    volatile LONG Fill;
    volatile LONG Flip;             /* Present calls with Flags.Flip */
    volatile LONG Sva;              /* SetVidPnSourceAddress calls */
    volatile LONG Submit;
    volatile LONG Complete;
    volatile LONG Vsync;
    volatile LONG Paging;           /* paging packets written */
    volatile LONG Preempt;
    volatile LONG Reset;
} W64_COUNTERS;

struct _W64_FULL {
    PWOA64_DISPLAY      Dev;
    volatile LONG       Started;

    /* segment 2 */
    PUCHAR              CarveVa;
    PHYSICAL_ADDRESS    CarvePhys;
    SIZE_T              CarveSize;

    /* segment 1: PFN of each aperture page, 0 = unmapped */
    PPFN_NUMBER         ApPfn;
    ULONG               ApPages;

    /* submissions: a ring under QueueLock */
    KSPIN_LOCK          QueueLock;
    W64_SUBMISSION      Ring[W64_RING];
    ULONG               Head;
    ULONG               Count;
    BOOLEAN             PreemptPending;
    DXGKARG_PREEMPTCOMMAND Preempt;
    volatile LONG       LastSubmitted;
    volatile LONG       LastCompleted;

    /* worker */
    FAST_MUTEX          ExecMutex;      /* held while one submission executes and completes */
    KEVENT              WorkEvent;
    PKTHREAD            Worker;
    volatile LONG       StopWorker;
    KDPC                WakeDpc;        /* SetVidPnSourceAddress may run at DIRQL: wake the worker from a DPC */

    /* scanout: Pending is written by SetVidPnSourceAddress under the ScanSeq sequence count, read by the worker */
    volatile LONG       ScanSeq;
    W64_SCANOUT         Pending;
    W64_SCANOUT         Cur;            /* worker only: what the framebuffer shows */
    volatile LONGLONG   Displayed;      /* segment address the vsync reports */
    volatile LONG       Repaint;

    /* vsync */
    PEX_TIMER           Timer;
    volatile LONG       VsyncOn;

    /* interrupt emulation when DxgkCbSynchronizeExecution cannot run our routine */
    KSPIN_LOCK          FakeIsrLock;

    PUCHAR              Scratch;        /* worker only: a submission's packets, copied out of the DMA buffer */
    W64_SURF            Committed;      /* the primary of the last CommitVidPn */
    W64_COUNTERS        Cnt;
    LONG                Dumped[10];
};

typedef struct _W64_NOTIFY {
    W64_FULL                         *Full;
    DXGKARGCB_NOTIFY_INTERRUPT_DATA  *Data;
    volatile BOOLEAN                  Ran;
} W64_NOTIFY;

typedef struct _W64_MAP {
    PUCHAR  Va;                     /* CPU address of the requested range */
    PMDL    Mdl;                    /* aperture mapping to undo, else NULL */
    PVOID   MapBase;
} W64_MAP;

/*
 * Counters for tooling, kept live (no HVC needed): magic "W64WDDM1", then Blt, Fill, Flip, Sva, Submit, Complete,
 * Vsync, LastCompleted<<32 | LastSubmitted, carve-out size, last notify fallback count.
 */
static volatile ULONG64 gWddmDiag[11] = { 0x314D444457343657ULL, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
static volatile LONG    gQaiSeen;
static volatile LONG    gGsatSeen[5];
static volatile LONG    gBpopSeen;

static DXGKDDI_NOTIFY_ACPI_EVENT                W64NotifyAcpiEvent;
static DXGKDDI_CREATEDEVICE                     W64CreateDevice;
static DXGKDDI_DESTROYDEVICE                    W64DestroyDevice;
static DXGKDDI_CREATEALLOCATION                 W64CreateAllocation;
static DXGKDDI_DESTROYALLOCATION                W64DestroyAllocation;
static DXGKDDI_DESCRIBEALLOCATION               W64DescribeAllocation;
static DXGKDDI_GETSTANDARDALLOCATIONDRIVERDATA  W64GetStandardAllocationDriverData;
static DXGKDDI_OPENALLOCATIONINFO               W64OpenAllocation;
static DXGKDDI_CLOSEALLOCATION                  W64CloseAllocation;
static DXGKDDI_CREATECONTEXT                    W64CreateContext;
static DXGKDDI_DESTROYCONTEXT                   W64DestroyContext;
static DXGKDDI_GETNODEMETADATA                  W64GetNodeMetadata;
static DXGKDDI_BUILDPAGINGBUFFER                W64BuildPagingBuffer;
static DXGKDDI_PRESENT                          W64Present;
static DXGKDDI_PATCH                            W64Patch;
static DXGKDDI_SUBMITCOMMAND                    W64SubmitCommand;
static DXGKDDI_PREEMPTCOMMAND                   W64PreemptCommand;
static DXGKDDI_QUERYCURRENTFENCE                W64QueryCurrentFence;
static DXGKDDI_RESETFROMTIMEOUT                 W64ResetFromTimeout;
static DXGKDDI_RESTARTFROMTIMEOUT               W64RestartFromTimeout;
static DXGKDDI_COLLECTDBGINFO                   W64CollectDbgInfo;
static DXGKDDI_QUERYDEPENDENTENGINEGROUP        W64QueryDependentEngineGroup;
static DXGKDDI_QUERYENGINESTATUS                W64QueryEngineStatus;
static DXGKDDI_RESETENGINE                      W64ResetEngine;
static DXGKDDI_ESCAPE                           W64Escape;
static DXGKDDI_RENDER                           W64Render;
static DXGKDDI_RENDER                           W64RenderKm;
static DXGKDDI_CONTROLINTERRUPT                 W64ControlInterrupt;
static DXGKDDI_GETSCANLINE                      W64GetScanLine;
static DXGKDDI_SETVIDPNSOURCEADDRESS            W64SetVidPnSourceAddress;
static DXGKDDI_SETPALETTE                       W64SetPalette;

static KSYNCHRONIZE_ROUTINE                     W64NotifySync;
static KSYNCHRONIZE_ROUTINE                     W64SelfTestSync;
static KSTART_ROUTINE                           W64Worker;
static KDEFERRED_ROUTINE                        W64WakeDpc;
static EXT_CALLBACK                             W64VsyncTimer;

/* ---------------------------------------------------------------------------------------------------------------- */

static ULONG64 ProcessName8(VOID)
{
    const CHAR *Name = PsGetProcessImageFileName(PsGetCurrentProcess());
    ULONG64 Value = 0;
    ULONG i;

    if (Name == NULL) {
        return 0;
    }
    for (i = 0; i < 8 && Name[i] != 0; i++) {
        Value |= (ULONG64)(UCHAR)Name[i] << (8 * i);
    }
    return Value;
}

static ULONG FormatBpp(D3DDDIFORMAT Format)
{
    switch (Format) {
    case D3DDDIFMT_A8R8G8B8:
    case D3DDDIFMT_X8R8G8B8:
    case D3DDDIFMT_A8B8G8R8:
    case D3DDDIFMT_X8B8G8R8:
    case D3DDDIFMT_A2R10G10B10:
    case D3DDDIFMT_A2B10G10R10:
        return 4;
    case D3DDDIFMT_R5G6B5:
    case D3DDDIFMT_X1R5G5B5:
    case D3DDDIFMT_A1R5G5B5:
        return 2;
    case D3DDDIFMT_P8:
    case D3DDDIFMT_L8:
    case D3DDDIFMT_A8:
        return 1;
    default:
        return 0;
    }
}

/* the surface can be read or written as Height rows of Width 32-bit pixels within Size bytes */
static BOOLEAN SurfUsable(const W64_SURF *S)
{
    return S->Bpp == 4 && S->Width != 0 && S->Height != 0 && S->Width <= W64_MAX_DIM && S->Height <= W64_MAX_DIM &&
           S->Pitch >= S->Width * 4 &&
           (ULONG64)S->Pitch * (S->Height - 1) + (ULONG64)S->Width * 4 <= S->Size;
}

/* the surface holds the whole desktop, as the scanout copy (CopyRect/ScaleRect) reads it */
static BOOLEAN SurfCoversDesk(const PWOA64_DISPLAY Dev, const W64_SURF *S)
{
    return SurfUsable(S) && S->Width >= Dev->DeskWidth && S->Height >= Dev->DeskHeight &&
           S->Width >= Dev->Width && S->Height >= Dev->Height;
}

static W64_ALLOC *AllocFromHandle(HANDLE h)
{
    W64_ALLOC *A = (W64_ALLOC *)h;

    /* ours are pool pointers; a handle of dxgkrnl's own kind (a small number) must never be dereferenced */
    return ((ULONG_PTR)A >= (ULONG_PTR)MmSystemRangeStart && A->Magic == W64_MAGIC_ALLOC) ? A : NULL;
}

/* an allocation-list entry holds the per-device handle OpenAllocation returned; accept the allocation itself too */
static W64_ALLOC *AllocFromListEntry(HANDLE h)
{
    W64_OPENALLOC *O = (W64_OPENALLOC *)h;

    if ((ULONG_PTR)O < (ULONG_PTR)MmSystemRangeStart) {
        return NULL;
    }
    if (O->Magic == W64_MAGIC_OPENALLOC) {
        return AllocFromHandle(O->Alloc);
    }
    return AllocFromHandle(h);
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* interrupts without an interrupt line                                                                             */

static BOOLEAN W64NotifySync(PVOID Context)
{
    W64_NOTIFY *N = (W64_NOTIFY *)Context;
    PWOA64_DISPLAY Dev = N->Full->Dev;

    N->Ran = TRUE;
    Dev->Dxgk.DxgkCbNotifyInterrupt(Dev->Dxgk.DeviceHandle, N->Data);
    return Dev->Dxgk.DxgkCbQueueDpc(Dev->Dxgk.DeviceHandle);
}

static BOOLEAN W64SelfTestSync(PVOID Context)
{
    *(volatile BOOLEAN *)Context = TRUE;
    return TRUE;
}

/* report one interrupt to dxgkrnl as an ISR would; IRQL <= DISPATCH_LEVEL */
static VOID W64Notify(W64_FULL *F, DXGKARGCB_NOTIFY_INTERRUPT_DATA *Data)
{
    PWOA64_DISPLAY Dev = F->Dev;
    W64_NOTIFY N;
    BOOLEAN Ret = FALSE;
    NTSTATUS Status;
    KIRQL OldIrql, IsrIrql;

    N.Full = F;
    N.Data = Data;
    N.Ran = FALSE;
    TRACE_FEW("WNT0", Data->InterruptType, KeGetCurrentIrql());
    Status = Dev->Dxgk.DxgkCbSynchronizeExecution(Dev->Dxgk.DeviceHandle, W64NotifySync, &N, 0, &Ret);
    TRACE_FEW("WNT1", Status, N.Ran);
    if (N.Ran) {
        if (!NT_SUCCESS(Status)) {
            TRACE_ONCE("WSYX", Status, 1);
        }
        return;
    }
    TRACE_ONCE("WSYX", Status, 0);

    /*
     * FALLBACK, only when dxgkrnl could not run the routine (no interrupt resource on this adapter): emulate the
     * ISR ourselves. DxgkCbNotifyInterrupt wants DIRQL (HIGH_LEVEL is its approximation), and two of our callers
     * (worker, vsync timer) may race on different CPUs, so serialise them with a spin lock first.
     */
    KeAcquireSpinLock(&F->FakeIsrLock, &OldIrql);
    KeRaiseIrql(HIGH_LEVEL, &IsrIrql);
    (VOID)W64NotifySync(&N);
    KeLowerIrql(IsrIrql);
    KeReleaseSpinLock(&F->FakeIsrLock, OldIrql);
    TRACE_FEW("WNT2", Data->InterruptType, 0);
    if (InterlockedIncrement64((volatile LONG64 *)&gWddmDiag[10]) == 1) {
        TRACE("WFBK", Data->InterruptType, 0);
    }
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* CPU access to segment ranges                                                                                     */

/* the CPU address of [Addr, Addr + Size) in segment Seg (1 or 2); NULL if it is not entirely mapped */
static PUCHAR MapSeg(W64_FULL *F, ULONG Seg, LONGLONG Addr, ULONG64 Size, W64_MAP *M)
{
    ULONG64 Off, First, Pages, i;
    PMDL Mdl;
    PPFN_NUMBER Pfn;
    PVOID Va;

    M->Va = NULL;
    M->Mdl = NULL;
    M->MapBase = NULL;
    if (Size == 0 || Addr < 0) {
        return NULL;
    }
    if (Seg == W64_SEG_MEMORY) {
        if ((ULONG64)Addr > F->CarveSize || Size > F->CarveSize - (ULONG64)Addr) {
            TRACE_FEW("WMAP", Seg, Addr);
            return NULL;
        }
        M->Va = F->CarveVa + Addr;
        return M->Va;
    }
    if (Seg != W64_SEG_APERTURE || F->ApPfn == NULL) {
        TRACE_FEW("WMAP", Seg, Addr);
        return NULL;
    }

    /* aperture addresses are GPU logical: base + offset; accept a bare offset too, and say so */
    Off = (ULONG64)Addr;
    if (Off >= W64_APERTURE_BASE && Off - W64_APERTURE_BASE < W64_APERTURE_SIZE) {
        Off -= W64_APERTURE_BASE;
    } else if (Off < W64_APERTURE_SIZE) {
        TRACE_ONCE("APOF", Addr, 0);
    } else {
        TRACE_FEW("WMAP", Seg, Addr);
        return NULL;
    }
    if (Size > W64_APERTURE_SIZE - Off) {
        TRACE_FEW("WMAP", Seg, Addr);
        return NULL;
    }
    First = Off >> PAGE_SHIFT;
    Pages = ((Off & (PAGE_SIZE - 1)) + Size + PAGE_SIZE - 1) >> PAGE_SHIFT;
    for (i = 0; i < Pages; i++) {
        if (F->ApPfn[First + i] == 0) {
            TRACE_FEW("WMAP", Seg, Addr);
            return NULL;
        }
    }

    /* an MDL describing those pages, mapped for the duration of one packet */
    Mdl = (PMDL)ExAllocatePoolWithTag(NonPagedPoolNx, MmSizeOfMdl((PVOID)(ULONG_PTR)(Off & (PAGE_SIZE - 1)),
                                                                  (SIZE_T)Size), WOA64_TAG);
    if (Mdl == NULL) {
        return NULL;
    }
    MmInitializeMdl(Mdl, (PVOID)(ULONG_PTR)(Off & (PAGE_SIZE - 1)), (SIZE_T)Size);
    Pfn = MmGetMdlPfnArray(Mdl);
    for (i = 0; i < Pages; i++) {
        Pfn[i] = F->ApPfn[First + i];
    }
    Mdl->MdlFlags |= MDL_PAGES_LOCKED;
    Va = MmMapLockedPagesSpecifyCache(Mdl, KernelMode, MmCached, NULL, FALSE, HighPagePriority | MdlMappingNoExecute);
    if (Va == NULL) {
        ExFreePoolWithTag(Mdl, WOA64_TAG);
        TRACE_FEW("WMAP", Seg, Addr);
        return NULL;
    }
    M->Mdl = Mdl;
    M->MapBase = Va;
    M->Va = (PUCHAR)Va;             /* the mapping already starts at the MDL's byte offset */
    return M->Va;
}

static VOID UnmapSeg(W64_MAP *M)
{
    if (M->Mdl != NULL) {
        MmUnmapLockedPages(M->MapBase, M->Mdl);
        ExFreePoolWithTag(M->Mdl, WOA64_TAG);
        M->Mdl = NULL;
    }
    M->Va = NULL;
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* scanout                                                                                                          */

/* copy rectangles of the displayed primary (Va, desktop coordinates) to the framebuffer; worker only */
static VOID ScanoutRects(W64_FULL *F, const UCHAR *Va, const W64_SURF *S, const RECT *R, ULONG N)
{
    PWOA64_DISPLAY Dev = F->Dev;
    ULONG i;

    if (!Dev->Visible || Dev->Fb == NULL || !SurfCoversDesk(Dev, S)) {
        return;
    }
    if (Dev->Scaled && !Dev->BandsCleared) {
        /* what the firmware left above and below the picture */
        Woa64FbFill(Dev, 0xFF000000);
        Dev->BandsCleared = TRUE;
    }
    for (i = 0; i < N; i++) {
        Woa64FbCopyRect(Dev, Va, (LONG)S->Pitch, &R[i]);
    }
    KeMemoryBarrier();
}

/* the whole current primary to the framebuffer */
static VOID ScanoutFull(W64_FULL *F)
{
    PWOA64_DISPLAY Dev = F->Dev;
    W64_MAP M;
    RECT R;
    PUCHAR Va;

    if (!F->Cur.Valid || F->Cur.Seg != W64_SEG_MEMORY || !SurfCoversDesk(Dev, &F->Cur.Surf)) {
        TRACE_FEW("WSKP", F->Cur.Seg, ((ULONG64)F->Cur.Surf.Width << 32) | F->Cur.Surf.Height);
        return;
    }
    Va = MapSeg(F, F->Cur.Seg, F->Cur.Addr, F->Cur.Surf.Size, &M);
    if (Va == NULL) {
        return;
    }
    R.left = 0;
    R.top = 0;
    R.right = (LONG)Dev->DeskWidth;
    R.bottom = (LONG)Dev->DeskHeight;
    ScanoutRects(F, Va, &F->Cur.Surf, &R, 1);
    UnmapSeg(&M);
}

/* a new primary from SetVidPnSourceAddress, or a repaint request: copy it, then let the vsync report it */
static VOID ProcessScanout(W64_FULL *F)
{
    W64_SCANOUT P;
    LONG Seq;
    ULONG Tries;

    for (Tries = 0; Tries < 64; Tries++) {
        Seq = F->ScanSeq;
        KeMemoryBarrier();
        P = F->Pending;
        KeMemoryBarrier();
        if ((Seq & 1) == 0 && Seq == F->ScanSeq) {
            break;
        }
    }
    if (Tries == 64) {
        return;                     /* a writer is busy; it wakes us again when done */
    }
    if (P.Gen != F->Cur.Gen) {
        F->Cur = P;
        if (F->Cur.Seg != 0) {
            ScanoutFull(F);
            TRACE_FEW("WFLP", ((ULONG64)F->Cur.Seg << 32) | F->Cur.Gen, F->Cur.Addr);
        }
        InterlockedExchange64((volatile LONG64 *)&F->Displayed, F->Cur.Addr);
        InterlockedExchange(&F->Repaint, 0);
    } else if (InterlockedExchange(&F->Repaint, 0) != 0 && F->Cur.Seg != 0) {
        ScanoutFull(F);
    }
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* packet execution (worker)                                                                                        */

static VOID ExecPresent(W64_FULL *F, const W64_PKT_PRESENT *P)
{
    W64_MAP Ms, Md;
    PUCHAR Src = NULL, Dst;
    BOOLEAN Blt = (P->Hdr.Op == W64_OP_BLT), Scanout;
    LONGLONG Ox = 0, Oy = 0;
    ULONG i, n;
    RECT One;
    const RECT *Rects;

    if (P->DstSeg == 0 || (Blt && P->SrcSeg == 0)) {
        TRACE_FEW("WUNR", ((ULONG64)P->SrcSeg << 32) | P->DstSeg, P->Hdr.Op);
        return;
    }
    if (!SurfUsable(&P->Dst) || (Blt && !SurfUsable(&P->Src))) {
        TRACE_FEW("WPKX", 1, __LINE__);
        return;
    }
    Dst = MapSeg(F, P->DstSeg, P->DstAddr, P->Dst.Size, &Md);
    if (Dst == NULL) {
        return;
    }
    if (Blt) {
        Src = MapSeg(F, P->SrcSeg, P->SrcAddr, P->Src.Size, &Ms);
        if (Src == NULL) {
            UnmapSeg(&Md);
            return;
        }
        Ox = (LONGLONG)P->SrcRect.left - P->DstRect.left;
        Oy = (LONGLONG)P->SrcRect.top - P->DstRect.top;
        if ((LONGLONG)P->SrcRect.right - P->SrcRect.left != (LONGLONG)P->DstRect.right - P->DstRect.left ||
            (LONGLONG)P->SrcRect.bottom - P->SrcRect.top != (LONGLONG)P->DstRect.bottom - P->DstRect.top) {
            TRACE_ONCE("WSTR", (LONGLONG)P->SrcRect.right - P->SrcRect.left,
                       (LONGLONG)P->DstRect.right - P->DstRect.left);
        }
    }
    Scanout = (F->Cur.Valid && P->DstSeg == F->Cur.Seg && P->DstAddr == F->Cur.Addr);

    if (P->NumRects == 0) {
        One = P->DstRect;
        Rects = &One;
        n = 1;
    } else {
        Rects = P->Rects;
        n = P->NumRects;
    }
    for (i = 0; i < n; i++) {
        /* destination: inside the rectangle, the blt's DstRect and the surface */
        LONGLONG L = max((LONGLONG)Rects[i].left, max((LONGLONG)P->DstRect.left, 0));
        LONGLONG T = max((LONGLONG)Rects[i].top, max((LONGLONG)P->DstRect.top, 0));
        LONGLONG R = min((LONGLONG)Rects[i].right, min((LONGLONG)P->DstRect.right, (LONGLONG)P->Dst.Width));
        LONGLONG B = min((LONGLONG)Rects[i].bottom, min((LONGLONG)P->DstRect.bottom, (LONGLONG)P->Dst.Height));
        LONGLONG y;
        RECT Done;

        if (Blt) {
            /* and its source inside the source surface */
            L = max(L, -Ox);
            T = max(T, -Oy);
            R = min(R, (LONGLONG)P->Src.Width - Ox);
            B = min(B, (LONGLONG)P->Src.Height - Oy);
        }
        if (L >= R || T >= B) {
            continue;
        }
        if (Blt) {
            SIZE_T Bytes = (SIZE_T)(R - L) * 4;
            /* rows bottom-up when copying downwards within one surface */
            BOOLEAN Up = (Src == Dst && Oy < 0);
            for (y = 0; y < B - T; y++) {
                LONGLONG Row = Up ? (B - T - 1 - y) : y;
                RtlMoveMemory(Dst + (SIZE_T)(T + Row) * P->Dst.Pitch + (SIZE_T)L * 4,
                              Src + (SIZE_T)(T + Row + Oy) * P->Src.Pitch + (SIZE_T)(L + Ox) * 4, Bytes);
            }
        } else {
            for (y = T; y < B; y++) {
                ULONG *Row = (ULONG *)(Dst + (SIZE_T)y * P->Dst.Pitch) + L;
                LONGLONG x;
                for (x = 0; x < R - L; x++) {
                    Row[x] = P->Color;
                }
            }
        }
        if (Scanout) {
            Done.left = (LONG)L;
            Done.top = (LONG)T;
            Done.right = (LONG)R;
            Done.bottom = (LONG)B;
            ScanoutRects(F, Dst, &P->Dst, &Done, 1);
        }
    }
    if (Blt) {
        TRACE_ONCE("WBLT", ((ULONG64)P->DstSeg << 32) | n, P->DstAddr);
        UnmapSeg(&Ms);
    } else {
        TRACE_ONCE("WFIL", P->Color, n);
    }
    UnmapSeg(&Md);
}

/* one side of a paging operation: a segment range or an MDL */
static PUCHAR MapPagingSide(W64_FULL *F, ULONG Seg, ULONG64 Where, ULONG Offset, ULONG MdlOffset, ULONG64 Size,
                            W64_MAP *M, BOOLEAN *MdlMapped)
{
    PMDL Mdl;
    PUCHAR Va;

    *MdlMapped = FALSE;
    if (Seg != 0) {
        return MapSeg(F, Seg, (LONGLONG)(Where + Offset), Size, M);
    }
    M->Va = NULL;
    M->Mdl = NULL;
    M->MapBase = NULL;
    Mdl = (PMDL)(ULONG_PTR)Where;
    if (Mdl == NULL || (ULONG64)MdlOffset * PAGE_SIZE > MmGetMdlByteCount(Mdl) ||
        Size > MmGetMdlByteCount(Mdl) - (ULONG64)MdlOffset * PAGE_SIZE) {
        TRACE_FEW("WPKX", 2, __LINE__);
        return NULL;
    }
    /* unmap afterwards only what was not mapped before */
    *MdlMapped = (Mdl->MdlFlags & (MDL_MAPPED_TO_SYSTEM_VA | MDL_SOURCE_IS_NONPAGED_POOL)) == 0;
    Va = (PUCHAR)MmGetSystemAddressForMdlSafe(Mdl, HighPagePriority | MdlMappingNoExecute);
    if (Va == NULL) {
        *MdlMapped = FALSE;
        TRACE_FEW("WPKX", 3, __LINE__);
        return NULL;
    }
    M->MapBase = Va;
    M->Va = Va + (SIZE_T)MdlOffset * PAGE_SIZE;
    return M->Va;
}

static VOID UnmapPagingSide(ULONG Seg, ULONG64 Where, W64_MAP *M, BOOLEAN MdlMapped)
{
    if (Seg != 0) {
        UnmapSeg(M);
    } else if (MdlMapped && M->MapBase != NULL) {
        MmUnmapLockedPages(M->MapBase, (PMDL)(ULONG_PTR)Where);
    }
}

static VOID ExecPaging(W64_FULL *F, const W64_PKT_PAGING *P)
{
    W64_MAP Ms, Md;
    BOOLEAN SrcMapped = FALSE, DstMapped = FALSE;
    PUCHAR Src, Dst;

    if (P->Size == 0) {
        return;
    }
    if (P->Hdr.Op == W64_OP_PAGE_FILL) {
        ULONG64 i;
        TRACE_FEW("WP00", ((ULONG64)P->DstSeg << 32) | P->Pattern, P->Dst);
        TRACE_FEW("WP01", P->Size, F->CarveVa);
        Dst = MapSeg(F, P->DstSeg, (LONGLONG)P->Dst, P->Size, &Md);
        TRACE_FEW("WP02", Dst, 0);
        if (Dst == NULL) {
            return;
        }
        for (i = 0; i + 4 <= P->Size; i += 4) {
            *(ULONG *)(Dst + i) = P->Pattern;
        }
        for (; i < P->Size; i++) {
            Dst[i] = (UCHAR)(P->Pattern >> (8 * (i & 3)));
        }
        TRACE_FEW("WP03", i, 0);
        UnmapSeg(&Md);
        return;
    }

    Src = MapPagingSide(F, P->SrcSeg, P->Src, P->TransferOffset, P->MdlOffset, P->Size, &Ms, &SrcMapped);
    if (Src == NULL) {
        return;
    }
    Dst = MapPagingSide(F, P->DstSeg, P->Dst, P->TransferOffset, P->MdlOffset, P->Size, &Md, &DstMapped);
    if (Dst != NULL) {
        RtlCopyMemory(Dst, Src, (SIZE_T)P->Size);
        UnmapPagingSide(P->DstSeg, P->Dst, &Md, DstMapped);
    }
    UnmapPagingSide(P->SrcSeg, P->Src, &Ms, SrcMapped);
}

static VOID ExecSubmission(W64_FULL *F, const W64_SUBMISSION *S)
{
    PUCHAR P, End;

    if (S->Base == NULL || S->End <= S->Start) {
        return;
    }
    /*
     * (r122) Never execute from the DMA buffer itself: its mapping is slow to read (the 18 MiB fill, whose loop
     * read its size and pattern from the packet each round, took 4 s). The packets are copied out first.
     */
    if (S->End - S->Start > W64_DMA_SIZE) {
        TRACE_FEW("WPKX", S->End - S->Start, __LINE__);
        return;
    }
    RtlCopyMemory(F->Scratch, S->Base + S->Start, S->End - S->Start);
    P = F->Scratch;
    End = P + (S->End - S->Start);
    TRACE_FEW("WX00", S->Base + S->Start, KeGetCurrentIrql());
    while ((SIZE_T)(End - P) >= sizeof(W64_PKT_HDR)) {
        const W64_PKT_HDR *H = (const W64_PKT_HDR *)P;

        TRACE_FEW("WX01", H->Magic, ((ULONG64)H->Op << 32) | H->Size);

        if (H->Magic != W64_MAGIC_PACKET || H->Size < sizeof(W64_PKT_HDR) || H->Size > (SIZE_T)(End - P) ||
            (H->Size & 7) != 0) {
            TRACE_FEW("WPKX", H->Magic, __LINE__);
            return;
        }
        switch (H->Op) {
        case W64_OP_BLT:
        case W64_OP_FILL:
            if (H->Size < W64_PKT_PRESENT_SIZE(0) ||
                H->Size < W64_PKT_PRESENT_SIZE(((const W64_PKT_PRESENT *)H)->NumRects)) {
                TRACE_FEW("WPKX", H->Op, __LINE__);
                return;
            }
            ExecPresent(F, (const W64_PKT_PRESENT *)H);
            break;
        case W64_OP_PAGE_FILL:
        case W64_OP_PAGE_TRANSFER:
            if (H->Size < sizeof(W64_PKT_PAGING)) {
                TRACE_FEW("WPKX", H->Op, __LINE__);
                return;
            }
            ExecPaging(F, (const W64_PKT_PAGING *)H);
            break;
        default:
            TRACE_FEW("WPKX", H->Op, __LINE__);
            return;
        }
        P += H->Size;
    }
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* worker thread                                                                                                    */

static BOOLEAN Dequeue(W64_FULL *F, W64_SUBMISSION *S)
{
    KIRQL OldIrql;
    BOOLEAN Got = FALSE;

    KeAcquireSpinLock(&F->QueueLock, &OldIrql);
    if (F->Count != 0 && !F->PreemptPending) {
        *S = F->Ring[F->Head];
        F->Head = (F->Head + 1) % W64_RING;
        F->Count--;
        Got = TRUE;
    }
    KeReleaseSpinLock(&F->QueueLock, OldIrql);
    return Got;
}

static VOID Complete(W64_FULL *F, UINT Fence)
{
    DXGKARGCB_NOTIFY_INTERRUPT_DATA Data;

    RtlZeroMemory(&Data, sizeof(Data));
    Data.InterruptType = DXGK_INTERRUPT_DMA_COMPLETED;
    Data.DmaCompleted.SubmissionFenceId = Fence;
    Data.DmaCompleted.NodeOrdinal = 0;
    Data.DmaCompleted.EngineOrdinal = 0;
    W64Notify(F, &Data);
    InterlockedExchange(&F->LastCompleted, (LONG)Fence);
    InterlockedIncrement(&F->Cnt.Complete);
}

/* a pending preemption: drop what has not started (VidSch resubmits it) and report; ExecMutex held */
static VOID HandlePreempt(W64_FULL *F)
{
    DXGKARGCB_NOTIFY_INTERRUPT_DATA Data;
    DXGKARG_PREEMPTCOMMAND Req;
    KIRQL OldIrql;
    BOOLEAN Have = FALSE;

    RtlZeroMemory(&Req, sizeof(Req));
    KeAcquireSpinLock(&F->QueueLock, &OldIrql);
    if (F->PreemptPending) {
        Req = F->Preempt;
        F->PreemptPending = FALSE;
        F->Count = 0;
        F->Head = 0;
        Have = TRUE;
    }
    KeReleaseSpinLock(&F->QueueLock, OldIrql);
    if (!Have) {
        return;
    }
    RtlZeroMemory(&Data, sizeof(Data));
    Data.InterruptType = DXGK_INTERRUPT_DMA_PREEMPTED;
    Data.DmaPreempted.PreemptionFenceId = Req.PreemptionFenceId;
    Data.DmaPreempted.LastCompletedFenceId = (UINT)F->LastCompleted;
    Data.DmaPreempted.NodeOrdinal = Req.NodeOrdinal;
    Data.DmaPreempted.EngineOrdinal = Req.EngineOrdinal;
    W64Notify(F, &Data);
}

static VOID DumpCounters(W64_FULL *F)
{
    W64_COUNTERS *C = &F->Cnt;
    LONG Now[10];
    ULONG i;
    BOOLEAN Changed = FALSE;

    Now[0] = C->Blt;
    Now[1] = C->Fill;
    Now[2] = C->Flip;
    Now[3] = C->Sva;
    Now[4] = C->Submit;
    Now[5] = C->Complete;
    Now[6] = C->Vsync;
    Now[7] = C->Paging;
    Now[8] = C->Preempt;
    Now[9] = C->Reset;
    for (i = 0; i < 10; i++) {
        if (Now[i] != F->Dumped[i]) {
            Changed = TRUE;
        }
        F->Dumped[i] = Now[i];
    }
    for (i = 0; i < 7; i++) {
        gWddmDiag[1 + i] = (ULONG)Now[i];
    }
    gWddmDiag[8] = ((ULONG64)(ULONG)F->LastCompleted << 32) | (ULONG)F->LastSubmitted;
    if (!Changed) {
        return;
    }
    TRACE("CNT1", ((ULONG64)(ULONG)Now[0] << 32) | (ULONG)Now[1], ((ULONG64)(ULONG)Now[2] << 32) | (ULONG)Now[4]);
    TRACE("CNT2", ((ULONG64)(ULONG)Now[5] << 32) | (ULONG)Now[6], gWddmDiag[8]);
    TRACE("CNT3", ((ULONG64)(ULONG)Now[3] << 32) | (ULONG)Now[7], ((ULONG64)(ULONG)Now[8] << 32) | (ULONG)Now[9]);
}

static VOID W64Worker(PVOID Context)
{
    W64_FULL *F = (W64_FULL *)Context;
    LARGE_INTEGER Timeout;
    LONGLONG LastDump = (LONGLONG)KeQueryInterruptTime();
    W64_SUBMISSION S;

    KeSetPriorityThread(KeGetCurrentThread(), LOW_REALTIME_PRIORITY);
    TRACE("WRUN", F, 0);
    Timeout.QuadPart = -10000000LL;     /* 1 s: the counter dump needs a pulse */
    for (;;) {
        BOOLEAN Got;

        (VOID)KeWaitForSingleObject(&F->WorkEvent, Executive, KernelMode, FALSE, &Timeout);
        if (F->StopWorker) {
            break;
        }
        ProcessScanout(F);
        do {
            ExAcquireFastMutex(&F->ExecMutex);
            Got = Dequeue(F, &S);
            if (Got) {
                TRACE_FEW("WDEQ", S.Fence, S.Base);
                ExecSubmission(F, &S);
                TRACE_FEW("WEXE", S.Fence, ((ULONG64)S.Start << 32) | S.End);
                Complete(F, S.Fence);
                TRACE_FEW("WCMP", S.Fence, 0);
            }
            HandlePreempt(F);
            ExReleaseFastMutex(&F->ExecMutex);
            /* flips between packets keep the vsync's address fresh */
            ProcessScanout(F);
        } while (Got && !F->StopWorker);

        if ((LONGLONG)KeQueryInterruptTime() - LastDump >= W64_DUMP_PERIOD) {
            LastDump = (LONGLONG)KeQueryInterruptTime();
            DumpCounters(F);
        }
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static VOID W64WakeDpc(PKDPC Dpc, PVOID Context, PVOID Arg1, PVOID Arg2)
{
    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(Arg1);
    UNREFERENCED_PARAMETER(Arg2);
    KeSetEvent(&((W64_FULL *)Context)->WorkEvent, 0, FALSE);
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* fake vsync                                                                                                       */

static VOID W64VsyncTimer(PEX_TIMER Timer, PVOID Context)
{
    W64_FULL *F = (W64_FULL *)Context;
    DXGKARGCB_NOTIFY_INTERRUPT_DATA Data;

    UNREFERENCED_PARAMETER(Timer);
    if (F == NULL || !F->VsyncOn || !F->Started) {
        return;
    }
    RtlZeroMemory(&Data, sizeof(Data));
    Data.InterruptType = DXGK_INTERRUPT_CRTC_VSYNC;
    Data.CrtcVsync.VidPnTargetId = 0;
    Data.CrtcVsync.PhysicalAddress.QuadPart = F->Displayed;
    Data.CrtcVsync.PhysicalAdapterMask = 1;
    Data.Flags.ValidPhysicalAdapterMask = 1;
    W64Notify(F, &Data);
    InterlockedIncrement(&F->Cnt.Vsync);
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* adapter lifetime                                                                                                 */

NTSTATUS Woa64FullAdd(PWOA64_DISPLAY Dev)
{
    W64_FULL *F;
    PHYSICAL_ADDRESS Low, High, Boundary;
    SIZE_T Size;

    F = (W64_FULL *)ExAllocatePoolWithTag(NonPagedPoolNx, sizeof(*F), WOA64_TAG);
    if (F == NULL) {
        return STATUS_NO_MEMORY;
    }
    RtlZeroMemory(F, sizeof(*F));
    F->Dev = Dev;
    KeInitializeSpinLock(&F->QueueLock);
    KeInitializeSpinLock(&F->FakeIsrLock);
    ExInitializeFastMutex(&F->ExecMutex);
    KeInitializeEvent(&F->WorkEvent, SynchronizationEvent, FALSE);
    KeInitializeDpc(&F->WakeDpc, W64WakeDpc, F);

    F->ApPages = W64_APERTURE_SIZE >> PAGE_SHIFT;
    F->ApPfn = (PPFN_NUMBER)ExAllocatePoolWithTag(NonPagedPoolNx, (SIZE_T)F->ApPages * sizeof(PFN_NUMBER), WOA64_TAG);
    if (F->ApPfn == NULL) {
        ExFreePoolWithTag(F, WOA64_TAG);
        return STATUS_NO_MEMORY;
    }
    RtlZeroMemory(F->ApPfn, (SIZE_T)F->ApPages * sizeof(PFN_NUMBER));
    F->Scratch = (PUCHAR)ExAllocatePoolWithTag(NonPagedPoolNx, W64_DMA_SIZE, WOA64_TAG);
    if (F->Scratch == NULL) {
        ExFreePoolWithTag(F->ApPfn, WOA64_TAG);
        ExFreePoolWithTag(F, WOA64_TAG);
        return STATUS_NO_MEMORY;
    }

    /* segment 2: physically contiguous and cached, as large as we can get up to 128 MiB */
    Low.QuadPart = 0;
    High.QuadPart = -1;
    Boundary.QuadPart = 0;
    for (Size = W64_CARVE_MAX; Size >= W64_CARVE_MIN; Size >>= 1) {
        F->CarveVa = (PUCHAR)MmAllocateContiguousMemorySpecifyCache(Size, Low, High, Boundary, MmCached);
        if (F->CarveVa != NULL) {
            break;
        }
    }
    if (F->CarveVa == NULL) {
        TRACE("FCRX", STATUS_NO_MEMORY, W64_CARVE_MIN);
        ExFreePoolWithTag(F->Scratch, WOA64_TAG);
        ExFreePoolWithTag(F->ApPfn, WOA64_TAG);
        ExFreePoolWithTag(F, WOA64_TAG);
        return STATUS_NO_MEMORY;
    }
    F->CarveSize = Size;
    F->CarvePhys = MmGetPhysicalAddress(F->CarveVa);
    RtlZeroMemory(F->CarveVa, F->CarveSize);
    gWddmDiag[9] = F->CarveSize;
    TRACE("FCRV", F->CarvePhys.QuadPart, F->CarveSize);
    Dev->Full = F;
    return STATUS_SUCCESS;
}

NTSTATUS Woa64FullStart(PWOA64_DISPLAY Dev, PDXGK_START_INFO StartInfo)
{
    W64_FULL *F = Dev->Full;
    OBJECT_ATTRIBUTES Oa;
    HANDLE Thread;
    NTSTATUS Status;
    volatile BOOLEAN Ran = FALSE;
    BOOLEAN Ret = FALSE;

    if (F == NULL) {
        TRACE("FSTX", STATUS_INVALID_PARAMETER, __LINE__);
        return STATUS_INVALID_PARAMETER;
    }
    TRACE("FSTA", StartInfo != NULL ? StartInfo->RequiredDmaQueueEntry : 0, W64_RING);

    /* does dxgkrnl run a synchronized routine on an adapter without an interrupt resource? */
    Status = Dev->Dxgk.DxgkCbSynchronizeExecution(Dev->Dxgk.DeviceHandle, W64SelfTestSync, (PVOID)&Ran, 0, &Ret);
    TRACE("FSYN", Status, Ran);

    F->Head = 0;
    F->Count = 0;
    F->PreemptPending = FALSE;
    F->VsyncOn = 0;
    F->StopWorker = 0;
    RtlZeroMemory(&F->Cur, sizeof(F->Cur));
    F->Cur.Gen = F->Pending.Gen;

    if (F->Timer == NULL) {
        F->Timer = ExAllocateTimer(W64VsyncTimer, F, EX_TIMER_HIGH_RESOLUTION);
        TRACE("FTMR", F->Timer, 0);
        if (F->Timer == NULL) {
            TRACE("FSTX", STATUS_INSUFFICIENT_RESOURCES, __LINE__);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }

    InitializeObjectAttributes(&Oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    Status = PsCreateSystemThread(&Thread, THREAD_ALL_ACCESS, &Oa, NULL, NULL, W64Worker, F);
    TRACE("FWRK", Status, 0);
    if (NT_SUCCESS(Status)) {
        Status = ObReferenceObjectByHandle(Thread, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, (PVOID *)&F->Worker,
                                           NULL);
        ZwClose(Thread);
        if (!NT_SUCCESS(Status)) {
            /* the thread runs but we cannot wait for it: stop it and give up */
            F->Worker = NULL;
            InterlockedExchange(&F->StopWorker, 1);
            KeSetEvent(&F->WorkEvent, 0, FALSE);
        }
    }
    if (!NT_SUCCESS(Status)) {
        TRACE("FSTX", Status, __LINE__);
        (VOID)ExDeleteTimer(F->Timer, TRUE, TRUE, NULL);
        F->Timer = NULL;
        return Status;
    }
    InterlockedExchange(&F->Started, 1);
    return STATUS_SUCCESS;
}

VOID Woa64FullStop(PWOA64_DISPLAY Dev)
{
    W64_FULL *F = Dev->Full;
    KIRQL OldIrql;

    if (F == NULL) {
        return;
    }
    TRACE("FSTP", F->LastSubmitted, F->LastCompleted);
    InterlockedExchange(&F->Started, 0);
    InterlockedExchange(&F->VsyncOn, 0);
    if (F->Timer != NULL) {
        (VOID)ExDeleteTimer(F->Timer, TRUE, TRUE, NULL);
        F->Timer = NULL;
    }
    if (F->Worker != NULL) {
        InterlockedExchange(&F->StopWorker, 1);
        KeSetEvent(&F->WorkEvent, 0, FALSE);
        (VOID)KeWaitForSingleObject(F->Worker, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(F->Worker);
        F->Worker = NULL;
    }
    KeFlushQueuedDpcs();
    KeAcquireSpinLock(&F->QueueLock, &OldIrql);
    F->Count = 0;
    F->Head = 0;
    F->PreemptPending = FALSE;
    KeReleaseSpinLock(&F->QueueLock, OldIrql);
}

VOID Woa64FullRemove(PWOA64_DISPLAY Dev)
{
    W64_FULL *F = Dev->Full;

    if (F == NULL) {
        return;
    }
    Woa64FullStop(Dev);
    if (F->CarveVa != NULL) {
        MmFreeContiguousMemorySpecifyCache(F->CarveVa, F->CarveSize, MmCached);
    }
    if (F->ApPfn != NULL) {
        ExFreePoolWithTag(F->ApPfn, WOA64_TAG);
    }
    if (F->Scratch != NULL) {
        ExFreePoolWithTag(F->Scratch, WOA64_TAG);
    }
    Dev->Full = NULL;
    ExFreePoolWithTag(F, WOA64_TAG);
}

VOID Woa64FullCommitVidPn(PWOA64_DISPLAY Dev, const DXGKARG_COMMITVIDPN *Commit)
{
    W64_FULL *F = Dev->Full;
    /* "driver assigned primary surface allocation handle" (d3dkmddi.h): what CreateAllocation returned */
    const W64_ALLOC *A = AllocFromHandle(Commit->hPrimaryAllocation);

    if (A != NULL) {
        F->Committed = A->Info.Surf;
        TRACE_FEW("CMVF", ((ULONG64)A->Info.Surf.Width << 32) | A->Info.Surf.Height,
                  ((ULONG64)A->Info.Surf.Pitch << 32) | A->Info.StdType);
    } else {
        RtlZeroMemory(&F->Committed, sizeof(F->Committed));
        TRACE_FEW("CMVF", 0, Commit->hPrimaryAllocation);
    }
}

VOID Woa64FullVisibility(PWOA64_DISPLAY Dev, BOOLEAN Visible)
{
    W64_FULL *F = Dev->Full;

    if (Visible && F->Started) {
        InterlockedExchange(&F->Repaint, 1);
        KeSetEvent(&F->WorkEvent, 0, FALSE);
    }
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* QueryAdapterInfo                                                                                                 */

static ULONG PagingSegment(VOID)
{
    /* WDDMv2: system memory, as the WDDMv2 sample does without GPU VA; WDDMv1.3: the aperture, as its sample does */
    return gWddmCaps == 1 ? W64_SEG_APERTURE : 0;
}

static VOID FillSegment3(W64_FULL *F, DXGK_SEGMENTDESCRIPTOR3 *D, ULONG Seg)
{
    RtlZeroMemory(D, sizeof(*D));
    if (Seg == W64_SEG_APERTURE) {
        D->Flags.Aperture = 1;
        D->Flags.CpuVisible = 1;
        D->Flags.CacheCoherent = 1;
        D->BaseAddress.QuadPart = (LONGLONG)W64_APERTURE_BASE;
        D->CpuTranslatedAddress.QuadPart = (LONGLONG)W64_APERTURE_CPU;
        D->Size = W64_APERTURE_SIZE;
        D->CommitLimit = W64_APERTURE_SIZE;
    } else {
        D->Flags.CpuVisible = 1;
        D->Flags.CacheCoherent = 1;
        D->BaseAddress.QuadPart = 0;
        D->CpuTranslatedAddress = F->CarvePhys;
        D->Size = F->CarveSize;
    }
}

static VOID FillSegment4(W64_FULL *F, DXGK_SEGMENTDESCRIPTOR4 *D, ULONG Seg)
{
    RtlZeroMemory(D, sizeof(*D));
    if (Seg == W64_SEG_APERTURE) {
        D->Flags.Aperture = 1;
        D->Flags.CpuVisible = 1;
        D->Flags.CacheCoherent = 1;
        D->BaseAddress.QuadPart = (LONGLONG)W64_APERTURE_BASE;
        D->CpuTranslatedAddress.QuadPart = (LONGLONG)W64_APERTURE_CPU;
        D->Size = W64_APERTURE_SIZE;
        D->CommitLimit = W64_APERTURE_SIZE;
    } else {
        D->Flags.CpuVisible = 1;
        D->Flags.CacheCoherent = 1;
        /* (r118) the memory manager adds up the segments of the local budget group and refuses an adapter whose
           local budget is 0: this segment is the adapter's video memory */
        D->Flags.LocalBudgetGroup = 1;
        D->BaseAddress.QuadPart = 0;
        D->CpuTranslatedAddress = F->CarvePhys;
        D->Size = F->CarveSize;
    }
}

static NTSTATUS QaiDriverCaps(const DXGKARG_QUERYADAPTERINFO *Q)
{
    DXGK_DRIVERCAPS Caps;

    if (Q->pOutputData == NULL || Q->OutputDataSize < (UINT)FIELD_OFFSET(DXGK_DRIVERCAPS, SupportDirectFlip)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    RtlZeroMemory(&Caps, sizeof(Caps));
    Caps.HighestAcceptableAddress.QuadPart = -1;
    Caps.MaxAllocationListSlotId = 0xFFFF;
    Caps.ApertureSegmentCommitLimit = W64_APERTURE_SIZE;
    Caps.PresentationCaps.SupportKernelModeCommandBuffer = 0;
    Caps.PresentationCaps.SupportSoftwareDeviceBitmaps = 1;
    Caps.PresentationCaps.NoScreenToScreenBlt = 1;
    Caps.PresentationCaps.NoOverlapScreenBlt = 1;
    Caps.PresentationCaps.AlignmentShift = 7;
    Caps.PresentationCaps.MaxTextureWidthShift = 3;
    Caps.PresentationCaps.MaxTextureHeightShift = 3;
    Caps.PresentationCaps.DriverSupportsCddDwmInterop = 0;
    Caps.MaxQueuedFlipOnVSync = 1;
    Caps.FlipCaps.FlipOnVSyncMmIo = 1;
    Caps.FlipCaps.FlipOnVSyncWithNoWait = 1;
    Caps.FlipCaps.FlipImmediateMmIo = 0;
    Caps.FlipCaps.FlipInterval = 0;
    Caps.FlipCaps.FlipIndependent = 1;
    Caps.SchedulingCaps.MultiEngineAware = 1;
    Caps.SchedulingCaps.PreemptionAware = 1;
    Caps.SchedulingCaps.VSyncPowerSaveAware = 0;
    Caps.SchedulingCaps.NoDmaPatching = 0;
    Caps.SchedulingCaps.CancelCommandAware = 0;
    Caps.MemoryManagementCaps.CrossAdapterResource = 1;
    Caps.MemoryManagementCaps.PagingNode = 0;
    Caps.GpuEngineTopology.NbAsymetricProcessingNodes = 1;
    Caps.WDDMVersion = gWddmCaps == 1 ? DXGKDDI_WDDMv1_3 : DXGKDDI_WDDMv2;
    Caps.PreemptionCaps.GraphicsPreemptionGranularity = D3DKMDT_GRAPHICS_PREEMPTION_DMA_BUFFER_BOUNDARY;
    Caps.PreemptionCaps.ComputePreemptionGranularity = D3DKMDT_COMPUTE_PREEMPTION_DMA_BUFFER_BOUNDARY;
    Caps.SupportNonVGA = TRUE;
    Caps.SupportSmoothRotation = TRUE;
    Caps.SupportPerEngineTDR = TRUE;
    Caps.SupportDirectFlip = FALSE;

    RtlZeroMemory(Q->pOutputData, Q->OutputDataSize);
    RtlCopyMemory(Q->pOutputData, &Caps, min((SIZE_T)Q->OutputDataSize, sizeof(Caps)));
    TRACE_FEW("QCAP", Caps.WDDMVersion, ((ULONG64)Q->OutputDataSize << 32) | (ULONG)sizeof(Caps));
    return STATUS_SUCCESS;
}

static NTSTATUS QaiSegment3(W64_FULL *F, const DXGKARG_QUERYADAPTERINFO *Q)
{
    DXGK_QUERYSEGMENTOUT3 *Out = (DXGK_QUERYSEGMENTOUT3 *)Q->pOutputData;

    if (Out == NULL || Q->OutputDataSize < sizeof(*Out)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    TRACE_FEW("QSG3", Out->pSegmentDescriptor, ((ULONG64)Out->NbSegment << 32) | PagingSegment());
    if (Out->pSegmentDescriptor == NULL) {
        Out->NbSegment = 2;
        return STATUS_SUCCESS;
    }
    if (Out->NbSegment == 1) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    FillSegment3(F, &Out->pSegmentDescriptor[0], W64_SEG_APERTURE);
    FillSegment3(F, &Out->pSegmentDescriptor[1], W64_SEG_MEMORY);
    Out->NbSegment = 2;
    Out->PagingBufferSegmentId = PagingSegment();
    Out->PagingBufferSize = W64_PAGING_SIZE;
    Out->PagingBufferPrivateDataSize = sizeof(W64_DMA_PRIV);
    return STATUS_SUCCESS;
}

static NTSTATUS QaiSegment4(W64_FULL *F, const DXGKARG_QUERYADAPTERINFO *Q)
{
    DXGK_QUERYSEGMENTOUT4 *Out = (DXGK_QUERYSEGMENTOUT4 *)Q->pOutputData;
    DXGK_SEGMENTDESCRIPTOR4 D;
    SIZE_T Stride;
    ULONG i;

    if (Out == NULL || Q->OutputDataSize < sizeof(*Out)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    TRACE_FEW("QSG4", Out->pSegmentDescriptor, ((ULONG64)Out->NbSegment << 32) | (ULONG)Out->SegmentDescriptorStride);
    if (Out->pSegmentDescriptor == NULL) {
        Out->NbSegment = 2;
        return STATUS_SUCCESS;
    }
    if (Out->NbSegment == 1) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    /* each element is SegmentDescriptorStride bytes; if dxgkrnl left it 0, ours, and tell it so */
    Stride = Out->SegmentDescriptorStride;
    if (Stride == 0) {
        Stride = sizeof(DXGK_SEGMENTDESCRIPTOR4);
        Out->SegmentDescriptorStride = Stride;
    }
    if (Stride < (SIZE_T)FIELD_OFFSET(DXGK_SEGMENTDESCRIPTOR4, NumInvalidMemoryRanges)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    for (i = 0; i < 2; i++) {
        FillSegment4(F, &D, i == 0 ? W64_SEG_APERTURE : W64_SEG_MEMORY);
        RtlZeroMemory(Out->pSegmentDescriptor + i * Stride, Stride);
        RtlCopyMemory(Out->pSegmentDescriptor + i * Stride, &D, min(Stride, sizeof(D)));
    }
    Out->NbSegment = 2;
    Out->PagingBufferSegmentId = PagingSegment();
    Out->PagingBufferSize = W64_PAGING_SIZE;
    Out->PagingBufferPrivateDataSize = sizeof(W64_DMA_PRIV);
    return STATUS_SUCCESS;
}

NTSTATUS Woa64FullQueryAdapterInfo(PWOA64_DISPLAY Dev, const DXGKARG_QUERYADAPTERINFO *Q)
{
    W64_FULL *F = Dev->Full;
    NTSTATUS Status;
    ULONG i;

    if (Q == NULL || F == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    switch (Q->Type) {
    case DXGKQAITYPE_DRIVERCAPS:
        Status = QaiDriverCaps(Q);
        break;
    case DXGKQAITYPE_QUERYSEGMENT3:
        Status = QaiSegment3(F, Q);
        break;
    case DXGKQAITYPE_QUERYSEGMENT4:
        Status = QaiSegment4(F, Q);
        break;
    case DXGKQAITYPE_HISTORYBUFFERPRECISION:
        if (Q->pOutputData == NULL || Q->OutputDataSize < sizeof(DXGKARG_HISTORYBUFFERPRECISION)) {
            Status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        for (i = 0; i < Q->OutputDataSize / sizeof(DXGKARG_HISTORYBUFFERPRECISION); i++) {
            ((DXGKARG_HISTORYBUFFERPRECISION *)Q->pOutputData)[i].PrecisionBits = 64;
        }
        Status = STATUS_SUCCESS;
        break;
    case DXGKQAITYPE_NUMPOWERCOMPONENTS:
        if (Q->pOutputData == NULL || Q->OutputDataSize != sizeof(UINT)) {
            Status = STATUS_INVALID_PARAMETER;
            break;
        }
        *(UINT *)Q->pOutputData = 0;
        Status = STATUS_SUCCESS;
        break;
    case DXGKQAITYPE_DISPLAY_DRIVERCAPS_EXTENSION:
        if (Q->pOutputData == NULL || Q->OutputDataSize < sizeof(DXGK_DISPLAY_DRIVERCAPS_EXTENSION)) {
            Status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        RtlZeroMemory(Q->pOutputData, Q->OutputDataSize);
        Status = STATUS_SUCCESS;
        break;
    default:
        /* UMDRIVERPRIVATE (no UMD), PHYSICALADAPTERCAPS, GPUMMUCAPS, UEFI ranges, ... */
        Status = STATUS_NOT_SUPPORTED;
        break;
    }
    i = min((ULONG)Q->Type, 31u);
    if ((InterlockedOr(&gQaiSeen, (LONG)(1u << i)) & (LONG)(1u << i)) == 0) {
        TRACE("QAIW", Q->Type, ((ULONG64)(ULONG)Status << 32) | Q->OutputDataSize);
    }
    return Status;
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* devices, allocations, contexts                                                                                   */

static NTSTATUS APIENTRY W64NotifyAcpiEvent(IN_CONST_PVOID MiniportDeviceContext, IN_DXGK_EVENT_TYPE EventType,
                                            IN_ULONG Event, IN_PVOID Argument, OUT_PULONG AcpiFlags)
{
    UNREFERENCED_PARAMETER(MiniportDeviceContext);
    UNREFERENCED_PARAMETER(Argument);
    TRACE_FEW("NACP", EventType, Event);
    if (AcpiFlags != NULL) {
        *AcpiFlags = 0;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY W64CreateDevice(IN_CONST_HANDLE hAdapter, INOUT_PDXGKARG_CREATEDEVICE pCreateDevice)
{
    W64_DEVICE *D;
    ULONG Flags;

    if (pCreateDevice == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    Flags = pCreateDevice->Flags.Value;      /* shares its storage with the obsolete pInfo: read it first */
    D = (W64_DEVICE *)ExAllocatePoolWithTag(NonPagedPoolNx, sizeof(*D), WOA64_TAG);
    if (D == NULL) {
        return STATUS_NO_MEMORY;
    }
    D->Magic = W64_MAGIC_DEVICE;
    D->Flags = Flags;
    D->Dev = (PWOA64_DISPLAY)hAdapter;
    D->hRtDevice = pCreateDevice->hDevice;
    pCreateDevice->hDevice = D;
    TRACE_FEW("CDEV", Flags, ProcessName8());
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY W64DestroyDevice(IN_CONST_HANDLE hDevice)
{
    W64_DEVICE *D = (W64_DEVICE *)hDevice;

    TRACE_FEW("DDEV", hDevice, 0);
    if (D == NULL || D->Magic != W64_MAGIC_DEVICE) {
        return STATUS_INVALID_PARAMETER;
    }
    D->Magic = W64_DEAD;
    ExFreePoolWithTag(D, WOA64_TAG);
    return STATUS_SUCCESS;
}

/* the allocation a standard type needs; also writes the pitch back where dxgkrnl wants it */
static NTSTATUS DescribeStandard(W64_FULL *F, DXGKARG_GETSTANDARDALLOCATIONDRIVERDATA *p, W64_ALLOC_INFO *I)
{
    ULONG Width, Height, Rows, Bpp;
    D3DDDIFORMAT Format;
    BOOLEAN Aperture = FALSE;

    RtlZeroMemory(I, sizeof(*I));
    I->Magic = W64_MAGIC_ALLOCINFO;
    I->StdType = (ULONG)p->StandardAllocationType;
    switch (p->StandardAllocationType) {
    case D3DKMDT_STANDARDALLOCATION_SHAREDPRIMARYSURFACE:
        if (p->pCreateSharedPrimarySurfaceData == NULL) {
            return STATUS_INVALID_PARAMETER;
        }
        Width = p->pCreateSharedPrimarySurfaceData->Width;
        Height = p->pCreateSharedPrimarySurfaceData->Height;
        Format = p->pCreateSharedPrimarySurfaceData->Format;
        I->Refresh = p->pCreateSharedPrimarySurfaceData->RefreshRate;
        I->VidPnSourceId = p->pCreateSharedPrimarySurfaceData->VidPnSourceId;
        break;
    case D3DKMDT_STANDARDALLOCATION_SHADOWSURFACE:
        if (p->pCreateShadowSurfaceData == NULL) {
            return STATUS_INVALID_PARAMETER;
        }
        Width = p->pCreateShadowSurfaceData->Width;
        Height = p->pCreateShadowSurfaceData->Height;
        Format = p->pCreateShadowSurfaceData->Format;
        break;
    case D3DKMDT_STANDARDALLOCATION_STAGINGSURFACE:
        if (p->pCreateStagingSurfaceData == NULL) {
            return STATUS_INVALID_PARAMETER;
        }
        Width = p->pCreateStagingSurfaceData->Width;
        Height = p->pCreateStagingSurfaceData->Height;
        Format = D3DDDIFMT_X8R8G8B8;     /* always, says the header */
        break;
    case D3DKMDT_STANDARDALLOCATION_GDISURFACE:
        if (p->pCreateGdiSurfaceData == NULL) {
            return STATUS_INVALID_PARAMETER;
        }
        Width = p->pCreateGdiSurfaceData->Width;
        Height = p->pCreateGdiSurfaceData->Height;
        Format = p->pCreateGdiSurfaceData->Format;
        I->GdiType = (ULONG)p->pCreateGdiSurfaceData->Type;
        switch (p->pCreateGdiSurfaceData->Type) {
        case D3DKMDT_GDISURFACE_TEXTURE:
        case D3DKMDT_GDISURFACE_STAGING_CPUVISIBLE:
        case D3DKMDT_GDISURFACE_STAGING:
        case D3DKMDT_GDISURFACE_LOOKUPTABLE:
        case D3DKMDT_GDISURFACE_TEXTURE_CPUVISIBLE:
            break;
        case D3DKMDT_GDISURFACE_EXISTINGSYSMEM:
        case D3DKMDT_GDISURFACE_TEXTURE_CROSSADAPTER:
            Aperture = TRUE;            /* pages that already exist in system memory */
            break;
        default:
            return STATUS_NOT_SUPPORTED;
        }
        break;
    default:
        return STATUS_NOT_SUPPORTED;
    }
    if (Width == 0 || Height == 0 || Width > W64_MAX_DIM || Height > W64_MAX_DIM) {
        return STATUS_INVALID_PARAMETER;
    }
    Bpp = FormatBpp(Format);
    if (Bpp == 0) {
        TRACE_FEW("GSAD", ((ULONG64)(ULONG)Format << 32) | 0xFF, 0);
        Bpp = 4;                        /* unknown format: room for 32 bits a pixel; Surf.Bpp 0 keeps it out of blts */
    }
    Rows = Height;
    if (I->GdiType == D3DKMDT_GDISURFACE_TEXTURE_CROSSADAPTER) {
        Rows = (Height + D3DKMT_CROSS_ADAPTER_RESOURCE_HEIGHT_ALIGNMENT - 1) &
               ~(ULONG)(D3DKMT_CROSS_ADAPTER_RESOURCE_HEIGHT_ALIGNMENT - 1);
    }
    I->Format = Format;
    I->Surf.Width = Width;
    I->Surf.Height = Height;
    I->Surf.Bpp = FormatBpp(Format);    /* 0 for formats the executor does not handle */
    I->Surf.Pitch = W64_PITCH(Width, Bpp);
    I->Surf.Size = ((ULONG64)I->Surf.Pitch * Rows + PAGE_SIZE - 1) & ~(ULONG64)(PAGE_SIZE - 1);
    I->SegmentSet = Aperture ? W64_SEGSET_APERTURE : W64_SEGSET_MEMORY;
    if (I->Surf.Size > (Aperture ? (ULONG64)W64_APERTURE_SIZE : (ULONG64)F->CarveSize)) {
        return STATUS_GRAPHICS_NO_VIDEO_MEMORY;
    }

    /* "Driver must return Pitch as this allocation will be lockable" */
    switch (p->StandardAllocationType) {
    case D3DKMDT_STANDARDALLOCATION_SHADOWSURFACE:
        p->pCreateShadowSurfaceData->Pitch = I->Surf.Pitch;
        break;
    case D3DKMDT_STANDARDALLOCATION_STAGINGSURFACE:
        p->pCreateStagingSurfaceData->Pitch = I->Surf.Pitch;
        break;
    case D3DKMDT_STANDARDALLOCATION_GDISURFACE:
        p->pCreateGdiSurfaceData->Pitch = I->Surf.Pitch;
        break;
    default:
        break;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY W64GetStandardAllocationDriverData(IN_CONST_HANDLE hAdapter,
    INOUT_PDXGKARG_GETSTANDARDALLOCATIONDRIVERDATA pGetStandardAllocationDriverData)
{
    PWOA64_DISPLAY Dev = (PWOA64_DISPLAY)hAdapter;
    DXGKARG_GETSTANDARDALLOCATIONDRIVERDATA *p = pGetStandardAllocationDriverData;
    W64_ALLOC_INFO Info;
    NTSTATUS Status;
    ULONG Std, Gdi;

    if (p == NULL || Dev->Full == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (p->pAllocationPrivateDriverData == NULL) {
        /* first pass: sizes only */
        p->AllocationPrivateDriverDataSize = sizeof(W64_ALLOC_INFO);
        p->ResourcePrivateDriverDataSize = sizeof(W64_RES_INFO);
        TRACE_FEW("GSAD", (ULONG)p->StandardAllocationType << 16, 0);
        return STATUS_SUCCESS;
    }
    if (p->AllocationPrivateDriverDataSize < sizeof(W64_ALLOC_INFO) ||
        (p->pResourcePrivateDriverData != NULL && p->ResourcePrivateDriverDataSize < sizeof(W64_RES_INFO))) {
        TRACE_FEW("GSAD", ((ULONG)p->StandardAllocationType << 16) | 0xEE,
                  ((ULONG64)p->AllocationPrivateDriverDataSize << 32) | p->ResourcePrivateDriverDataSize);
        return STATUS_INVALID_PARAMETER;
    }
    Status = DescribeStandard(Dev->Full, p, &Info);
    if (NT_SUCCESS(Status)) {
        RtlCopyMemory(p->pAllocationPrivateDriverData, &Info, sizeof(Info));
        p->AllocationPrivateDriverDataSize = sizeof(W64_ALLOC_INFO);
        if (p->pResourcePrivateDriverData != NULL) {
            W64_RES_INFO *R = (W64_RES_INFO *)p->pResourcePrivateDriverData;
            R->Magic = W64_MAGIC_RESINFO;
            R->Reserved = 0;
            p->ResourcePrivateDriverDataSize = sizeof(W64_RES_INFO);
        }
    }
    TRACE_FEW("GSAD", ((ULONG64)(ULONG)Info.Format << 32) | ((ULONG)p->StandardAllocationType << 16) |
              (Info.GdiType << 8) | 1,
              ((ULONG64)Info.Surf.Width << 48) | ((ULONG64)Info.Surf.Height << 32) | Info.Surf.Pitch);

    /* which kinds of surfaces this adapter gets, each kind once */
    Std = min((ULONG)p->StandardAllocationType, 4u);
    Gdi = min(Info.GdiType, 31u);
    if ((InterlockedOr(&gGsatSeen[Std], (LONG)(1u << Gdi)) & (LONG)(1u << Gdi)) == 0) {
        TRACE("GSAT", (Std << 8) | Gdi, Status);
    }
    return Status;
}

static VOID FreeAllocations(const DXGKARG_CREATEALLOCATION *p, ULONG Count)
{
    ULONG i;

    for (i = 0; i < Count; i++) {
        W64_ALLOC *A = AllocFromHandle(p->pAllocationInfo[i].hAllocation);
        if (A != NULL) {
            A->Magic = W64_DEAD;
            ExFreePoolWithTag(A, WOA64_TAG);
        }
        p->pAllocationInfo[i].hAllocation = NULL;
    }
}

static NTSTATUS APIENTRY W64CreateAllocation(IN_CONST_HANDLE hAdapter,
                                             INOUT_PDXGKARG_CREATEALLOCATION pCreateAllocation)
{
    DXGKARG_CREATEALLOCATION *p = pCreateAllocation;
    W64_RESOURCE *Res = NULL;
    ULONG i;

    UNREFERENCED_PARAMETER(hAdapter);

    if (p == NULL || p->NumAllocations == 0 || p->pAllocationInfo == NULL) {
        TRACE_FEW("CALX", STATUS_INVALID_PARAMETER, __LINE__);
        return STATUS_INVALID_PARAMETER;
    }
    for (i = 0; i < p->NumAllocations; i++) {
        DXGK_ALLOCATIONINFO *Ai = &p->pAllocationInfo[i];
        const W64_ALLOC_INFO *I = (const W64_ALLOC_INFO *)Ai->pPrivateDriverData;
        W64_ALLOC *A;

        /* only what GetStandardAllocationDriverData described: there is no user-mode driver to describe more */
        if (I == NULL || Ai->PrivateDriverDataSize != sizeof(W64_ALLOC_INFO) || I->Magic != W64_MAGIC_ALLOCINFO ||
            I->Surf.Size == 0) {
            TRACE_FEW("CALX", ((ULONG64)Ai->PrivateDriverDataSize << 32) | (I != NULL ? I->Magic : 0), __LINE__);
            FreeAllocations(p, i);
            return STATUS_INVALID_PARAMETER;
        }
        A = (W64_ALLOC *)ExAllocatePoolWithTag(NonPagedPoolNx, sizeof(*A), WOA64_TAG);
        if (A == NULL) {
            TRACE_FEW("CALX", STATUS_NO_MEMORY, __LINE__);
            FreeAllocations(p, i);
            return STATUS_NO_MEMORY;
        }
        A->Magic = W64_MAGIC_ALLOC;
        A->Reserved = 0;
        A->Info = *I;

        Ai->Alignment = PAGE_SIZE;
        Ai->Size = (SIZE_T)I->Surf.Size;
        Ai->PitchAlignedSize = 0;
        Ai->HintedBank.Value = 0;
        Ai->PreferredSegment.Value = 0;
        Ai->PreferredSegment.SegmentId0 = (I->SegmentSet == W64_SEGSET_APERTURE) ? W64_SEG_APERTURE : W64_SEG_MEMORY;
        Ai->SupportedReadSegmentSet = I->SegmentSet;
        Ai->SupportedWriteSegmentSet = I->SegmentSet;
        Ai->EvictionSegmentSet = 0;
        Ai->MaximumRenamingListLength = 0;
        Ai->hAllocation = A;
        Ai->Flags.Value = 0;
        if (I->StdType == D3DKMDT_STANDARDALLOCATION_SHAREDPRIMARYSURFACE) {
            /* shared and flipped: neither CPU visible nor cached (the CPU reaches it through the carve-out anyway) */
            Ai->Flags.CpuVisible = 0;
            Ai->Flags.Cached = 0;
        } else {
            /* shadow/staging/GDI surfaces are locked by GDI and CDD */
            Ai->Flags.CpuVisible = 1;
            Ai->Flags.Cached = 1;
        }
        if (I->GdiType == D3DKMDT_GDISURFACE_EXISTINGSYSMEM) {
            Ai->Flags.ExistingSysMem = 1;
        }
        Ai->pAllocationUsageHint = NULL;
        Ai->AllocationPriority = D3DDDI_ALLOCATIONPRIORITY_NORMAL;
        TRACE_FEW("CALC", p->NumAllocations | (I->StdType << 8) | (I->GdiType << 16) | ((ULONG64)Ai->Flags.Value << 32),
                  (I->Surf.Size << 8) | I->SegmentSet);
    }
    if (p->Flags.Resource && p->hResource == NULL) {
        Res = (W64_RESOURCE *)ExAllocatePoolWithTag(NonPagedPoolNx, sizeof(*Res), WOA64_TAG);
        if (Res == NULL) {
            TRACE_FEW("CALX", STATUS_NO_MEMORY, __LINE__);
            FreeAllocations(p, p->NumAllocations);
            return STATUS_NO_MEMORY;
        }
        Res->Magic = W64_MAGIC_RESOURCE;
        Res->Reserved = 0;
        p->hResource = Res;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY W64DestroyAllocation(IN_CONST_HANDLE hAdapter,
                                              IN_CONST_PDXGKARG_DESTROYALLOCATION pDestroyAllocation)
{
    const DXGKARG_DESTROYALLOCATION *p = pDestroyAllocation;
    ULONG i;

    UNREFERENCED_PARAMETER(hAdapter);

    if (p == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    TRACE_FEW("DALC", p->NumAllocations, p->Flags.Value);
    for (i = 0; i < p->NumAllocations && p->pAllocationList != NULL; i++) {
        W64_ALLOC *A = AllocFromHandle(p->pAllocationList[i]);
        if (A != NULL) {
            A->Magic = W64_DEAD;
            ExFreePoolWithTag(A, WOA64_TAG);
        }
    }
    if (p->Flags.DestroyResource && p->hResource != NULL) {
        W64_RESOURCE *Res = (W64_RESOURCE *)p->hResource;
        if (Res->Magic == W64_MAGIC_RESOURCE) {
            Res->Magic = W64_DEAD;
            ExFreePoolWithTag(Res, WOA64_TAG);
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY W64DescribeAllocation(IN_CONST_HANDLE hAdapter,
                                               INOUT_PDXGKARG_DESCRIBEALLOCATION pDescribeAllocation)
{
    W64_ALLOC *A;

    UNREFERENCED_PARAMETER(hAdapter);

    if (pDescribeAllocation == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    A = AllocFromHandle(pDescribeAllocation->hAllocation);
    if (A == NULL) {
        TRACE_FEW("DSAL", 0, pDescribeAllocation->hAllocation);
        return STATUS_INVALID_PARAMETER;
    }
    pDescribeAllocation->Width = A->Info.Surf.Width;
    pDescribeAllocation->Height = A->Info.Surf.Height;
    pDescribeAllocation->Format = A->Info.Format;
    pDescribeAllocation->MultisampleMethod.NumSamples = 1;
    pDescribeAllocation->MultisampleMethod.NumQualityLevels = 0;
    pDescribeAllocation->RefreshRate = A->Info.Refresh;
    pDescribeAllocation->PrivateDriverFormatAttribute = 0;
    pDescribeAllocation->Rotation = D3DDDI_ROTATION_IDENTITY;
    TRACE_FEW("DSAL", ((ULONG64)A->Info.Surf.Width << 32) | A->Info.Surf.Height, A->Info.Format);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY W64OpenAllocation(IN_CONST_HANDLE hDevice, IN_CONST_PDXGKARG_OPENALLOCATION pOpenAllocation)
{
    const DXGKARG_OPENALLOCATION *p = pOpenAllocation;
    W64_DEVICE *D = (W64_DEVICE *)hDevice;
    NTSTATUS Status = STATUS_SUCCESS;
    ULONG i;

    if (p == NULL || D == NULL || D->Magic != W64_MAGIC_DEVICE ||
        (p->NumAllocations != 0 && p->pOpenAllocation == NULL)) {
        TRACE_FEW("OALC", 0, STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }
    for (i = 0; i < p->NumAllocations; i++) {
        DXGK_OPENALLOCATIONINFO *Oi = &p->pOpenAllocation[i];
        DXGKARGCB_GETHANDLEDATA Get;
        W64_ALLOC *A;
        W64_OPENALLOC *O;

        Get.hObject = Oi->hAllocation;
        Get.Type = DXGK_HANDLE_ALLOCATION;
        Get.Flags.Value = 0;
        A = AllocFromHandle(D->Dev->Dxgk.DxgkCbGetHandleData(&Get));
        if (A == NULL) {
            Status = STATUS_INVALID_PARAMETER;
            break;
        }
        O = (W64_OPENALLOC *)ExAllocatePoolWithTag(NonPagedPoolNx, sizeof(*O), WOA64_TAG);
        if (O == NULL) {
            Status = STATUS_NO_MEMORY;
            break;
        }
        O->Magic = W64_MAGIC_OPENALLOC;
        O->hKmAllocation = Oi->hAllocation;
        O->Alloc = A;
        Oi->hDeviceSpecificAllocation = O;
    }
    if (!NT_SUCCESS(Status)) {
        ULONG j;
        for (j = 0; j < i; j++) {
            W64_OPENALLOC *O = (W64_OPENALLOC *)p->pOpenAllocation[j].hDeviceSpecificAllocation;
            if (O != NULL && O->Magic == W64_MAGIC_OPENALLOC) {
                O->Magic = W64_DEAD;
                ExFreePoolWithTag(O, WOA64_TAG);
            }
            p->pOpenAllocation[j].hDeviceSpecificAllocation = NULL;
        }
    }
    TRACE_FEW("OALC", p->NumAllocations, ((ULONG64)p->Flags.Value << 32) | (ULONG)Status);
    return Status;
}

static NTSTATUS APIENTRY W64CloseAllocation(IN_CONST_HANDLE hDevice, IN_CONST_PDXGKARG_CLOSEALLOCATION pCloseAllocation)
{
    const DXGKARG_CLOSEALLOCATION *p = pCloseAllocation;
    ULONG i;

    UNREFERENCED_PARAMETER(hDevice);

    if (p == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    TRACE_FEW("CLAL", p->NumAllocations, 0);
    for (i = 0; i < p->NumAllocations && p->pOpenHandleList != NULL; i++) {
        W64_OPENALLOC *O = (W64_OPENALLOC *)p->pOpenHandleList[i];
        if (O != NULL && O->Magic == W64_MAGIC_OPENALLOC) {
            O->Magic = W64_DEAD;
            ExFreePoolWithTag(O, WOA64_TAG);
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY W64CreateContext(IN_CONST_HANDLE hDevice, INOUT_PDXGKARG_CREATECONTEXT pCreateContext)
{
    W64_DEVICE *D = (W64_DEVICE *)hDevice;
    W64_CONTEXT *C;
    DXGK_CONTEXTINFO *Ci;

    if (pCreateContext == NULL || D == NULL || D->Magic != W64_MAGIC_DEVICE) {
        TRACE_FEW("CCTX", 0, STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }
    if (pCreateContext->NodeOrdinal != 0) {
        TRACE_FEW("CCTX", ((ULONG64)pCreateContext->NodeOrdinal << 32) | pCreateContext->Flags.Value,
                  STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }
    C = (W64_CONTEXT *)ExAllocatePoolWithTag(NonPagedPoolNx, sizeof(*C), WOA64_TAG);
    if (C == NULL) {
        return STATUS_NO_MEMORY;
    }
    C->Magic = W64_MAGIC_CONTEXT;
    C->Flags = pCreateContext->Flags.Value;
    C->Node = pCreateContext->NodeOrdinal;
    C->Reserved = 0;
    C->Device = D;
    C->Dev = D->Dev;

    Ci = &pCreateContext->ContextInfo;
    RtlZeroMemory(Ci, sizeof(*Ci));
    Ci->DmaBufferSize = W64_DMA_SIZE;
    Ci->DmaBufferSegmentSet = gWddmCaps == 1 ? W64_SEGSET_APERTURE : 0;
    Ci->DmaBufferPrivateDataSize = sizeof(W64_DMA_PRIV);
    Ci->AllocationListSize = pCreateContext->Flags.GdiContext ? DXGK_ALLOCATION_LIST_SIZE_GDICONTEXT : W64_LIST_SIZE;
    Ci->PatchLocationListSize = Ci->AllocationListSize;
    pCreateContext->hContext = C;
    TRACE_FEW("CCTX", C->Flags | ((ULONG64)C->Node << 32), ProcessName8());
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY W64DestroyContext(IN_CONST_HANDLE hContext)
{
    W64_CONTEXT *C = (W64_CONTEXT *)hContext;

    TRACE_FEW("DCTX", hContext, 0);
    if (C == NULL || C->Magic != W64_MAGIC_CONTEXT) {
        return STATUS_INVALID_PARAMETER;
    }
    C->Magic = W64_DEAD;
    ExFreePoolWithTag(C, WOA64_TAG);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY W64GetNodeMetadata(IN_CONST_HANDLE hAdapter, UINT NodeOrdinalAndAdapterIndex,
                                            OUT_PDXGKARG_GETNODEMETADATA pGetNodeMetadata)
{
    static const WCHAR Name[] = L"3DNode00";

    UNREFERENCED_PARAMETER(hAdapter);

    TRACE_FEW("GNMD", NodeOrdinalAndAdapterIndex, 0);
    if (pGetNodeMetadata == NULL || (NodeOrdinalAndAdapterIndex & 0xFFFF) != 0) {
        return STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(pGetNodeMetadata, sizeof(*pGetNodeMetadata));
    pGetNodeMetadata->EngineType = DXGK_ENGINE_TYPE_3D;
    RtlCopyMemory(pGetNodeMetadata->FriendlyName, Name, sizeof(Name));
    return STATUS_SUCCESS;
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* DMA buffers: Present, BuildPagingBuffer, Patch                                                                   */

/*
 * The CPU base of the DMA buffer being written. A fresh buffer starts at pDmaBuffer; a buffer written in several
 * calls continues exactly where we stopped, with exactly the rest of the room left.
 */
static W64_DMA_PRIV *DmaPriv(PVOID PrivData, UINT PrivSize, PVOID pDmaBuffer, UINT DmaSize, UINT WriteOffset,
                             BOOLEAN Paging)
{
    W64_DMA_PRIV *Priv = (W64_DMA_PRIV *)PrivData;

    if (Priv == NULL || PrivSize < sizeof(*Priv) || pDmaBuffer == NULL) {
        return NULL;
    }
    if (Priv->Magic == W64_MAGIC_PRIV && Priv->Base != NULL && Priv->Cursor <= Priv->Size &&
        (PUCHAR)pDmaBuffer == Priv->Base + Priv->Cursor && DmaSize == Priv->Size - Priv->Cursor) {
        if (Paging && WriteOffset != Priv->Cursor) {
            TRACE_FEW("PGWO", WriteOffset, Priv->Cursor);
        }
        return Priv;
    }
    if (!Paging || WriteOffset > W64_DMA_SIZE) {
        WriteOffset = 0;
    }
    Priv->Magic = W64_MAGIC_PRIV;
    Priv->Base = (PUCHAR)pDmaBuffer - WriteOffset;
    Priv->Size = DmaSize + WriteOffset;
    Priv->Cursor = WriteOffset;
    Priv->Paging = Paging;
    return Priv;
}

static NTSTATUS APIENTRY W64Present(IN_CONST_HANDLE hContext, INOUT_PDXGKARG_PRESENT pPresent)
{
    W64_CONTEXT *C = (W64_CONTEXT *)hContext;
    DXGKARG_PRESENT *p = pPresent;
    W64_FULL *F;
    W64_DMA_PRIV *Priv;
    W64_PKT_PRESENT *Pkt;
    const W64_ALLOC *Src = NULL, *Dst;
    BOOLEAN Blt;
    ULONG Total, First, Fit, i;

    if (p == NULL || C == NULL || C->Magic != W64_MAGIC_CONTEXT || C->Dev->Full == NULL) {
        TRACE_FEW("PRSX", STATUS_INVALID_PARAMETER, __LINE__);
        return STATUS_INVALID_PARAMETER;
    }
    F = C->Dev->Full;
    TRACE_FEW("PRES", p->Flags.Value | ((ULONG64)p->SubRectCnt << 32),
              ((ULONG64)p->MultipassOffset << 32) | p->DmaSize);

    if (p->Flags.Flip && !p->Flags.Blt && !p->Flags.ColorFill) {
        /* FlipOnVSyncMmIo: no DMA for a flip, it arrives through SetVidPnSourceAddress; pDmaBuffer is left as it is */
        InterlockedIncrement(&F->Cnt.Flip);
        TRACE_FEW("PRFL", p->pDmaBuffer, p->DmaSize);
        return STATUS_SUCCESS;
    }
    if (!p->Flags.Blt && !p->Flags.ColorFill) {
        TRACE_FEW("PRSX", p->Flags.Value, __LINE__);
        return STATUS_SUCCESS;
    }
    Blt = p->Flags.Blt ? TRUE : FALSE;
    if (p->pAllocationList == NULL || (p->SubRectCnt != 0 && p->pDstSubRects == NULL)) {
        TRACE_FEW("PRSX", STATUS_INVALID_PARAMETER, __LINE__);
        return STATUS_INVALID_PARAMETER;
    }
    Dst = AllocFromListEntry(p->pAllocationList[DXGK_PRESENT_DESTINATION_INDEX].hDeviceSpecificAllocation);
    if (Blt) {
        Src = AllocFromListEntry(p->pAllocationList[DXGK_PRESENT_SOURCE_INDEX].hDeviceSpecificAllocation);
    }
    if (Dst == NULL || (Blt && Src == NULL)) {
        TRACE_FEW("PRSX", ((ULONG64)(Src != NULL) << 1) | (Dst != NULL), __LINE__);
        return STATUS_INVALID_PARAMETER;
    }
    Priv = DmaPriv(p->pDmaBufferPrivateData, p->DmaBufferPrivateDataSize, p->pDmaBuffer, p->DmaSize, 0, FALSE);
    if (Priv == NULL) {
        TRACE_FEW("PRSX", p->DmaBufferPrivateDataSize, __LINE__);
        return STATUS_INVALID_PARAMETER;
    }

    Total = p->SubRectCnt;
    First = p->MultipassOffset;
    if (Total != 0 && First >= Total) {
        TRACE_FEW("PRSX", First, __LINE__);
        return STATUS_INVALID_PARAMETER;
    }
    /* room for the header and at least one rectangle, alignment slack included */
    if (p->DmaSize < W64_PKT_PRESENT_SIZE(1) + 8) {
        if (Priv->Cursor == 0) {
            TRACE_FEW("PRSX", p->DmaSize, __LINE__);   /* not even one rectangle fits an empty buffer */
            return STATUS_INVALID_PARAMETER;
        }
        return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
    }
    Fit = Total - First;
    if (Total != 0 && W64_PKT_PRESENT_SIZE(Fit) > p->DmaSize) {
        Fit = (ULONG)((p->DmaSize - FIELD_OFFSET(W64_PKT_PRESENT, Rects) - 7) / sizeof(RECT));
    }

    Pkt = (W64_PKT_PRESENT *)p->pDmaBuffer;
    RtlZeroMemory(Pkt, W64_PKT_PRESENT_SIZE(Total != 0 ? Fit : 0));
    Pkt->Hdr.Magic = W64_MAGIC_PACKET;
    Pkt->Hdr.Op = Blt ? W64_OP_BLT : W64_OP_FILL;
    Pkt->Hdr.Size = W64_PKT_PRESENT_SIZE(Total != 0 ? Fit : 0);
    Pkt->SrcIdx = DXGK_PRESENT_SOURCE_INDEX;
    Pkt->DstIdx = DXGK_PRESENT_DESTINATION_INDEX;
    /* addresses already known now (Patch overwrites them when it runs) */
    if (Blt && p->pAllocationList[DXGK_PRESENT_SOURCE_INDEX].SegmentId != 0) {
        Pkt->SrcSeg = p->pAllocationList[DXGK_PRESENT_SOURCE_INDEX].SegmentId;
        Pkt->SrcAddr = p->pAllocationList[DXGK_PRESENT_SOURCE_INDEX].PhysicalAddress.QuadPart;
    }
    if (p->pAllocationList[DXGK_PRESENT_DESTINATION_INDEX].SegmentId != 0) {
        Pkt->DstSeg = p->pAllocationList[DXGK_PRESENT_DESTINATION_INDEX].SegmentId;
        Pkt->DstAddr = p->pAllocationList[DXGK_PRESENT_DESTINATION_INDEX].PhysicalAddress.QuadPart;
    }
    if (Src != NULL) {
        Pkt->Src = Src->Info.Surf;
    }
    Pkt->Dst = Dst->Info.Surf;
    Pkt->SrcRect = p->SrcRect;
    Pkt->DstRect = p->DstRect;
    Pkt->Color = p->Color;
    Pkt->PresentFlags = p->Flags.Value;
    Pkt->NumRects = Total != 0 ? Fit : 0;
    for (i = 0; Total != 0 && i < Fit; i++) {
        Pkt->Rects[i] = p->pDstSubRects[First + i];
    }
    p->pDmaBuffer = (PUCHAR)p->pDmaBuffer + Pkt->Hdr.Size;
    Priv->Cursor += Pkt->Hdr.Size;
    if (Blt) {
        InterlockedIncrement(&F->Cnt.Blt);
    } else {
        InterlockedIncrement(&F->Cnt.Fill);
    }
    if (Total != 0 && First + Fit < Total) {
        p->MultipassOffset = First + Fit;
        return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS ApertureMap(W64_FULL *F, const DXGKARG_BUILDPAGINGBUFFER *p, BOOLEAN Map)
{
    SIZE_T Off, Pages, i;
    UINT Seg;

    if (Map) {
        Seg = p->MapApertureSegment.SegmentId;
        Off = p->MapApertureSegment.OffsetInPages;
        Pages = p->MapApertureSegment.NumberOfPages;
    } else {
        Seg = p->UnmapApertureSegment.SegmentId;
        Off = p->UnmapApertureSegment.OffsetInPages;
        Pages = p->UnmapApertureSegment.NumberOfPages;
    }
    if (Seg != W64_SEG_APERTURE || Off > F->ApPages || Pages > F->ApPages - Off) {
        TRACE_FEW("BPMX", __LINE__, ((ULONG64)Off << 32) | (ULONG)Pages);
        return STATUS_INVALID_PARAMETER;
    }
    if (Map) {
        PMDL Mdl = p->MapApertureSegment.pMdl;
        SIZE_T MdlPages;
        PPFN_NUMBER Pfn;

        if (Mdl == NULL) {
            TRACE_FEW("BPMX", __LINE__, ((ULONG64)Off << 32) | (ULONG)Pages);
            return STATUS_INVALID_PARAMETER;
        }
        MdlPages = ADDRESS_AND_SIZE_TO_SPAN_PAGES(MmGetMdlVirtualAddress(Mdl), MmGetMdlByteCount(Mdl));
        if (p->MapApertureSegment.MdlOffset > MdlPages || Pages > MdlPages - p->MapApertureSegment.MdlOffset) {
            TRACE_FEW("BPMX", __LINE__, ((ULONG64)p->MapApertureSegment.MdlOffset << 32) | (ULONG)MdlPages);
            return STATUS_INVALID_PARAMETER;
        }
        Pfn = MmGetMdlPfnArray(Mdl);
        for (i = 0; i < Pages; i++) {
            F->ApPfn[Off + i] = Pfn[p->MapApertureSegment.MdlOffset + i];
        }
    } else {
        for (i = 0; i < Pages; i++) {
            F->ApPfn[Off + i] = 0;
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS EmitPaging(W64_FULL *F, DXGKARG_BUILDPAGINGBUFFER *p)
{
    W64_DMA_PRIV *Priv;
    W64_PKT_PAGING *Pkt;

    Priv = DmaPriv(p->pDmaBufferPrivateData, p->DmaBufferPrivateDataSize, p->pDmaBuffer, p->DmaSize,
                   p->DmaBufferWriteOffset, TRUE);
    if (Priv == NULL) {
        TRACE_FEW("BPMX", __LINE__, p->DmaBufferPrivateDataSize);
        return STATUS_INVALID_PARAMETER;
    }
    if (p->DmaSize < sizeof(W64_PKT_PAGING)) {
        return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
    }
    Pkt = (W64_PKT_PAGING *)p->pDmaBuffer;
    RtlZeroMemory(Pkt, sizeof(*Pkt));
    Pkt->Hdr.Magic = W64_MAGIC_PACKET;
    Pkt->Hdr.Size = sizeof(*Pkt);
    if (p->Operation == DXGK_OPERATION_FILL) {
        Pkt->Hdr.Op = W64_OP_PAGE_FILL;
        Pkt->DstSeg = p->Fill.Destination.SegmentId;
        Pkt->Dst = (ULONG64)p->Fill.Destination.SegmentAddress.QuadPart;
        Pkt->Size = p->Fill.FillSize;
        Pkt->Pattern = p->Fill.FillPattern;
    } else {
        Pkt->Hdr.Op = W64_OP_PAGE_TRANSFER;
        Pkt->SrcSeg = p->Transfer.Source.SegmentId;
        Pkt->Src = Pkt->SrcSeg != 0 ? (ULONG64)p->Transfer.Source.SegmentAddress.QuadPart :
                                      (ULONG64)(ULONG_PTR)p->Transfer.Source.pMdl;
        Pkt->DstSeg = p->Transfer.Destination.SegmentId;
        Pkt->Dst = Pkt->DstSeg != 0 ? (ULONG64)p->Transfer.Destination.SegmentAddress.QuadPart :
                                      (ULONG64)(ULONG_PTR)p->Transfer.Destination.pMdl;
        Pkt->Size = p->Transfer.TransferSize;
        Pkt->TransferOffset = p->Transfer.TransferOffset;
        Pkt->MdlOffset = p->Transfer.MdlOffset;
        if (Pkt->TransferOffset != 0) {
            TRACE_ONCE("TOFS", Pkt->TransferOffset, Pkt->Size);
        }
    }
    p->pDmaBuffer = (PUCHAR)p->pDmaBuffer + sizeof(*Pkt);
    Priv->Cursor += sizeof(*Pkt);
    InterlockedIncrement(&F->Cnt.Paging);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY W64BuildPagingBuffer(IN_CONST_HANDLE hAdapter,
                                              IN_PDXGKARG_BUILDPAGINGBUFFER pBuildPagingBuffer)
{
    PWOA64_DISPLAY Dev = (PWOA64_DISPLAY)hAdapter;
    DXGKARG_BUILDPAGINGBUFFER *p = pBuildPagingBuffer;
    W64_FULL *F = Dev->Full;
    NTSTATUS Status;
    ULONG Op;

    if (p == NULL || F == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    Op = (ULONG)p->Operation;
    switch (p->Operation) {
    case DXGK_OPERATION_MAP_APERTURE_SEGMENT:
        Status = ApertureMap(F, p, TRUE);
        break;
    case DXGK_OPERATION_UNMAP_APERTURE_SEGMENT:
        Status = ApertureMap(F, p, FALSE);
        break;
    case DXGK_OPERATION_FILL:
    case DXGK_OPERATION_TRANSFER:
        Status = EmitPaging(F, p);
        break;
    default:
        /* DISCARD_CONTENT, INIT_CONTEXT_RESOURCE and anything a CPU has nothing to do for */
        Status = STATUS_SUCCESS;
        break;
    }
    if (Op < 32 && (InterlockedOr(&gBpopSeen, (LONG)(1u << Op)) & (LONG)(1u << Op)) == 0) {
        TRACE("BPOP", Op, Op == DXGK_OPERATION_TRANSFER ?
              ((ULONG64)p->Transfer.Source.SegmentId << 32) | p->Transfer.Destination.SegmentId :
              Op == DXGK_OPERATION_FILL ? ((ULONG64)p->Fill.Destination.SegmentId << 32) | (ULONG)p->Fill.FillSize :
              Op == DXGK_OPERATION_MAP_APERTURE_SEGMENT ? p->MapApertureSegment.NumberOfPages : 0);
    }
    TRACE_FEW("BPBF", Op, ((ULONG64)(ULONG)Status << 32) | p->DmaSize);
    return Status;
}

static NTSTATUS APIENTRY W64Patch(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_PATCH pPatch)
{
    const DXGKARG_PATCH *p = pPatch;
    W64_DMA_PRIV *Priv;
    PUCHAR P, End;

    UNREFERENCED_PARAMETER(hAdapter);

    if (p == NULL || p->pDmaBuffer == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    TRACE_FEW("PTCH", ((ULONG64)p->DmaBufferSubmissionStartOffset << 32) | p->DmaBufferSubmissionEndOffset,
              ((ULONG64)p->AllocationListSize << 32) | p->SubmissionFenceId);
    if (p->DmaBufferSubmissionEndOffset <= p->DmaBufferSubmissionStartOffset ||
        p->DmaBufferSubmissionEndOffset > p->DmaBufferSize) {
        return STATUS_SUCCESS;
    }
    /* Patch knows the DMA buffer's CPU address for certain: keep it for SubmitCommand */
    Priv = (W64_DMA_PRIV *)p->pDmaBufferPrivateData;
    if (Priv != NULL && p->DmaBufferPrivateDataSize >= sizeof(*Priv) && Priv->Magic == W64_MAGIC_PRIV) {
        if (Priv->Base != (PUCHAR)p->pDmaBuffer) {
            TRACE_FEW("PBAS", Priv->Base, p->pDmaBuffer);
        }
        Priv->Base = (PUCHAR)p->pDmaBuffer;
        Priv->Size = p->DmaBufferSize;
    }
    P = (PUCHAR)p->pDmaBuffer + p->DmaBufferSubmissionStartOffset;
    End = (PUCHAR)p->pDmaBuffer + p->DmaBufferSubmissionEndOffset;
    while ((SIZE_T)(End - P) >= sizeof(W64_PKT_HDR)) {
        W64_PKT_HDR *H = (W64_PKT_HDR *)P;

        if (H->Magic != W64_MAGIC_PACKET || H->Size < sizeof(W64_PKT_HDR) || H->Size > (SIZE_T)(End - P) ||
            (H->Size & 7) != 0) {
            TRACE_FEW("WPKX", H->Magic, __LINE__);
            break;
        }
        if ((H->Op == W64_OP_BLT || H->Op == W64_OP_FILL) && H->Size >= W64_PKT_PRESENT_SIZE(0)) {
            W64_PKT_PRESENT *Pkt = (W64_PKT_PRESENT *)H;
            if (p->pAllocationList != NULL && Pkt->DstIdx < p->AllocationListSize) {
                Pkt->DstSeg = p->pAllocationList[Pkt->DstIdx].SegmentId;
                Pkt->DstAddr = p->pAllocationList[Pkt->DstIdx].PhysicalAddress.QuadPart;
            }
            if (H->Op == W64_OP_BLT && p->pAllocationList != NULL && Pkt->SrcIdx < p->AllocationListSize) {
                Pkt->SrcSeg = p->pAllocationList[Pkt->SrcIdx].SegmentId;
                Pkt->SrcAddr = p->pAllocationList[Pkt->SrcIdx].PhysicalAddress.QuadPart;
            }
        }
        P += H->Size;
    }
    return STATUS_SUCCESS;
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* scheduling                                                                                                       */

static NTSTATUS APIENTRY W64SubmitCommand(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_SUBMITCOMMAND pSubmitCommand)
{
    PWOA64_DISPLAY Dev = (PWOA64_DISPLAY)hAdapter;
    const DXGKARG_SUBMITCOMMAND *p = pSubmitCommand;
    W64_FULL *F = Dev->Full;
    W64_SUBMISSION S;
    KIRQL OldIrql;
    BOOLEAN Full;

    if (p == NULL || F == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    TRACE_FEW("SUBM", p->SubmissionFenceId | ((ULONG64)p->Flags.Value << 32),
              ((ULONG64)p->DmaBufferSubmissionStartOffset << 32) | p->DmaBufferSubmissionEndOffset);
    S.Base = NULL;
    S.Start = p->DmaBufferSubmissionStartOffset;
    S.End = p->DmaBufferSubmissionEndOffset;
    S.Fence = p->SubmissionFenceId;
    S.Flags = p->Flags.Value;
    if (S.End > S.Start) {
        const W64_DMA_PRIV *Priv = (const W64_DMA_PRIV *)p->pDmaBufferPrivateData;
        if (Priv != NULL && p->DmaBufferPrivateDataSize >= sizeof(*Priv) && Priv->Magic == W64_MAGIC_PRIV &&
            Priv->Base != NULL && S.End <= Priv->Size && (S.Start & 7) == 0) {
            S.Base = Priv->Base;
        } else {
            /* nothing we can execute: the fence still completes */
            TRACE_FEW("SUBX", S.Fence, __LINE__);
        }
    }

    KeAcquireSpinLock(&F->QueueLock, &OldIrql);
    Full = (F->Count == W64_RING);
    if (!Full) {
        F->Ring[(F->Head + F->Count) % W64_RING] = S;
        F->Count++;
        InterlockedExchange(&F->LastSubmitted, (LONG)S.Fence);
    }
    KeReleaseSpinLock(&F->QueueLock, OldIrql);
    if (Full) {
        TRACE_FEW("SUBX", S.Fence, __LINE__);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    InterlockedIncrement(&F->Cnt.Submit);
    KeSetEvent(&F->WorkEvent, 0, FALSE);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY W64PreemptCommand(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_PREEMPTCOMMAND pPreemptCommand)
{
    PWOA64_DISPLAY Dev = (PWOA64_DISPLAY)hAdapter;
    W64_FULL *F = Dev->Full;
    KIRQL OldIrql;

    if (pPreemptCommand == NULL || F == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    TRACE_FEW("PREE", pPreemptCommand->PreemptionFenceId, pPreemptCommand->NodeOrdinal);
    KeAcquireSpinLock(&F->QueueLock, &OldIrql);
    F->Preempt = *pPreemptCommand;
    F->PreemptPending = TRUE;
    KeReleaseSpinLock(&F->QueueLock, OldIrql);
    InterlockedIncrement(&F->Cnt.Preempt);
    KeSetEvent(&F->WorkEvent, 0, FALSE);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY W64QueryCurrentFence(IN_CONST_HANDLE hAdapter, INOUT_PDXGKARG_QUERYCURRENTFENCE pCurrentFence)
{
    PWOA64_DISPLAY Dev = (PWOA64_DISPLAY)hAdapter;

    if (pCurrentFence == NULL || Dev->Full == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    pCurrentFence->CurrentFence = (UINT)Dev->Full->LastCompleted;
    TRACE_FEW("QCFN", pCurrentFence->CurrentFence, 0);
    return STATUS_SUCCESS;
}

/* drop every queued submission and treat everything submitted as done (TDR); waits for a running packet */
static VOID DrainQueue(W64_FULL *F)
{
    KIRQL OldIrql;

    ExAcquireFastMutex(&F->ExecMutex);
    KeAcquireSpinLock(&F->QueueLock, &OldIrql);
    F->Count = 0;
    F->Head = 0;
    F->PreemptPending = FALSE;
    InterlockedExchange(&F->LastCompleted, F->LastSubmitted);
    KeReleaseSpinLock(&F->QueueLock, OldIrql);
    ExReleaseFastMutex(&F->ExecMutex);
    InterlockedIncrement(&F->Cnt.Reset);
}

static NTSTATUS APIENTRY W64ResetFromTimeout(IN_CONST_HANDLE hAdapter)
{
    PWOA64_DISPLAY Dev = (PWOA64_DISPLAY)hAdapter;

    if (Dev->Full == NULL) {
        return STATUS_SUCCESS;
    }
    TRACE_FEW("RSTO", Dev->Full->LastSubmitted, Dev->Full->LastCompleted);
    DrainQueue(Dev->Full);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY W64RestartFromTimeout(IN_CONST_HANDLE hAdapter)
{
    UNREFERENCED_PARAMETER(hAdapter);
    TRACE_FEW("RSTR", 0, 0);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY W64CollectDbgInfo(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_COLLECTDBGINFO pCollectDbgInfo)
{
    PWOA64_DISPLAY Dev = (PWOA64_DISPLAY)hAdapter;

    if (pCollectDbgInfo == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    TRACE_FEW("CDBG", pCollectDbgInfo->Reason, pCollectDbgInfo->BufferSize);
    if (Dev->Full != NULL && pCollectDbgInfo->pBuffer != NULL && pCollectDbgInfo->BufferSize >= sizeof(gWddmDiag)) {
        gWddmDiag[8] = ((ULONG64)(ULONG)Dev->Full->LastCompleted << 32) | (ULONG)Dev->Full->LastSubmitted;
        RtlCopyMemory(pCollectDbgInfo->pBuffer, (const VOID *)gWddmDiag, sizeof(gWddmDiag));
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY W64QueryDependentEngineGroup(IN_CONST_HANDLE hAdapter,
    INOUT_DXGKARG_QUERYDEPENDENTENGINEGROUP pQueryDependentEngineGroup)
{
    UNREFERENCED_PARAMETER(hAdapter);

    if (pQueryDependentEngineGroup == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    TRACE_FEW("QDEG", pQueryDependentEngineGroup->NodeOrdinal, pQueryDependentEngineGroup->EngineOrdinal);
    pQueryDependentEngineGroup->DependentNodeOrdinalMask = 1;
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY W64QueryEngineStatus(IN_CONST_HANDLE hAdapter,
                                              INOUT_PDXGKARG_QUERYENGINESTATUS pQueryEngineStatus)
{
    UNREFERENCED_PARAMETER(hAdapter);

    if (pQueryEngineStatus == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    TRACE_FEW("QENS", pQueryEngineStatus->NodeOrdinal, pQueryEngineStatus->EngineOrdinal);
    pQueryEngineStatus->EngineStatus.Value = 0;
    pQueryEngineStatus->EngineStatus.Responsive = 1;
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY W64ResetEngine(IN_CONST_HANDLE hAdapter, INOUT_PDXGKARG_RESETENGINE pResetEngine)
{
    PWOA64_DISPLAY Dev = (PWOA64_DISPLAY)hAdapter;

    if (pResetEngine == NULL || Dev->Full == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    pResetEngine->LastAbortedFenceId = (UINT)Dev->Full->LastSubmitted;
    TRACE_FEW("RSEN", pResetEngine->NodeOrdinal, pResetEngine->LastAbortedFenceId);
    DrainQueue(Dev->Full);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY W64Escape(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_ESCAPE pEscape)
{
    UNREFERENCED_PARAMETER(hAdapter);
    TRACE_FEW("ESCP", pEscape != NULL ? pEscape->PrivateDriverDataSize : 0, pEscape != NULL ? pEscape->Flags.Value : 0);
    return STATUS_NOT_SUPPORTED;
}

/* no user-mode driver, so no command buffer can be ours: refuse without touching anything */
static NTSTATUS APIENTRY W64Render(IN_CONST_HANDLE hContext, INOUT_PDXGKARG_RENDER pRender)
{
    UNREFERENCED_PARAMETER(hContext);
    TRACE_FEW("REND", pRender != NULL ? pRender->CommandLength : 0, pRender != NULL ? pRender->DmaSize : 0);
    return STATUS_INVALID_PARAMETER;
}

static NTSTATUS APIENTRY W64RenderKm(IN_CONST_HANDLE hContext, INOUT_PDXGKARG_RENDER pRender)
{
    UNREFERENCED_PARAMETER(hContext);
    TRACE_FEW("RNKM", pRender != NULL ? pRender->CommandLength : 0, 0);
    return STATUS_NOT_SUPPORTED;
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* display                                                                                                          */

static NTSTATUS APIENTRY W64ControlInterrupt(IN_CONST_HANDLE hAdapter, IN_CONST_DXGK_INTERRUPT_TYPE InterruptType,
                                             IN_BOOLEAN EnableInterrupt)
{
    PWOA64_DISPLAY Dev = (PWOA64_DISPLAY)hAdapter;
    W64_FULL *F = Dev->Full;

    TRACE_FEW("CINT", InterruptType, EnableInterrupt);
    if (InterruptType != DXGK_INTERRUPT_CRTC_VSYNC) {
        return STATUS_NOT_SUPPORTED;
    }
    if (F == NULL || F->Timer == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (EnableInterrupt) {
        InterlockedExchange(&F->VsyncOn, 1);
        (VOID)ExSetTimer(F->Timer, -W64_VSYNC_PERIOD, W64_VSYNC_PERIOD, NULL);
    } else {
        InterlockedExchange(&F->VsyncOn, 0);
        (VOID)ExCancelTimer(F->Timer, NULL);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY W64GetScanLine(IN_CONST_HANDLE hAdapter, INOUT_PDXGKARG_GETSCANLINE pGetScanLine)
{
    PWOA64_DISPLAY Dev = (PWOA64_DISPLAY)hAdapter;
    ULONG Total;
    ULONG64 Pos;

    if (pGetScanLine == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (pGetScanLine->VidPnTargetId != 0) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET;
    }
    /* the timer runs on interrupt time: the frame position from it, the last ~5 % of the frame as vertical blank */
    Total = Dev->DeskHeight + Dev->DeskHeight / 19 + 1;
    Pos = KeQueryInterruptTime() % (ULONG64)W64_VSYNC_PERIOD;
    pGetScanLine->ScanLine = (UINT)(Pos * Total / (ULONG64)W64_VSYNC_PERIOD);
    pGetScanLine->InVerticalBlank = pGetScanLine->ScanLine >= Dev->DeskHeight;
    TRACE_FEW("GSCN", pGetScanLine->VidPnTargetId, pGetScanLine->ScanLine);
    return STATUS_SUCCESS;
}

/* at any IRQL up to DIRQL (FlipOnVSyncMmIo): record, wake the worker through a DPC, nothing else */
static NTSTATUS APIENTRY W64SetVidPnSourceAddress(IN_CONST_HANDLE hAdapter,
                                                  IN_CONST_PDXGKARG_SETVIDPNSOURCEADDRESS pSetVidPnSourceAddress)
{
    PWOA64_DISPLAY Dev = (PWOA64_DISPLAY)hAdapter;
    const DXGKARG_SETVIDPNSOURCEADDRESS *p = pSetVidPnSourceAddress;
    W64_FULL *F = Dev->Full;
    const W64_ALLOC *A;

    if (p == NULL || F == NULL || p->VidPnSourceId != 0) {
        return STATUS_INVALID_PARAMETER;
    }
    /* the per-device handle OpenAllocation returned (non-paged, as everything this routine touches) */
    A = AllocFromListEntry(p->hAllocation);

    InterlockedIncrement(&F->ScanSeq);
    F->Pending.Seg = p->PrimarySegment;
    F->Pending.Addr = p->PrimaryAddress.QuadPart;
    F->Pending.Flags = p->Flags.Value;
    F->Pending.Valid = (A != NULL);
    if (A != NULL) {
        F->Pending.Surf = A->Info.Surf;
    } else {
        RtlZeroMemory(&F->Pending.Surf, sizeof(F->Pending.Surf));
    }
    F->Pending.Gen++;
    InterlockedIncrement(&F->ScanSeq);

    if (p->Flags.ModeChange) {
        /* nothing to wait for: the new primary is what the vsync reports from now on */
        InterlockedExchange64((volatile LONG64 *)&F->Displayed, p->PrimaryAddress.QuadPart);
    } else {
        InterlockedIncrement(&F->Cnt.Sva);
    }
    (VOID)KeInsertQueueDpc(&F->WakeDpc, NULL, NULL);
    TRACE_FEW("SVSA", ((ULONG64)p->Flags.Value << 32) | p->PrimarySegment, p->PrimaryAddress.QuadPart);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY W64SetPalette(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_SETPALETTE pSetPalette)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pSetPalette);
    TRACE_FEW("SPAL", 0, 0);
    return STATUS_NOT_SUPPORTED;
}

/* ---------------------------------------------------------------------------------------------------------------- */

/* the full mode's own DDIs; Woa64Display.c fills in the ones both modes share */
VOID Woa64FullFillInit(PDRIVER_INITIALIZATION_DATA Init)
{
    Init->DxgkDdiNotifyAcpiEvent = W64NotifyAcpiEvent;
    Init->DxgkDdiCreateDevice = W64CreateDevice;
    Init->DxgkDdiDestroyDevice = W64DestroyDevice;
    Init->DxgkDdiCreateAllocation = W64CreateAllocation;
    Init->DxgkDdiDestroyAllocation = W64DestroyAllocation;
    Init->DxgkDdiDescribeAllocation = W64DescribeAllocation;
    Init->DxgkDdiGetStandardAllocationDriverData = W64GetStandardAllocationDriverData;
    Init->DxgkDdiOpenAllocation = W64OpenAllocation;
    Init->DxgkDdiCloseAllocation = W64CloseAllocation;
    Init->DxgkDdiCreateContext = W64CreateContext;
    Init->DxgkDdiDestroyContext = W64DestroyContext;
    Init->DxgkDdiGetNodeMetadata = W64GetNodeMetadata;
    Init->DxgkDdiBuildPagingBuffer = W64BuildPagingBuffer;
    Init->DxgkDdiPresent = W64Present;
    Init->DxgkDdiPatch = W64Patch;
    Init->DxgkDdiSubmitCommand = W64SubmitCommand;
    Init->DxgkDdiPreemptCommand = W64PreemptCommand;
    Init->DxgkDdiQueryCurrentFence = W64QueryCurrentFence;
    Init->DxgkDdiResetFromTimeout = W64ResetFromTimeout;
    Init->DxgkDdiRestartFromTimeout = W64RestartFromTimeout;
    Init->DxgkDdiCollectDbgInfo = W64CollectDbgInfo;
    Init->DxgkDdiQueryDependentEngineGroup = W64QueryDependentEngineGroup;
    Init->DxgkDdiQueryEngineStatus = W64QueryEngineStatus;
    Init->DxgkDdiResetEngine = W64ResetEngine;
    Init->DxgkDdiEscape = W64Escape;
    Init->DxgkDdiRender = W64Render;
    Init->DxgkDdiRenderKm = W64RenderKm;
    Init->DxgkDdiControlInterrupt = W64ControlInterrupt;
    Init->DxgkDdiGetScanLine = W64GetScanLine;
    Init->DxgkDdiSetVidPnSourceAddress = W64SetVidPnSourceAddress;
    Init->DxgkDdiSetPalette = W64SetPalette;
}

/*
 * Woa64Wddm.c: the full WDDM miniport mode of Woa64Display (service value Parameters\FullWddm = 1).
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * No GPU: everything dxgkrnl needs so that CPU-side presents reach the panel, and the kernel half of the protocol of
 * the system's software rasterizer UMD (d3d10warp.dll, named in the INF), so that D3D10/11 (dwm.exe) renders on the
 * CPU into our allocations. The protocol is described in re\gpu\warpkm\PROTOCOL.md (WDDM 1.3 variant only).
 *
 * - Memory: segment 1 is an aperture (DMA and paging buffers, surfaces wrapping system memory: GDI's EXISTINGSYSMEM
 *   and cross-adapter surfaces, and every allocation the UMD creates); its "page table" is an array of PFNs filled by
 *   the paging MAP/UNMAP_APERTURE_SEGMENT operations. Segment 2 is CPU-visible "video memory": a physically contiguous
 *   carve-out allocated at AddDevice (128 MiB, halved on failure down to 32 MiB). Primary, shadow, staging and the
 *   other GDI surfaces live there, so the CPU reaches any of them at CarveVa + segment address.
 * - UMD protocol: escapes register the UMD's command buffer and answer its probes; Render turns its "wait for my CPU
 *   rendering" command into a SYNC packet: the worker signals the UMD's start event, then waits (in slices, bounded)
 *   for its finish event before anything later on the timeline runs. A redirected blt whose command buffer carries
 *   the UMD's present header is answered with the present data and becomes a SYNC packet too (the UMD copies).
 *   Event objects live in a fixed slot table (SyncLock), never in DMA buffers: a packet names a slot and its id.
 * - Scheduling: one engine a node. Present/BuildPagingBuffer write our own packets into the DMA buffer; Patch
 *   fills in segment addresses; SubmitCommand (DISPATCH_LEVEL) only queues on the submission's node; a system thread
 *   a node executes its packets on the CPU, then reports DMA_COMPLETED in that node's submission order
 *   (DxgkCbSynchronizeExecution -> DxgkCbNotifyInterrupt -> DxgkCbQueueDpc; our DpcRoutine calls DxgkCbNotifyDpc).
 *   Parameters\SchedConfig W64_SCHED_NODES: several nodes, as the system's software adapter has them. The
 *   rasterizer's UMD asks escape 1 for its node before it makes its context: dwm's devices get node 0, every other
 *   process's devices one of the others (round robin). A SYNC that waits 100 ms for a slow app's CPU work then holds
 *   only that app's node; dwm's packets and the paging buffers (PagingNode 0) run on, and the scheduler's
 *   preemption requests for node 0 are answered at once. Without it: one node, as before.
 * - Display: FlipOnVSyncMmIo. SetVidPnSourceAddress (any IRQL up to DIRQL) only records the new primary; the worker
 *   copies the whole primary to the framebuffer (CopyRect/ScaleRect of Woa64Display.c) and then marks it displayed.
 *   A 60 Hz high-resolution timer, running while dxgkrnl enables CRTC_VSYNC, reports the displayed address. Blts
 *   into the displayed primary are copied to the framebuffer rectangle by rectangle.
 *
 * Nothing in this file is pageable: SubmitCommand, PreemptCommand, SetVidPnSourceAddress, the timer, the DPC and the
 * notify routine run at DISPATCH_LEVEL or above. Lock order: a node's ExecMutex (worker, reset) before its QueueLock
 * and before ScanLock (the scanout: ProcessScanout, and a blt into the displayed primary); FakeIsrLock and SyncLock
 * are taken alone. Nothing allocates at raised IRQL. User memory (the UMD's command buffer and present
 * data) is touched only in the calling process (checked), probed, under __try.
 *
 * Trace tags (TRACE_FEW = first 4 calls of the site, TRACE_ONCE = first call):
 *
 *   Registration / start (Woa64Display.c and here)
 *   FWDM  FullWddm, UmdConfig<<32 | WddmCaps (DriverEntry) FINI  DxgkInitialize status, interface version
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
 *   PRDN  preemption reported: PreemptionFenceId, last completed fence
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
 *   CNT4  Render<<32 | Escape, UmPresent<<32 | Sync
 *   CNT5  SyncTimeout<<32 | SyncDropped, slots in use<<32 | live UMD allocations
 *
 *   Software rasterizer UMD protocol (first 4 of each, unless said otherwise)
 *   QUMP  QueryAdapterInfo UMDRIVERPRIVATE: OutputDataSize, version answered
 *   ESC0  escape 0 (register command buffer): buffer, size<<32 | status    ESCK  escape 0 keep-alive (refused), once
 *   ESC1  escape 1 (preferred node): size, status                         ESC3  escape 3 (revision): size, status
 *   ESC4  escape 4 (context command buffer): buffer, size<<32 | status
 *   ESCW  escape code of the WDDM2 protocol (refused): code, size; once per site
 *   ESCU  unknown escape code, first time each (up to 16): code, size<<32 | flags
 *   CUMA  CreateAllocation from UMD data: W<<32 | H, Flags<<32 | DXGI format
 *   CUMX  UMD allocation data refused: reason, line
 *   RSYN  Render SYNC: start<<1 | finish present, slot<<32 | status     ROPF  Render OPFE (no events): handle, 0
 *   RNDU  unknown Render command, first time each (up to 16): magic, CommandLength
 *   RNDX  Render refused: status, line
 *   UPRS  present answered for the UMD (redirected blt): SubRectCnt, slot<<32 | status
 *   UPRN  present header seen but not answered (kernel blt instead): reason, line
 *   WSYN  SYNC executed: slot<<32 | id, waited ms<<32 | outcome (0 finished, 1 timeout, 2 process exiting, 3 abort)
 *   WSYS  stale SYNC packet (slot reused or dropped): slot, id
 *   SYFL  sync slot table full: device, 0 (once)
 *   SYDR  slots dropped without execution (device destroyed, reset): count, 0
 *
 *   Our own user-mode driver's census (Woa64GpuUmd.dll, ..\Woa64Gpu\umd\w64umd_esc.h): the latest snapshot of each
 *   process (up to W64_UMD_PROCS) is kept and traced W64_UMD_DUMP1_S after the worker started, dwm.exe first; all of
 *   these come out of a budget of their own (W64_UMD_TRACES). Slots: 0x000 + device table entry, 0x100 + DXGI table
 *   entry, 0x180 + adapter function, 0x185 OpenAdapter10_2.
 *   UMDH  first census of a process: process name, DevInterface<<32 | DevVersion
 *   UMDV  ... Versions[0] (GetSupportedVersions), NumVersions<<48 | NumCaps<<32 | Flags
 *   UMDX  census refused: reason, size
 *   UMP0  process name, TotalCalls
 *   UMP1  DevInterface<<32 | DevVersion, Devices<<48 | DevicesDestroyed<<32 | NumEntries<<16 | Flags
 *   UMP2  Sends<<32 | censuses received, DevTableSlots<<48 | NullDevSlots<<32 | DxgiTableSlots<<16 | NullDxgiSlots
 *   UMSC  four entries (slot<<22 | count): e0<<32 | e1, e2<<32 | e3, until NumEntries
 *   UMOP  OpenInterface<<32 | OpenVersion, DevFlags<<32 | DevHr
 *   UMVR  Versions[0], Versions[1] (and [2], [3] when offered)
 *   UMCP  two GetCaps answers: Type<<56 | Ok<<48 | DataSize<<32 | first ULONG
 *   UMSQ  first calls of the process, eight slots: s0<<48 | s1<<32 | s2<<16 | s3, s4..s7
 *   UMT0  W64_UMD_DUMP2_S: process name, TotalCalls       UMT1  Sends<<32 | received, NumEntries<<16 | Flags
 *   Stage 2: at each dump the miniport writes every process's census and latest report (W64UMD_CHUNK escapes,
 *   reassembled per process) to \??\C:\Data\Woa64Umd-<dump>.bin (W64UMD_FILE; census.py --file decodes it), and
 *   then traces only UMP0 (UMT0/UMT1 at the second dump) and the report summary of each process; the details above
 *   (UMP1 .. UMSQ) only when the file could not be written.
 *   UMRS  process name, Draws<<32 | shaders compiled<<16 | distinct shaders
 *   UMRC  failed<<48 | pending<<32 | slowest compile ms<<16 | observer exceptions<<8 | report flags,
 *         complete reports<<32 | compile ms in all
 *   UMFW  file written: where (0 Data, 1 SystemRoot)<<40 | dump<<32 | NTSTATUS, bytes<<32 | processes
 *   UMDX  4: chunk escape of a bad size (refused): 4, size
 *   Stage 3 step A: dwm's replay job (W64UMD_ESC_REPLAY pieces) runs in Woa64Replay.c: RPL* tags, listed there.
 */

#include "Woa64Display.h"
#include "../Woa64Gpu/umd/w64umd_esc.h"
#include "../Woa64Gpu/umd/w64umd_report.h"
#include <ntstrsafe.h>

NTKERNELAPI PCHAR PsGetProcessImageFileName(_In_ PEPROCESS Process);
NTKERNELAPI NTSTATUS PsGetProcessExitStatus(_In_ PEPROCESS Process);
/* attaching to a process (ntifs.h is not included here): the state is the kernel's own, kept as storage */
typedef struct _W64_APC_STATE { ULONG64 Opaque[8]; } W64_APC_STATE;
NTKERNELAPI VOID KeStackAttachProcess(PEPROCESS Process, W64_APC_STATE *ApcState);
NTKERNELAPI VOID KeUnstackDetachProcess(W64_APC_STATE *ApcState);
/* ntifs.h, which a miniport does not include */
NTSYSAPI NTSTATUS NTAPI ZwAllocateVirtualMemory(_In_ HANDLE ProcessHandle, _Inout_ PVOID *BaseAddress,
                                                _In_ ULONG_PTR ZeroBits, _Inout_ PSIZE_T RegionSize,
                                                _In_ ULONG AllocationType, _In_ ULONG Protect);
NTSYSAPI NTSTATUS NTAPI ZwFreeVirtualMemory(_In_ HANDLE ProcessHandle, _Inout_ PVOID *BaseAddress,
                                            _Inout_ PSIZE_T RegionSize, _In_ ULONG FreeType);

#define W64_SEG_APERTURE        1u
#define W64_SEG_MEMORY          2u
/* not a segment of ours: memory the memory manager keeps in a segment of its own (WDDMv2, virtual addressing). It
   announces it as a map into "segment 0"; the address is then the kernel address the allocation is mapped at */
#define W64_SEG_SYSTEM          0x100u
#define W64_SEGSET_APERTURE     (1u << (W64_SEG_APERTURE - 1))
#define W64_SEGSET_MEMORY       (1u << (W64_SEG_MEMORY - 1))
#define W64_APERTURE_BASE       0xC0000000ULL           /* GPU logical base of the aperture: any constant */
#define W64_APERTURE_CPU        0xFFFFFFFE00000000ULL   /* never used, but a CPU-visible aperture needs one */
#define W64_APERTURE_SIZE       (1024u << 20)           /* every UMD surface lives here; 2 MiB of PFN table */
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
#define W64_OP_SYNC             5u      /* wait for the UMD's CPU work: signal a start event, wait for a finish event */

/*
 * The software rasterizer UMD's side of the wire (PROTOCOL.md). Command-buffer headers are FourCCs as dwords.
 */
#define W64_PAIRS               16u
#define W64_UM_VERSION2         0x2000u                 /* UMDRIVERPRIVATE on WDDMv2, with flags bit 0 */
#define W64_UM_PRIV2            0x118u                  /* what the UMD attaches to a submission there */
#define W64_UM_PRIV2_INDEX      0x100u
#define W64_UM_PRIV3            0x130u                  /* build 22000 on: no pairs, the events ride on the submission */
#define W64_UM_PRIV3_START      0x120u                  /* handle of the event to set when the wait's turn comes */
#define W64_UM_PRIV3_FINISH     0x128u                  /* handle of the event the UMD sets when its work is done */
#define W64_DMA_PRIV2           0x130u                  /* DMA private data size of every context on WDDMv2 */
#define W64_ESC_PAIRS           5u
#define W64_ESC_PAIRS_SIZE      0x130u
#define W64_ESC_FLIP_EVENTS     6u
#define W64_UM_VERSION          0x1300u                 /* UMDRIVERPRIVATE: speak the WDDM 1.3 protocol */
#define W64_UM_REVISION         2u
#define W64_UM_SYNC             TAG4('S', 'Y', 'N', 'C')
#define W64_UM_SYNC_ACK         TAG4('S', 'Y', 'A', 'K')
#define W64_UM_FLIP_EVENTS      TAG4('O', 'P', 'F', 'E')
#define W64_UM_PRESENT          TAG4('P', 'R', 'S', 'T')
#define W64_UM_PRESENT_ACK      TAG4('P', 'R', 'A', 'K')
#define W64_UM_SYNC_SIZE        0x18u
#define W64_UM_PRESENT_SIZE     0x20u
#define W64_UM_PDATA_MIN        0x130u                  /* present data: without / with the flags and colour */
#define W64_UM_PDATA_FULL       0x138u
#define W64_UM_PDATA_INLINE     16u                     /* rectangles stored in the present data itself */
#define W64_UM_MAX_RECTS        4096u
#define W64_UM_ALLOC_DATA_SIZE  0x60u
#define W64_UM_CMDBUF_MIN       0x40u
#define W64_UM_CMDBUF_MAX       (16u << 20)

/* escape codes (dword 0 of the escape data) and their sizes */
#define W64_ESC_REGISTER        0u      /* device command buffer; size 4 with no device: the UMD's keep-alive */
#define W64_ESC_REGISTER_SIZE   0x38u
#define W64_ESC_NODE            1u
#define W64_ESC_NODE_SIZE       0x10u
#define W64_ESC_REVISION        3u
#define W64_ESC_REVISION_SIZE   8u
#define W64_ESC_CTX_REGISTER    4u
#define W64_ESC_CTX_SIZE        0x20u
#define W64_ESC_CTX_REGISTER2   7u      /* build 22000 on */
#define W64_ESC_CTX2_SIZE       0x30u

/* allocation data flags the UMD (or a kernel standard allocation of that format) sets */
#define W64_UMF_KERNEL_PRIMARY  0x0001u
#define W64_UMF_PRIMARY         0x0010u
#define W64_UMF_ROTATED         0x0100u
#define W64_UMF_UNCACHED        0x0A00u

/* SYNC: slots, wait slices and limits */
#define W64_SYNC_SLOTS          256u
#define W64_SYNC_SLICE_MS       8u
#define W64_SYNC_LIMIT_MS       1000u   /* below dxgkrnl's 2 s TDR delay */
#define W64_SYNC_STALLED_MS     50u     /* for a process whose last wait timed out */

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

/* the software rasterizer UMD's allocation private data (0x60 bytes, PROTOCOL.md section 3) */
typedef struct _W64_UM_ALLOC_DATA {
    ULONG           Dimension;      /* 1 buffer, 2/3/4 texture 1D/2D/3D, 5 cube */
    ULONG           Width;
    ULONG           Height;
    ULONG           Depth;
    ULONG           DxgiFormat;
    ULONG           Pitch;          /* bytes, first subresource */
    ULONG           Size;           /* bytes, all subresources */
    ULONG           ArraySize;
    ULONG           MipLevels;
    ULONG           Usage;
    ULONG           BindFlags;
    ULONG           SampleCount;
    ULONG           SampleQuality;
    D3DDDI_RATIONAL Refresh;        /* primaries */
    ULONG           Rotation;       /* primaries */
    ULONG           VidPnSourceId;  /* primaries */
    ULONG           Reserved0;
    ULONG64         EventA;         /* UMD primaries: handles of two UMD events (unused here) */
    ULONG64         EventB;
    ULONG           Flags;          /* W64_UMF_* */
    ULONG           Reserved1;
} W64_UM_ALLOC_DATA;

C_ASSERT(sizeof(W64_UM_ALLOC_DATA) == W64_UM_ALLOC_DATA_SIZE);
C_ASSERT(FIELD_OFFSET(W64_UM_ALLOC_DATA, Refresh) == 0x34);
C_ASSERT(FIELD_OFFSET(W64_UM_ALLOC_DATA, EventA) == 0x48);
C_ASSERT(FIELD_OFFSET(W64_UM_ALLOC_DATA, Flags) == 0x58);
C_ASSERT(sizeof(W64_ALLOC_INFO) != W64_UM_ALLOC_DATA_SIZE);

#define W64_KIND_STANDARD       0u      /* described by GetStandardAllocationDriverData */
#define W64_KIND_UMD            1u      /* described by the UMD's allocation data */

typedef struct _W64_ALLOC {         /* DXGK_ALLOCATIONINFO.hAllocation */
    ULONG           Magic;
    ULONG           Kind;           /* W64_KIND_* */
    W64_ALLOC_INFO  Info;
    ULONG           UmFlags;        /* UMD kind: W64_UMF_* */
    ULONG           DxgiFormat;
    ULONG           Rotation;
    ULONG           Samples;
    BOOLEAN         Alpha8;         /* a plain 2D A8_UNORM texture (the replay reads it as 0, 0, 0, A pixels) */
    /* W64_SEG_SYSTEM: the mapping made when the memory manager announced the allocation's pages */
    LIST_ENTRY      SysLink;
    PMDL            SysMdl;
    PVOID           SysBase;
    PUCHAR          SysVa;
    SIZE_T          SysBytes;
    /* where MAP_APERTURE_SEGMENT last put the allocation's first page (0: nowhere). A context with virtual
       addressing is given no segment address with the allocations of a blt */
    volatile LONG64 ApAddr;
    /* step A2: its address in the memory segment (the carve-out) plus 1, 0: not there (or not known). Learnt from
       the allocation lists Patch sees and from the paging operations (FILL, TRANSFER) that put it there or take it
       away; Moves counts every change of where it is (any segment), so a reader can tell it moved under it */
    volatile LONG64 MemAt;
    volatile LONG   Moves;
} W64_ALLOC;

/* step A2: where an allocation is in the memory segment (Addr: the segment address; -1: not there) */
static VOID MemPlace(W64_ALLOC *A, LONGLONG Addr)
{
    LONG64 New = Addr < 0 ? 0 : Addr + 1;

    if (InterlockedExchange64(&A->MemAt, New) != New) {
        InterlockedIncrement(&A->Moves);
    }
}

typedef struct _W64_RESOURCE {      /* DXGKARG_CREATEALLOCATION.hResource */
    ULONG   Magic;
    ULONG   Reserved;
} W64_RESOURCE;

typedef struct _W64_DEVICE {
    ULONG           Magic;
    ULONG           Flags;
    PWOA64_DISPLAY  Dev;
    HANDLE          hRtDevice;
    PEPROCESS       Process;        /* referenced: the process the device belongs to */
    PUCHAR          CmdBuf;         /* the UMD's command buffer (user address in Process), from escape 0 */
    ULONG           CmdSize;
    ULONG           UmFlags;        /* escape 0 flags (bit 0: mobile core) */
} W64_DEVICE;

typedef struct _W64_OPENALLOC {     /* DXGK_OPENALLOCATIONINFO.hDeviceSpecificAllocation */
    ULONG           Magic;
    D3DKMT_HANDLE   hKmAllocation;
    W64_ALLOC      *Alloc;
    /* step A2: every open allocation in gOpenList, found by (process, kernel handle) */
    LIST_ENTRY      Link;
    PEPROCESS       Process;        /* the opening device's (a key only: never dereferenced) */
    struct _W64_FULL *Full;
} W64_OPENALLOC;

static LIST_ENTRY gOpenList = { &gOpenList, &gOpenList };
static KSPIN_LOCK gOpenLock;        /* all zero: a released spin lock */

typedef struct _W64_CONTEXT W64_CONTEXT;
struct _W64_CONTEXT {
    ULONG           Magic;
    ULONG           Flags;
    ULONG           Node;
    ULONG           Reserved;
    W64_DEVICE     *Device;
    PWOA64_DISPLAY  Dev;
    PUCHAR          CmdBuf;         /* escape 4: a command buffer of this context, preferred over the device's */
    ULONG           CmdSize;
    /* WDDMv2 protocol of the UMD (a context it made with CreateContextVirtual): the event pairs of escape 5, named
       by index in what it submits. Changed only with the worker held off (ExecMutex) */
    ULONG           UmVirtual;
    volatile LONG   Pairs;
    PKEVENT         Start[W64_PAIRS];
    PKEVENT         Finish[W64_PAIRS];
};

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

/* wait for the UMD: the events are in sync slot Slot while its Id still matches */
typedef struct _W64_PKT_SYNC {
    W64_PKT_HDR Hdr;
    ULONG       Slot;
    ULONG       Id;
} W64_PKT_SYNC;

C_ASSERT((sizeof(W64_PKT_SYNC) & 7) == 0);

typedef struct _W64_SYNC {
    ULONG       Id;                 /* 0 = free */
    ULONG       Reserved;
    W64_DEVICE *Owner;              /* compared only, never dereferenced from the table */
    PKEVENT     Start;              /* referenced, may be NULL */
    PKEVENT     Finish;             /* referenced, may be NULL */
    PEPROCESS   Process;            /* referenced */
} W64_SYNC;

/* the UMD's present header in its command buffer, and the present data it points to */
typedef struct _W64_UM_PRESENT_HDR {
    ULONG       Magic;
    ULONG       Size;
    ULONG64     StartEvent;
    ULONG64     FinishEvent;
    ULONG64     PresentData;        /* user address */
} W64_UM_PRESENT_HDR;

typedef struct _W64_UM_PRESENT_DATA {
    ULONG64     Rects;              /* user address of the rectangles */
    RECT        SrcRect;
    RECT        DstRect;
    ULONG       NumRects;
    RECT        Inline[W64_UM_PDATA_INLINE];
} W64_UM_PRESENT_DATA;

C_ASSERT(sizeof(W64_UM_PRESENT_HDR) == W64_UM_PRESENT_SIZE);
C_ASSERT(FIELD_OFFSET(W64_UM_PRESENT_DATA, NumRects) == 0x28);
C_ASSERT(FIELD_OFFSET(W64_UM_PRESENT_DATA, Inline) == 0x2C);
C_ASSERT(sizeof(W64_UM_PRESENT_DATA) <= W64_UM_PDATA_MIN);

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
    struct _W64_CONTEXT *Ctx;       /* not NULL: no packets, the UMD's wait with event pair Index of this context */
    ULONG   Index;
    PKEVENT EvStart;                /* either not NULL: the UMD's wait with events of this one submission (owned) */
    PKEVENT EvFinish;
    PEPROCESS EvProcess;            /* whose wait it is; compared and asked for its exit status only */
    LONGLONG Queued;                /* KeQueryPerformanceCounter at SubmitCommand (the display timers) */
} W64_SUBMISSION;

typedef struct _W64_SCANOUT {
    ULONG       Seg;
    ULONG       Gen;
    LONGLONG    Addr;
    LONGLONG    Report;
    ULONG       Flags;              /* DXGK_SETVIDPNSOURCEADDRESS_FLAGS */
    ULONG       Valid;              /* Surf comes from one of our allocations */
    ULONG       Reference;          /* step A1: the captured frame's flip, copied once (W64ReplayScanout) */
    W64_SURF    Surf;
    PVOID       Alloc;              /* the flip's allocation (W64_ALLOC; a key only) */
    LONGLONG    PresentQpc;         /* the display timers: its Present(flip), 0 not known */
    LONGLONG    SvaQpc;             /* its SetVidPnSourceAddress */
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
    volatile LONG Render;           /* Render calls that emitted a SYNC */
    volatile LONG Escape;           /* escapes answered successfully */
    volatile LONG UmPresent;        /* presents answered for the UMD */
    volatile LONG Sync;             /* SYNC packets executed */
    volatile LONG SyncTimeout;      /* waits given up: timeout, process exiting, abort */
    volatile LONG SyncDropped;      /* slots freed without execution */
    volatile LONG SyncSlots;        /* slots in use */
    volatile LONG UmAllocs;         /* live allocations described by the UMD */
} W64_COUNTERS;

#define W64_NCOUNTERS 18

#define W64_BANDS_MAX       8       /* threads of the full scanout copy, the scanout's own among them */
#define W64_NODES_MAX       6       /* nodes with W64_SCHED_NODES (W64_SCHED_NODES_OF: 2..6) */
#define W64_BLOCKS_MAX      2048u   /* 4-row blocks of the desktop whose content hash is kept (W64_SCHED_SKIP_SAME) */

/* one node: its queue and the worker that executes it */
typedef struct _W64_NODE {
    struct _W64_FULL   *F;
    ULONG               Ordinal;
    /* submissions: a ring under QueueLock */
    KSPIN_LOCK          QueueLock;
    W64_SUBMISSION      Ring[W64_RING];
    ULONG               Head;
    ULONG               Count;
    BOOLEAN             PreemptPending;
    DXGKARG_PREEMPTCOMMAND Preempt;
    LONGLONG            PreemptQpc;     /* the display timers: when it was asked */
    volatile LONG       LastSubmitted;
    volatile LONG       LastCompleted;
    FAST_MUTEX          ExecMutex;      /* held while one submission executes and completes */
    KEVENT              WorkEvent;
    PKTHREAD            Worker;
    volatile LONG       AbortWait;      /* reset/stop: give up the SYNC wait in progress */
    PEPROCESS           Stalled;        /* under ExecMutex, compared only: the process whose last wait timed out */
    PUCHAR              Scratch;        /* this worker's copy of a submission's packets */
} W64_NODE;

struct _W64_FULL {
    PWOA64_DISPLAY      Dev;
    volatile LONG       Started;

    /* segment 2 */
    PUCHAR              CarveVa;
    PHYSICAL_ADDRESS    CarvePhys;
    SIZE_T              CarveSize;

    /* segment 1: PFN of each aperture page, 0 = unmapped */
    PPFN_NUMBER         ApPfn;
    ULONG               ApCache;            /* MEMORY_CACHING_TYPE for CPU maps of aperture pages (probed) */
    BOOLEAN             ApProbed;
    ULONG               ApPages;

    /* the nodes (Nodes of them: 1, or W64_SCHED_NODES_OF with W64_SCHED_NODES), each with its queue and worker */
    W64_NODE            Node[W64_NODES_MAX];
    ULONG               Nodes;
    volatile LONG       NextNode;       /* escape 1: the next non-dwm process's node (round robin) */
    ULONG               Sched;          /* gSchedConfig as this adapter uses it */

    /* helpers of the full scanout copy: each copies one band of the picture (ScanoutBands) */
    struct _W64_BAND {
        struct _W64_FULL *F;
        PKTHREAD        Thread;
        KEVENT          Go, Done;
        const UCHAR     *Va;
        LONG            Pitch;
        RECT            R;
        BOOLEAN         Skip;           /* compare each block's hash with the panel's */
        ULONG           Calls, Redrawn; /* out: framebuffer copies made (PanelSeq steps), 4-row blocks redrawn */
    }                   Band[W64_BANDS_MAX - 1];
    ULONG               Bands;          /* threads of the copy, this one among them */
    volatile LONG       StopBands;
    volatile LONG       StopWorker;
    KDPC                WakeDpc;        /* SetVidPnSourceAddress may run at DIRQL: wake the scanout from a DPC */

    /* the scanout: on its own thread (W64_SCHED_SCAN_THREAD) or on the node workers', always under ScanLock */
    FAST_MUTEX          ScanLock;
    KEVENT              ScanEvent;
    PKTHREAD            ScanThread;
    /* W64_SCHED_SKIP_SAME: each 4-row block's content hash as the panel shows it; valid while PanelSeq is HashSeq */
    ULONG64            *BlockHash;
    LONG                HashSeq;
    BOOLEAN             HashValid;

    /* scanout: Pending is written by SetVidPnSourceAddress under the ScanSeq sequence count, read by the scanout */
    volatile LONG       ScanSeq;
    W64_SCANOUT         Pending;
    W64_SCANOUT         Cur;            /* the scanout only (ScanLock): what the framebuffer shows */
    volatile LONGLONG   Displayed;      /* segment address the vsync reports */
    volatile LONG       Repaint;

    /* vsync */
    PEX_TIMER           Timer;
    volatile LONG       VsyncOn;

    /* interrupt emulation when DxgkCbSynchronizeExecution cannot run our routine */
    KSPIN_LOCK          FakeIsrLock;

    W64_SURF            Committed;      /* the primary of the last CommitVidPn */

    /* UMD synchronisation: slots under SyncLock */
    KSPIN_LOCK          SyncLock;
    W64_SYNC            Sync[W64_SYNC_SLOTS];
    ULONG               SyncNextId;

    W64_COUNTERS        Cnt;
    LONG                Dumped[W64_NCOUNTERS];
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
    BOOLEAN Sys;                    /* holds gSysLock shared */
} W64_MAP;

/* W64_SEG_SYSTEM mappings: the list of allocations that have one; shared to use a mapping, exclusive to change one */
static ERESOURCE gSysLock;
static LIST_ENTRY gSysList;
static BOOLEAN gSysInit;

/* cut 1: the started adapter whose scanout worker puts a replay on the panel (W64Show) */
static W64_FULL *volatile gShowFull;
static volatile LONG gShowLastWhole;           /* cut 1: PanelSeq right after the last whole flip went to the panel */

/*
 * Counters for tooling, kept live (no HVC needed): magic "W64WDDM1", then Blt, Fill, Flip, Sva, Submit, Complete,
 * Vsync, LastCompleted<<32 | LastSubmitted, carve-out size, last notify fallback count.
 */
static volatile ULONG64 gWddmDiag[11] = { 0x314D444457343657ULL, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
static volatile LONG    gQaiSeen;
static volatile LONG    gGsatSeen[5];
static volatile LONG    gBpopSeen;
static volatile LONG    gEscSeen[16];   /* unknown escape codes already traced (code + 1) */
static volatile LONG    gRndSeen[16];   /* unknown Render magics already traced */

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

static volatile LONG gTraceMore = 600;
/* a compositor that keeps coming back: its 6th and 30th device open a window in which every call is traced */
static volatile LONG gDwmDevices;
static volatile LONG64 gTraceWindowEnd;

BOOLEAN W64TraceMore(VOID)
{
    const CHAR *Name;

    if (gTraceWindowEnd != 0 && KeQueryInterruptTime() < (ULONG64)gTraceWindowEnd) {
        return TRUE;
    }
    if (gTraceMore <= 0 || KeGetCurrentIrql() > APC_LEVEL) {
        return FALSE;
    }
    Name = PsGetProcessImageFileName(PsGetCurrentProcess());
    if (Name == NULL || (Name[0] == 'd' && Name[1] == 'w' && Name[2] == 'm') ||
        (Name[0] == 'S' && Name[1] == 'y' && Name[2] == 's') || (Name[0] == 'c' && Name[1] == 's' && Name[2] == 'r')) {
        return FALSE;
    }
    return InterlockedDecrement(&gTraceMore) >= 0;
}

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

/* ---------------------------------------------------------------------------------------------------------------- */
/* our user-mode driver's census and report (Woa64GpuUmd.dll): kept per process, written to a file and summarised in */
/* a few traces late in the boot (W64Worker)                                                                         */

#define W64_UMD_PROCS           8
#define W64_UMD_DUMP1_S         150     /* seconds after the worker started: the censuses */
#define W64_UMD_DUMP2_S         280     /* the totals again, before the monitor's planned reset */
#define W64_UMD_TRACES          200     /* every UM* trace together */
#define W64_UMD_NAME_DWM        0x6578652e6d7764ULL     /* "dwm.exe" */

typedef struct W64_UMD_PROC {
    HANDLE          Pid;
    ULONG64         Name;
    ULONG           Received;           /* censuses from this process; 0: free */
    W64UMD_CENSUS   C;
    /* the stage-2 report, in W64UMD_CHUNKs: Work fills up, then becomes Done (the latest complete one) */
    UCHAR          *Work, *Done;        /* W64UMD_REPORT_LIMIT bytes each, NonPagedPoolNx, never freed */
    ULONG           WorkGen, WorkAt, WorkTotal;
    ULONG           DoneBytes;
    ULONG           Reports, ChunkErrors;
} W64_UMD_PROC;

/* what the dump copies of a process (the census without the report buffers) */
typedef struct W64_UMD_SNAP {
    HANDLE          Pid;
    ULONG64         Name;
    ULONG           Received, Reports, ChunkErrors, DoneBytes;
    W64UMD_CENSUS   C;
    W64UMD_SUMMARY  Sum;
    ULONG           SumFlags;           /* report flags; MAXULONG: no report */
} W64_UMD_SNAP;

static W64_UMD_PROC     gUmd[W64_UMD_PROCS];
static KSPIN_LOCK       gUmdLock;       /* all zero: a released spin lock */
static volatile LONG    gUmdTraces = W64_UMD_TRACES;

static VOID UmdTrace(ULONG Tag, ULONG64 A, ULONG64 B)
{
    if (InterlockedDecrement(&gUmdTraces) >= 0) {
        Woa64Trace(Tag, A, B);
    }
}
#define UMD_TRACE(t, a, b) UmdTrace(TAG4(t[0], t[1], t[2], t[3]), (ULONG64)(a), (ULONG64)(b))

/* a piece of a process's report (W64UMD_ESC_CHUNK): appended in order; a report is complete at its Total */
static NTSTATUS EscUmdChunk(const DXGKARG_ESCAPE *p, ULONG Size, BOOLEAN User)
{
    W64UMD_CHUNK *C;
    HANDLE Pid = PsGetCurrentProcessId();
    ULONG64 Name = ProcessName8();
    UCHAR *Work = NULL, *Done = NULL;
    NTSTATUS Status = STATUS_SUCCESS;
    ULONG i, Bad = 0;
    KIRQL Irql;

    if (Size < sizeof(W64UMD_CHUNK) || Size > sizeof(W64UMD_CHUNK) + W64UMD_CHUNK_DATA) {
        UMD_TRACE("UMDX", 4, Size);
        return STATUS_INVALID_PARAMETER;
    }
    C = (W64UMD_CHUNK *)ExAllocatePool2 (POOL_FLAG_NON_PAGED, Size, 'U46W');
    if (C == NULL) {
        return STATUS_NO_MEMORY;
    }
    __try {
        if (User) {
            ProbeForRead(p->pPrivateDriverData, Size, sizeof(UCHAR));
        }
        RtlCopyMemory(C, p->pPrivateDriverData, Size);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ExFreePoolWithTag(C, 'U46W');
        return STATUS_INVALID_PARAMETER;
    }
    if (C->Size != Size || C->Length != Size - sizeof(*C) || C->Total > W64UMD_REPORT_LIMIT ||
        C->Offset > C->Total || C->Length > C->Total - C->Offset || C->Length == 0) {
        Bad = 5;
    }
    /* the buffers, allocated once per process outside the lock */
    for (;;) {
        BOOLEAN Need = FALSE;

        KeAcquireSpinLock(&gUmdLock, &Irql);
        for (i = 0; i < W64_UMD_PROCS; i++) {
            W64_UMD_PROC *P = &gUmd[i];
            if (P->Received == 0 || P->Pid != Pid || P->Name != Name) {
                continue;
            }
            if (P->Work == NULL && Work != NULL) {
                P->Work = Work;
                P->Done = Done;
                Work = Done = NULL;
            }
            if (P->Work == NULL) {
                Need = TRUE;
                break;
            }
            if (Bad == 0 && C->Offset == 0) {
                P->WorkGen = C->Generation;
                P->WorkAt = 0;
                P->WorkTotal = C->Total;
            }
            if (Bad != 0 || C->Generation != P->WorkGen || C->Offset != P->WorkAt || C->Total != P->WorkTotal) {
                P->ChunkErrors++;
                P->WorkAt = MAXULONG;           /* the rest of this report is refused */
                Status = STATUS_INVALID_PARAMETER;
                break;
            }
            RtlCopyMemory(P->Work + C->Offset, C + 1, C->Length);
            P->WorkAt += C->Length;
            if (P->WorkAt == P->WorkTotal) {
                UCHAR *t = P->Done;
                P->Done = P->Work;
                P->Work = t;
                P->DoneBytes = P->WorkTotal;
                P->WorkAt = MAXULONG;
                P->Reports++;
            }
            break;
        }
        KeReleaseSpinLock(&gUmdLock, Irql);
        if (!Need) {
            break;
        }
        Work = (UCHAR *)ExAllocatePool2 (POOL_FLAG_NON_PAGED, W64UMD_REPORT_LIMIT, 'U46W');
        Done = (UCHAR *)ExAllocatePool2 (POOL_FLAG_NON_PAGED, W64UMD_REPORT_LIMIT, 'U46W');
        if (Work == NULL || Done == NULL) {
            Status = STATUS_NO_MEMORY;
            break;
        }
    }
    if (Work != NULL) {
        ExFreePoolWithTag(Work, 'U46W');
    }
    if (Done != NULL) {
        ExFreePoolWithTag(Done, 'U46W');
    }
    ExFreePoolWithTag(C, 'U46W');
    return Status;          /* a process without a census yet: dropped silently (the census comes first) */
}

static NTSTATUS EscUmdSurface(const DXGKARG_ESCAPE *p, ULONG Size, BOOLEAN User);     /* step A2, below */

/* escape W64UMD_ESC_CODE (PASSIVE_LEVEL, the sending process): keep the snapshot; nothing is written back */
static NTSTATUS EscUmdCensus(const DXGKARG_ESCAPE *p, ULONG Size, BOOLEAN User)
{
    W64UMD_CENSUS *C;
    HANDLE Pid = PsGetCurrentProcessId();
    ULONG64 Name = ProcessName8();
    ULONG i, Slot = MAXULONG;
    BOOLEAN First = FALSE;
    KIRQL Irql;

    if (Size >= 2 * sizeof(ULONG)) {         /* the first ULONG is W64UMD_ESC_CODE (the dispatcher's check) */
        ULONG Version = 0;
        __try {
            if (User) {
                ProbeForRead(p->pPrivateDriverData, 2 * sizeof(ULONG), sizeof(UCHAR));
            }
            Version = ((const ULONG *)p->pPrivateDriverData)[1];
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return STATUS_INVALID_PARAMETER;
        }
        if (Version == W64UMD_ESC_CHUNK) {
            return EscUmdChunk(p, Size, User);
        }
        if (Version == W64UMD_ESC_REPLAY) {
            return W64ReplayEscape(p, Size, User, ProcessName8());     /* stage 3 step A (Woa64Replay.c) */
        }
        if (Version == W64UMD_ESC_MARK) {
            return W64ReplayMark(p, Size, User, ProcessName8());       /* step A1's reference */
        }
        if (Version == W64UMD_ESC_SURFACE) {
            return EscUmdSurface(p, Size, User);                        /* step A2 */
        }
        if (Version == W64UMD_ESC_JOB) {
            return W64ReplayJob(p, Size, User, ProcessName8());        /* step B0 */
        }
    }
    if (Size != sizeof(W64UMD_CENSUS)) {
        UMD_TRACE("UMDX", 1, Size);
        return STATUS_INVALID_PARAMETER;
    }
    C = (W64UMD_CENSUS *)ExAllocatePool2 (POOL_FLAG_NON_PAGED, sizeof(*C), 'U46W');
    if (C == NULL) {
        return STATUS_NO_MEMORY;
    }
    __try {
        if (User) {
            ProbeForRead(p->pPrivateDriverData, Size, sizeof(UCHAR));
        }
        RtlCopyMemory(C, p->pPrivateDriverData, sizeof(*C));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ExFreePoolWithTag(C, 'U46W');
        UMD_TRACE("UMDX", 2, Size);
        return STATUS_INVALID_PARAMETER;
    }
    if (C->Version != W64UMD_ESC_VERSION || C->Size != Size || C->NumEntries > W64UMD_MAX_ENTRIES ||
        C->NumSeq > W64UMD_MAX_SEQ || C->NumCaps > W64UMD_MAX_CAPS) {
        UMD_TRACE("UMDX", 3, ((ULONG64)C->Version << 32) | C->NumEntries);
        ExFreePoolWithTag(C, 'U46W');
        return STATUS_INVALID_PARAMETER;
    }
    KeAcquireSpinLock(&gUmdLock, &Irql);
    for (i = 0; i < W64_UMD_PROCS && Slot == MAXULONG; i++) {
        if (gUmd[i].Received != 0 && gUmd[i].Pid == Pid && gUmd[i].Name == Name) {
            Slot = i;
        }
    }
    for (i = 0; i < W64_UMD_PROCS && Slot == MAXULONG; i++) {
        if (gUmd[i].Received == 0) {
            Slot = i;
            First = TRUE;
            gUmd[i].Pid = Pid;
            gUmd[i].Name = Name;
        }
    }
    if (Slot != MAXULONG) {
        gUmd[Slot].Received++;
        RtlCopyMemory(&gUmd[Slot].C, C, sizeof(*C));
    }
    KeReleaseSpinLock(&gUmdLock, Irql);
    if (First) {
        UMD_TRACE("UMDH", Name, ((ULONG64)C->DevInterface << 32) | C->DevVersion);
        UMD_TRACE("UMDV", C->Versions[0],
                  ((ULONG64)C->NumVersions << 48) | ((ULONG64)C->NumCaps << 32) | C->Flags);
    }
    ExFreePoolWithTag(C, 'U46W');
    return STATUS_SUCCESS;
}

static ULONG64 UmdCap(const W64UMD_CAP *Cap)
{
    return ((ULONG64)Cap->Type << 56) | ((ULONG64)Cap->Ok << 48) | ((ULONG64)Cap->DataSize << 32) | Cap->Value;
}

/* the summary of a process's latest report (under gUmdLock); returns the report's flags, MAXULONG: none */
static ULONG UmdSummary(const W64_UMD_PROC *P, W64UMD_SUMMARY *Sum)
{
    const W64UMD_REPORT *R = (const W64UMD_REPORT *)P->Done;
    const W64UMD_SECTION *S;

    if (R == NULL || P->DoneBytes < sizeof(*R) + sizeof(*S) + sizeof(*Sum) || R->Magic != W64UMD_REPORT_MAGIC ||
        R->Version != W64UMD_REPORT_VERSION) {
        return MAXULONG;
    }
    S = (const W64UMD_SECTION *)(R + 1);        /* the summary is always the first section */
    if (S->Type != W64UMD_S_SUMMARY || S->Count != 1 || S->Bytes != sizeof(*Sum)) {
        return MAXULONG;
    }
    RtlCopyMemory(Sum, S + 1, sizeof(*Sum));
    return R->Flags;
}

/* zlib's CRC-32 */
static ULONG UmdCrc32(ULONG Crc, const UCHAR *p, SIZE_T n)
{
    ULONG k;

    Crc = ~Crc;
    while (n--) {
        Crc ^= *p++;
        for (k = 0; k < 8; k++) {
            Crc = (Crc >> 1) ^ (0xEDB88320u & (0u - (Crc & 1)));
        }
    }
    return ~Crc;
}

/* Data's root (C:\Data on the phone), else the Windows directory; *Where: 0 Data, 1 SystemRoot */
static NTSTATUS UmdWriteFile(ULONG Dump, const VOID *Data, ULONG Size, ULONG *Where)
{
    static const WCHAR *const Paths[2][2] = {
        { L"\\??\\C:\\Data\\Woa64Umd-1.bin", L"\\SystemRoot\\Woa64Umd-1.bin" },
        { L"\\??\\C:\\Data\\Woa64Umd-2.bin", L"\\SystemRoot\\Woa64Umd-2.bin" },
    };
    UNICODE_STRING U;
    OBJECT_ATTRIBUTES Oa;
    IO_STATUS_BLOCK Io;
    HANDLE h;
    NTSTATUS Status = STATUS_UNSUCCESSFUL;
    ULONG i;

    for (i = 0; i < 2; i++) {
        *Where = i;
        RtlInitUnicodeString(&U, Paths[Dump == 2][i]);
        InitializeObjectAttributes(&Oa, &U, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
        Status = ZwCreateFile(&h, GENERIC_WRITE | SYNCHRONIZE, &Oa, &Io, NULL, FILE_ATTRIBUTE_NORMAL, 0,
                              FILE_OVERWRITE_IF, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE |
                              FILE_WRITE_THROUGH, NULL, 0);
        if (!NT_SUCCESS(Status)) {
            continue;
        }
        Status = ZwWriteFile(h, NULL, NULL, NULL, &Io, (PVOID)Data, Size, NULL, NULL);
        if (NT_SUCCESS(Status) && Io.Information != Size) {
            Status = STATUS_DISK_FULL;
        }
        ZwClose(h);
        if (NT_SUCCESS(Status)) {
            break;
        }
    }
    return Status;
}

/* W64UMD_FILE: every process's census and latest report (the worker, PASSIVE_LEVEL); traces UMFW */
static BOOLEAN UmdFile(ULONG Dump)
{
    const ULONG Max = sizeof(W64UMD_FILE) + W64_UMD_PROCS * (sizeof(W64UMD_FILE_PROC) + sizeof(W64UMD_CENSUS) +
                                                             W64UMD_REPORT_LIMIT);
    UCHAR *B;
    W64UMD_FILE *F;
    ULONG At = sizeof(W64UMD_FILE), i, Where = 0, Procs = 0;
    NTSTATUS Status;
    KIRQL Irql;

    B = (UCHAR *)ExAllocatePool2 (POOL_FLAG_NON_PAGED, Max, 'U46W');
    if (B == NULL) {
        UMD_TRACE("UMFW", ((ULONG64)Dump << 32) | (ULONG)STATUS_NO_MEMORY, 0);
        return FALSE;
    }
    RtlZeroMemory(B, sizeof(W64UMD_FILE));
    for (i = 0; i < W64_UMD_PROCS; i++) {
        W64UMD_FILE_PROC *Fp = (W64UMD_FILE_PROC *)(B + At);
        const W64_UMD_PROC *P = &gUmd[i];

        KeAcquireSpinLock(&gUmdLock, &Irql);
        if (P->Received != 0) {
            RtlZeroMemory(Fp, sizeof(*Fp));
            Fp->Name = P->Name;
            Fp->Pid = (ULONG64)(ULONG_PTR)P->Pid;
            Fp->Censuses = P->Received;
            Fp->Reports = P->Reports;
            Fp->ChunkErrors = P->ChunkErrors;
            Fp->CensusBytes = sizeof(W64UMD_CENSUS);
            Fp->ReportBytes = P->Done != NULL ? P->DoneBytes : 0;
            RtlCopyMemory(Fp + 1, &P->C, sizeof(W64UMD_CENSUS));
            if (Fp->ReportBytes != 0) {
                RtlCopyMemory((UCHAR *)(Fp + 1) + sizeof(W64UMD_CENSUS), P->Done, Fp->ReportBytes);
            }
            At += sizeof(*Fp) + Fp->CensusBytes + Fp->ReportBytes;
            Procs++;
        }
        KeReleaseSpinLock(&gUmdLock, Irql);
    }
    F = (W64UMD_FILE *)B;
    F->Magic = W64UMD_FILE_MAGIC;
    F->Version = W64UMD_FILE_VERSION;
    F->Size = At;
    F->Dump = Dump;
    F->Seconds = Dump == 1 ? W64_UMD_DUMP1_S : W64_UMD_DUMP2_S;
    F->Processes = Procs;
    F->Crc32 = UmdCrc32(0, B + sizeof(*F), At - sizeof(*F));
    Status = UmdWriteFile(Dump, B, At, &Where);
    ExFreePoolWithTag(B, 'U46W');
    UMD_TRACE("UMFW", ((ULONG64)Where << 40) | ((ULONG64)Dump << 32) | (ULONG)Status, ((ULONG64)At << 32) | Procs);
    return NT_SUCCESS(Status);
}

/* the summary traces of a process's report */
static VOID UmdTraceReport(const W64_UMD_SNAP *S)
{
    const W64UMD_SUMMARY *R = &S->Sum;

    if (S->SumFlags == MAXULONG) {
        return;
    }
    UMD_TRACE("UMRS", S->Name, ((ULONG64)R->Draws << 32) | ((ULONG64)(R->CompiledOk & 0xFFFF) << 16) |
                                (R->ShadersDistinct & 0xFFFF));
    UMD_TRACE("UMRC", ((ULONG64)(R->CompileFailed & 0xFFFF) << 48) | ((ULONG64)(R->CompilePending & 0xFFFF) << 32) |
                      ((ULONG64)min(R->CompileUsMax / 1000, 0xFFFFu) << 16) |
                      ((ULONG64)min(R->ObserverExceptions, 0xFFu) << 8) | (S->SumFlags & 0xFF),
              ((ULONG64)S->Reports << 32) | (R->CompileUsTotal / 1000));
}

/* the worker (PASSIVE_LEVEL), W64_UMD_DUMP1_S (Final FALSE) and W64_UMD_DUMP2_S (TRUE): the file, then per process
   (dwm.exe first) its totals and report summary; the census details as traces only when the file failed */
static VOID DumpUmdCensus(BOOLEAN Final)
{
    W64_UMD_SNAP *P;
    ULONG Pass, i, k;
    BOOLEAN Detailed;
    KIRQL Irql;

    Detailed = !UmdFile(Final ? 2 : 1) && !Final;
    P = (W64_UMD_SNAP *)ExAllocatePool2 (POOL_FLAG_NON_PAGED, sizeof(*P), 'U46W');
    if (P == NULL) {
        return;
    }
    /* passes 0 and 1: counts (or the totals) of dwm.exe, then of the others; 2 and 3: the details, same order */
    for (Pass = 0; Pass < (Detailed ? 4u : 2u); Pass++) {
        for (i = 0; i < W64_UMD_PROCS; i++) {
            const W64UMD_CENSUS *C = &P->C;
            BOOLEAN Dwm;

            KeAcquireSpinLock(&gUmdLock, &Irql);
            P->Pid = gUmd[i].Pid;
            P->Name = gUmd[i].Name;
            P->Received = gUmd[i].Received;
            P->Reports = gUmd[i].Reports;
            P->ChunkErrors = gUmd[i].ChunkErrors;
            RtlCopyMemory(&P->C, &gUmd[i].C, sizeof(P->C));
            P->SumFlags = UmdSummary(&gUmd[i], &P->Sum);
            KeReleaseSpinLock(&gUmdLock, Irql);
            if (P->Received == 0) {
                continue;
            }
            Dwm = P->Name == W64_UMD_NAME_DWM;
            if ((Pass == 0 || Pass == 2) != Dwm) {
                continue;
            }
            if (Final) {
                UMD_TRACE("UMT0", P->Name, C->TotalCalls);
                UMD_TRACE("UMT1", ((ULONG64)C->Sends << 32) | P->Received, ((ULONG64)C->NumEntries << 16) | C->Flags);
                UmdTraceReport(P);
                continue;
            }
            if (Pass < 2) {
                UMD_TRACE("UMP0", P->Name, C->TotalCalls);
                UmdTraceReport(P);
                if (!Detailed) {
                    continue;
                }
                UMD_TRACE("UMP1", ((ULONG64)C->DevInterface << 32) | C->DevVersion,
                          ((ULONG64)C->Devices << 48) | ((ULONG64)C->DevicesDestroyed << 32) |
                          ((ULONG64)C->NumEntries << 16) | (C->Flags & 0xFFFF));
                UMD_TRACE("UMP2", ((ULONG64)C->Sends << 32) | P->Received,
                          ((ULONG64)C->DevTableSlots << 48) | ((ULONG64)C->NullDevSlots << 32) |
                          ((ULONG64)C->DxgiTableSlots << 16) | C->NullDxgiSlots);
                for (k = 0; k < C->NumEntries; k += 4) {
                    ULONG E[4] = { 0, 0, 0, 0 }, j;
                    for (j = 0; j < 4 && k + j < C->NumEntries; j++) {
                        E[j] = C->Entries[k + j];
                    }
                    UMD_TRACE("UMSC", ((ULONG64)E[0] << 32) | E[1], ((ULONG64)E[2] << 32) | E[3]);
                }
                continue;
            }
            UMD_TRACE("UMOP", ((ULONG64)C->OpenInterface << 32) | C->OpenVersion,
                      ((ULONG64)C->DevFlags << 32) | (ULONG)C->DevHr);
            for (k = 0; k < C->NumVersions && k < W64UMD_MAX_VERSIONS; k += 2) {
                UMD_TRACE("UMVR", C->Versions[k], k + 1 < W64UMD_MAX_VERSIONS ? C->Versions[k + 1] : 0);
            }
            for (k = 0; k < C->NumCaps; k += 2) {
                UMD_TRACE("UMCP", UmdCap(&C->Caps[k]), k + 1 < C->NumCaps ? UmdCap(&C->Caps[k + 1]) : 0);
            }
            for (k = 0; k < C->NumSeq; k += 8) {
                ULONG64 S[2] = { 0, 0 };
                ULONG j;
                for (j = 0; j < 8 && k + j < C->NumSeq; j++) {
                    S[j / 4] |= (ULONG64)C->Seq[k + j] << (48 - 16 * (j % 4));
                }
                UMD_TRACE("UMSQ", S[0], S[1]);
            }
        }
    }
    ExFreePoolWithTag(P, 'U46W');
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

/* The allocations a thread's last CreateAllocation made, for the OpenAllocation that follows it on that thread:
 * (r133) on the WDDMv2 path DxgkCbGetHandleData does not give the allocation back there. */
#define W64_PEND_THREADS    8
#define W64_PEND_MOST       16
static struct {
    PVOID       Thread;
    ULONG       Count;
    PVOID       Alloc[W64_PEND_MOST];
} gPend[W64_PEND_THREADS];
static KSPIN_LOCK gPendLock;
static ULONG gPendNext;

static VOID PendSet(const DXGKARG_CREATEALLOCATION *p)
{
    PVOID Thread = (PVOID)PsGetCurrentThread();
    KIRQL Irql;
    ULONG i, Slot;

    KeAcquireSpinLock(&gPendLock, &Irql);
    for (Slot = 0; Slot < W64_PEND_THREADS && gPend[Slot].Thread != Thread; Slot++) {
    }
    if (Slot == W64_PEND_THREADS) {
        Slot = gPendNext++ % W64_PEND_THREADS;
    }
    gPend[Slot].Thread = Thread;
    gPend[Slot].Count = p->NumAllocations <= W64_PEND_MOST ? p->NumAllocations : 0;
    for (i = 0; i < gPend[Slot].Count; i++) {
        gPend[Slot].Alloc[i] = p->pAllocationInfo[i].hAllocation;
    }
    KeReleaseSpinLock(&gPendLock, Irql);
}

static PVOID PendGet(ULONG Index, ULONG Count)
{
    PVOID Thread = (PVOID)PsGetCurrentThread(), A = NULL;
    KIRQL Irql;
    ULONG Slot;

    KeAcquireSpinLock(&gPendLock, &Irql);
    for (Slot = 0; Slot < W64_PEND_THREADS; Slot++) {
        if (gPend[Slot].Thread == Thread && gPend[Slot].Count == Count && Index < Count) {
            A = gPend[Slot].Alloc[Index];
            break;
        }
    }
    KeReleaseSpinLock(&gPendLock, Irql);
    return A;
}

static VOID PendDrop(PVOID Alloc)
{
    KIRQL Irql;
    ULONG Slot, i;

    KeAcquireSpinLock(&gPendLock, &Irql);
    for (Slot = 0; Slot < W64_PEND_THREADS; Slot++) {
        for (i = 0; i < gPend[Slot].Count; i++) {
            if (gPend[Slot].Alloc[i] == Alloc) {
                gPend[Slot].Count = 0;
                gPend[Slot].Thread = NULL;
                break;
            }
        }
    }
    KeReleaseSpinLock(&gPendLock, Irql);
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

/* TRUE the first time Value (non-zero) is seen in the small table Seen; a full table sees nothing new */
static BOOLEAN FirstSighting(volatile LONG *Seen, ULONG Count, LONG Value)
{
    ULONG i;

    for (i = 0; i < Count; i++) {
        LONG Cur = Seen[i];
        if (Cur == Value) {
            return FALSE;
        }
        if (Cur == 0) {
            Cur = InterlockedCompareExchange(&Seen[i], Value, 0);
            if (Cur == 0) {
                return TRUE;
            }
            if (Cur == Value) {
                return FALSE;
            }
        }
    }
    return FALSE;
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* UMD synchronisation slots                                                                                        */

/*
 * Park referenced events (and the process) in a free slot; on success the slot owns the references and Slot/Id name
 * it. On failure the caller still owns them.
 */
static BOOLEAN SyncPark(W64_FULL *F, W64_DEVICE *Owner, PKEVENT Start, PKEVENT Finish, PEPROCESS Process,
                        ULONG *Slot, ULONG *Id)
{
    KIRQL OldIrql;
    ULONG i;
    BOOLEAN Done = FALSE;

    KeAcquireSpinLock(&F->SyncLock, &OldIrql);
    for (i = 0; i < W64_SYNC_SLOTS; i++) {
        W64_SYNC *S = &F->Sync[i];
        if (S->Id == 0) {
            if (++F->SyncNextId == 0) {
                F->SyncNextId = 1;
            }
            S->Id = F->SyncNextId;
            S->Owner = Owner;
            S->Start = Start;
            S->Finish = Finish;
            S->Process = Process;
            *Slot = i;
            *Id = S->Id;
            Done = TRUE;
            break;
        }
    }
    KeReleaseSpinLock(&F->SyncLock, OldIrql);
    if (Done) {
        InterlockedIncrement(&F->Cnt.SyncSlots);
    } else {
        TRACE_ONCE("SYFL", Owner, 0);
    }
    return Done;
}

/* take slot Slot out of the table if it still holds Id: the caller gets its references */
static BOOLEAN SyncTake(W64_FULL *F, ULONG Slot, ULONG Id, W64_SYNC *Out)
{
    KIRQL OldIrql;
    BOOLEAN Got = FALSE;

    if (Slot >= W64_SYNC_SLOTS || Id == 0) {
        return FALSE;
    }
    KeAcquireSpinLock(&F->SyncLock, &OldIrql);
    if (F->Sync[Slot].Id == Id) {
        *Out = F->Sync[Slot];
        RtlZeroMemory(&F->Sync[Slot], sizeof(F->Sync[Slot]));
        Got = TRUE;
    }
    KeReleaseSpinLock(&F->SyncLock, OldIrql);
    if (Got) {
        InterlockedDecrement(&F->Cnt.SyncSlots);
    }
    return Got;
}

/* drop the references a slot held; a start event is signalled first so that the UMD's waiting work goes on */
static VOID SyncRelease(const W64_SYNC *S, BOOLEAN SignalStart)
{
    if (S->Start != NULL) {
        if (SignalStart) {
            (VOID)KeSetEvent(S->Start, 0, FALSE);
        }
        ObDereferenceObject(S->Start);
    }
    if (S->Finish != NULL) {
        ObDereferenceObject(S->Finish);
    }
    if (S->Process != NULL) {
        ObDereferenceObject(S->Process);
    }
}

/* free, without executing, every slot of Owner (NULL: every slot); IRQL <= APC_LEVEL */
static VOID SyncDrop(W64_FULL *F, const W64_DEVICE *Owner)
{
    LONG Dropped = 0;

    for (;;) {
        W64_SYNC S = { 0 };
        KIRQL OldIrql;
        ULONG i;
        BOOLEAN Got = FALSE;

        KeAcquireSpinLock(&F->SyncLock, &OldIrql);
        for (i = 0; i < W64_SYNC_SLOTS; i++) {
            if (F->Sync[i].Id != 0 && (Owner == NULL || F->Sync[i].Owner == Owner)) {
                S = F->Sync[i];
                RtlZeroMemory(&F->Sync[i], sizeof(F->Sync[i]));
                Got = TRUE;
                break;
            }
        }
        KeReleaseSpinLock(&F->SyncLock, OldIrql);
        if (!Got) {
            break;
        }
        InterlockedDecrement(&F->Cnt.SyncSlots);
        SyncRelease(&S, TRUE);
        Dropped++;
    }
    if (Dropped != 0) {
        InterlockedAdd(&F->Cnt.SyncDropped, Dropped);
        TRACE_FEW("SYDR", Dropped, 0);
    }
}

/* reference a UMD event handle of the current process; 0 = no event */
static NTSTATUS RefUserEvent(ULONG64 Handle, PKEVENT *Event)
{
    *Event = NULL;
    if (Handle == 0) {
        return STATUS_SUCCESS;
    }
    return ObReferenceObjectByHandle((HANDLE)(ULONG_PTR)Handle, EVENT_MODIFY_STATE, *ExEventObjectType, UserMode,
                                     (PVOID *)Event, NULL);
}

/* reference both events and park them with the current process; on failure nothing stays referenced */
static NTSTATUS SyncCreate(W64_FULL *F, W64_DEVICE *D, ULONG64 hStart, ULONG64 hFinish, ULONG *Slot, ULONG *Id)
{
    PKEVENT Start, Finish;
    NTSTATUS Status;

    Status = RefUserEvent(hStart, &Start);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Status = RefUserEvent(hFinish, &Finish);
    if (!NT_SUCCESS(Status)) {
        if (Start != NULL) {
            ObDereferenceObject(Start);
        }
        return Status;
    }
    ObReferenceObject(D->Process);
    if (!SyncPark(F, D, Start, Finish, D->Process, Slot, Id)) {
        W64_SYNC S;
        RtlZeroMemory(&S, sizeof(S));
        S.Start = Start;
        S.Finish = Finish;
        S.Process = D->Process;
        SyncRelease(&S, FALSE);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    return STATUS_SUCCESS;
}

/* the UMD command buffer the calling process registered for this context (or its device); NULL if none */
static PUCHAR UmCmdBuf(const W64_CONTEXT *C, ULONG *Size)
{
    const W64_DEVICE *D = C->Device;

    *Size = 0;
    if (D == NULL || D->Magic != W64_MAGIC_DEVICE || D->Process != PsGetCurrentProcess()) {
        return NULL;
    }
    if (C->CmdBuf != NULL) {
        *Size = C->CmdSize;
        return C->CmdBuf;
    }
    *Size = D->CmdSize;
    return D->CmdBuf;
}

/* DXGI_FORMAT of the UMD's allocation data -> D3DDDIFORMAT and bytes a pixel (0: not something we copy) */
static D3DDDIFORMAT DxgiToDdi(ULONG DxgiFormat, ULONG *Bpp)
{
    *Bpp = 4;
    switch (DxgiFormat) {
    case 87: case 90: case 91:          /* B8G8R8A8 UNORM, TYPELESS, UNORM_SRGB */
        return D3DDDIFMT_A8R8G8B8;
    case 88: case 92: case 93:          /* B8G8R8X8 UNORM, TYPELESS, UNORM_SRGB */
        return D3DDDIFMT_X8R8G8B8;
    case 27: case 28: case 29:          /* R8G8B8A8 TYPELESS, UNORM, UNORM_SRGB */
        return D3DDDIFMT_A8B8G8R8;
    case 23: case 24:                   /* R10G10B10A2 TYPELESS, UNORM */
        return D3DDDIFMT_A2B10G10R10;
    case 85:                            /* B5G6R5 */
        *Bpp = 0;
        return D3DDDIFMT_R5G6B5;
    case 86:                            /* B5G5R5A1 */
        *Bpp = 0;
        return D3DDDIFMT_A1R5G5B5;
    case 10:                            /* R16G16B16A16 FLOAT */
        *Bpp = 0;
        return D3DDDIFMT_A16B16G16R16F;
    default:
        *Bpp = 0;
        return D3DDDIFMT_UNKNOWN;
    }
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
static PUCHAR MapSegAs(W64_FULL *F, ULONG Seg, LONGLONG Addr, ULONG64 Size, W64_MAP *M, ULONG Cache);

static PUCHAR MapSeg(W64_FULL *F, ULONG Seg, LONGLONG Addr, ULONG64 Size, W64_MAP *M)
{
    return MapSegAs(F, Seg, Addr, Size, M, F->ApProbed ? F->ApCache : (ULONG)MmCached);
}

static PUCHAR MapSegAs(W64_FULL *F, ULONG Seg, LONGLONG Addr, ULONG64 Size, W64_MAP *M, ULONG Cache)
{
    ULONG64 Off, First, Pages, i;
    PMDL Mdl;
    PPFN_NUMBER Pfn;
    PVOID Va;

    M->Va = NULL;
    M->Mdl = NULL;
    M->MapBase = NULL;
    M->Sys = FALSE;
    if (Seg == W64_SEG_SYSTEM && Size != 0 && gSysInit) {
        PLIST_ENTRY L;
        PUCHAR At = (PUCHAR)(ULONG_PTR)Addr;

        KeEnterCriticalRegion();
        ExAcquireResourceSharedLite(&gSysLock, TRUE);
        for (L = gSysList.Flink; L != &gSysList; L = L->Flink) {
            W64_ALLOC *A = CONTAINING_RECORD(L, W64_ALLOC, SysLink);

            if (At >= A->SysVa && (SIZE_T)(At - A->SysVa) <= A->SysBytes &&
                Size <= A->SysBytes - (SIZE_T)(At - A->SysVa)) {
                M->Sys = TRUE;
                M->Va = At;
                return At;              /* the lock is held until UnmapSeg */
            }
        }
        ExReleaseResourceLite(&gSysLock);
        KeLeaveCriticalRegion();
        TRACE_FEW("WMAP", Seg, Addr);
        return NULL;
    }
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
    Mdl = (PMDL)ExAllocatePool2 (POOL_FLAG_NON_PAGED, MmSizeOfMdl((PVOID)(ULONG_PTR)(Off & (PAGE_SIZE - 1)),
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
    Va = MmMapLockedPagesSpecifyCache(Mdl, KernelMode, (MEMORY_CACHING_TYPE)Cache, NULL, FALSE,
                                      HighPagePriority | MdlMappingNoExecute);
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
    if (M->Sys) {
        M->Sys = FALSE;
        ExReleaseResourceLite(&gSysLock);
        KeLeaveCriticalRegion();
    }
    if (M->Mdl != NULL) {
        MmUnmapLockedPages(M->MapBase, M->Mdl);
        ExFreePoolWithTag(M->Mdl, WOA64_TAG);
        M->Mdl = NULL;
    }
    M->Va = NULL;
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* display timers (always on): where a frame's time goes, to C:\Data\Woa64Perf.txt every W64_DUMP_PERIOD            */
/*
 * Updated by the worker (SYNC waits, queue delays, flips, scanouts) and by dxgkrnl's Present (dwm's present
 * interval), under gPerfLock; SetVidPnSourceAddress (up to DIRQL) only stores times in Pending, and the vsync timer
 * only stamps the first report of a new picture (gPerfShown -> gPerfVsync). Each range is kept for the last period
 * and for the boot; a histogram in milliseconds: < 8, < 16, < 33, < 50, < 100, >= 100.
 */
#define PERF_HIST       6
#define PERF_SYNC_DWM   0
#define PERF_SYNC_OTHER 1
#define PERF_QUEUE_DWM  2
#define PERF_QUEUE_OTHER 3
#define PERF_PRESENT_SVA 4
#define PERF_SVA_SHOWN  5
#define PERF_SCANOUT    6
#define PERF_SHOWN_VSYNC 7
#define PERF_PANEL      8
#define PERF_DWM_PRESENT 9
#define PERF_BUSY       10              /* each submission's execution */
#define PERF_PREEMPT    11              /* PreemptCommand -> DMA_PREEMPTED (a packet holding the node meanwhile) */
#define PERF_SVA_SCAN   12              /* SetVidPnSourceAddress -> the scanout starts its copy */
#define PERF_BLOCKS     13              /* 4-row blocks redrawn by one whole scanout (a count, not us) */
#define PERF_BUSY_DWM   14              /* each submission's execution on dwm's node (W64_SCHED_NODES) */
#define PERF_RANGES     15
#define PERF_FLIPS      8               /* allocations whose last Present(flip) time is kept */

typedef struct _W64_PERF_RANGE {
    ULONG   N, Min, Max;
    ULONG64 Sum;
    ULONG   Hist[PERF_HIST];
} W64_PERF_RANGE;

static KSPIN_LOCK       gPerfLock;
static W64_PERF_RANGE   gPerf[2][PERF_RANGES];     /* [0] this period, [1] the boot */
static LONGLONG         gPerfFreq;
static LONGLONG         gPerfPeriodQpc, gPerfBootQpc, gPerfLastPanel, gPerfLastDwm;
static struct { PVOID Alloc; LONGLONG Qpc; } gPerfFlip[PERF_FLIPS];
static ULONG            gPerfFlipNext;
static volatile LONGLONG gPerfShown, gPerfVsync;   /* scanout done (worker) -> first vsync after it (timer) */
static ULONG            gPerfFiles;
static ULONG            gPerfNodes, gPerfBands;        /* (the file's header) */
static const CHAR *const gPerfName[PERF_RANGES] = {
    "SYNC wait, dwm (warp still drawing when the timeline got there)",
    "SYNC wait, other processes",
    "queue: SubmitCommand -> execution, dwm",
    "queue: SubmitCommand -> execution, other processes",
    "flip: Present -> SetVidPnSourceAddress",
    "flip: SetVidPnSourceAddress -> copied to the panel",
    "scanout copy (and scaling)",
    "flip: copied -> the vsync that reports it",
    "panel: interval between new pictures",
    "dwm: interval between its flips",
    "worker: one submission executed",
    "preemption: PreemptCommand -> reported (the packet running then)",
    "flip: SetVidPnSourceAddress -> scanout copy starts",
    "scanout: 4-row blocks redrawn (a count, histogram meaningless)",
    "worker of node 0 (dwm's): one submission executed",
};

static LONGLONG PerfNow(VOID)
{
    LARGE_INTEGER F, T = KeQueryPerformanceCounter(&F);

    if (gPerfFreq == 0) {
        gPerfFreq = F.QuadPart;
    }
    return T.QuadPart;
}

static ULONG PerfUs(LONGLONG From, LONGLONG To)
{
    ULONG64 D;

    if (From == 0 || To <= From || gPerfFreq == 0) {
        return 0;
    }
    D = (ULONG64)(To - From) * 1000000ull / (ULONG64)gPerfFreq;
    return D > 0xFFFFFFFFull ? 0xFFFFFFFFu : (ULONG)D;
}

static VOID PerfAdd(ULONG Which, ULONG Us)
{
    static const ULONG Edge[PERF_HIST - 1] = { 8000, 16000, 33000, 50000, 100000 };
    KIRQL Old;
    ULONG k, b;

    for (b = 0; b < PERF_HIST - 1 && Us >= Edge[b]; b++) {
    }
    KeAcquireSpinLock(&gPerfLock, &Old);
    for (k = 0; k < 2; k++) {
        W64_PERF_RANGE *R = &gPerf[k][Which];
        if (R->N == 0 || Us < R->Min) {
            R->Min = Us;
        }
        if (Us > R->Max) {
            R->Max = Us;
        }
        R->N++;
        R->Sum += Us;
        R->Hist[b]++;
    }
    KeReleaseSpinLock(&gPerfLock, Old);
}

static BOOLEAN PerfIsDwm(PEPROCESS Process)
{
    const CHAR *Name = Process != NULL ? PsGetProcessImageFileName(Process) : NULL;

    return Name != NULL && Name[0] == 'd' && Name[1] == 'w' && Name[2] == 'm' && Name[3] == '.';
}

/*
 * The screen is moving: dwm's flip came within BOOST_GAP_MS of its last one. Woa64Thermal then keeps the processors'
 * clocks up for BOOST_MS (\Callback\Woa64Boost: the message, the time); a single new picture (the clock, a tile) does
 * not ask for it.
 */
#define WOA64_BOOST_MSG     0x54534f4f42343657ULL
#define BOOST_GAP_MS        250
#define BOOST_MS            400
static PCALLBACK_OBJECT gBoostCb;

static VOID BoostOpen(VOID)
{
    UNICODE_STRING Name;
    OBJECT_ATTRIBUTES Oa;
    NTSTATUS Status;

    if (gBoostCb != NULL) {
        return;
    }
    RtlInitUnicodeString(&Name, L"\\Callback\\Woa64Boost");
    InitializeObjectAttributes(&Oa, &Name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE | OBJ_PERMANENT, NULL, NULL);
    Status = ExCreateCallback(&gBoostCb, &Oa, TRUE, TRUE);
    if (!NT_SUCCESS(Status)) {
        gBoostCb = NULL;
    }
    TRACE("FBST", Status, gBoostCb);
}

/* Present(flip) (PASSIVE_LEVEL, the presenting thread) */
static VOID PerfPresent(PVOID Alloc)
{
    LONGLONG Now = PerfNow();
    KIRQL Old;
    ULONG i;

    KeAcquireSpinLock(&gPerfLock, &Old);
    for (i = 0; i < PERF_FLIPS && gPerfFlip[i].Alloc != Alloc; i++) {
    }
    if (i == PERF_FLIPS) {
        i = gPerfFlipNext++ % PERF_FLIPS;
        gPerfFlip[i].Alloc = Alloc;
    }
    gPerfFlip[i].Qpc = Now;
    KeReleaseSpinLock(&gPerfLock, Old);
    if (PerfIsDwm(PsGetCurrentProcess())) {
        if (gPerfLastDwm != 0) {
            ULONG Gap = PerfUs(gPerfLastDwm, Now);

            PerfAdd(PERF_DWM_PRESENT, Gap);
            if (Gap < BOOST_GAP_MS * 1000 && gBoostCb != NULL) {
                ExNotifyCallback(gBoostCb, (PVOID)(ULONG_PTR)WOA64_BOOST_MSG, (PVOID)(ULONG_PTR)BOOST_MS);
            }
        }
        gPerfLastDwm = Now;
    }
}

/* SetVidPnSourceAddress (up to DIRQL): the allocation's last Present(flip) time, read without the lock (a torn
   value only spoils one sample) */
static LONGLONG PerfPresentOf(PVOID Alloc)
{
    ULONG i;

    for (i = 0; i < PERF_FLIPS; i++) {
        if (gPerfFlip[i].Alloc == Alloc && Alloc != NULL) {
            return gPerfFlip[i].Qpc;
        }
    }
    return 0;
}

static VOID PerfSay(CHAR *T, SIZE_T Size, SIZE_T *At, const CHAR *Format, ...)
{
    va_list Args;
    SIZE_T Left;

    if (*At >= Size) {
        return;
    }
    va_start(Args, Format);
    if (NT_SUCCESS(RtlStringCbVPrintfA(T + *At, Size - *At, Format, Args)) &&
        NT_SUCCESS(RtlStringCbLengthA(T + *At, Size - *At, &Left))) {
        *At += Left;
    }
    va_end(Args);
}

/* the worker, every W64_DUMP_PERIOD: the file, then a new period */
static VOID PerfWrite(VOID)
{
    static const WCHAR *const Paths[2] = { L"\\??\\C:\\Data\\Woa64Perf.txt", L"\\SystemRoot\\Woa64Perf.txt" };
    ULONG Try;
    W64_PERF_RANGE Copy[2][PERF_RANGES];
    LONGLONG Now = PerfNow(), Period = gPerfPeriodQpc;
    UNICODE_STRING U;
    OBJECT_ATTRIBUTES Oa;
    IO_STATUS_BLOCK Io;
    HANDLE h;
    KIRQL Old;
    CHAR *T;
    SIZE_T At = 0, Size = 0x4000;
    ULONG k, i, b;

    if (gPerfBootQpc == 0) {
        gPerfBootQpc = gPerfPeriodQpc = Now;
        return;
    }
    KeAcquireSpinLock(&gPerfLock, &Old);
    RtlCopyMemory(Copy, gPerf, sizeof(Copy));
    RtlZeroMemory(gPerf[0], sizeof(gPerf[0]));
    gPerfPeriodQpc = Now;
    KeReleaseSpinLock(&gPerfLock, Old);
    T = (CHAR *)ExAllocatePool2 (POOL_FLAG_PAGED, Size, WOA64_TAG);
    if (T == NULL) {
        return;
    }
    PerfSay(T, Size, &At, "Woa64Perf: display timers (us; histograms in ms: <8 <16 <33 <50 <100 >=100), file %u, "
            "period %u ms, boot %u s\r\n", ++gPerfFiles, PerfUs(Period, Now) / 1000, PerfUs(gPerfBootQpc, Now) / 1000000);
    PerfSay(T, Size, &At, "SchedConfig %x: nodes %u, scanout on %s, skip unchanged blocks %s, %u copy threads at "
            "priority %u\r\n", gSchedConfig, gPerfNodes, (gSchedConfig & W64_SCHED_SCAN_THREAD) ? "its own thread" :
            "the workers", (gSchedConfig & W64_SCHED_SKIP_SAME) ? "on" : "off", gPerfBands,
            (gSchedConfig & W64_SCHED_BAND_PRIO) ? LOW_REALTIME_PRIORITY : 8);
    for (k = 0; k < 2; k++) {
        PerfSay(T, Size, &At, k == 0 ? "the last period:\r\n" : "the boot:\r\n");
        for (i = 0; i < PERF_RANGES; i++) {
            const W64_PERF_RANGE *R = &Copy[k][i];
            PerfSay(T, Size, &At, "  %-66s n %7u min %8u avg %8u max %8u  |", gPerfName[i], R->N, R->Min,
                    R->N != 0 ? (ULONG)(R->Sum / R->N) : 0, R->Max);
            for (b = 0; b < PERF_HIST; b++) {
                PerfSay(T, Size, &At, " %u", R->Hist[b]);
            }
            PerfSay(T, Size, &At, "\r\n");
        }
    }
    for (Try = 0; Try < 2; Try++) {     /* the phone's data root, else the Windows directory */
        RtlInitUnicodeString(&U, Paths[Try]);
        InitializeObjectAttributes(&Oa, &U, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
        if (NT_SUCCESS(ZwCreateFile(&h, GENERIC_WRITE | SYNCHRONIZE, &Oa, &Io, NULL, FILE_ATTRIBUTE_NORMAL, 0,
                                    FILE_OVERWRITE_IF, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL,
                                    0))) {
            (VOID)ZwWriteFile(h, NULL, NULL, NULL, &Io, T, (ULONG)At, NULL, NULL);
            ZwClose(h);
            break;
        }
    }
    ExFreePoolWithTag(T, WOA64_TAG);
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* scanout                                                                                                          */

/* copy rectangles of the displayed primary (Va, desktop coordinates) to the framebuffer; ScanLock held */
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

/*
 * (r126) A primary of the UMD is not cached, and reading it through a cached kernel mapping stalled the worker for
 * longer than the scheduler waits. Time a 256 KiB read through each kind of mapping once and keep the fastest.
 */
static VOID ProbeAperture(W64_FULL *F, LONGLONG Addr)
{
    static const ULONG Kinds[3] = { (ULONG)MmCached, (ULONG)MmWriteCombined, (ULONG)MmNonCached };
    LARGE_INTEGER Freq, T0, T1;
    ULONG64 Best = ~0ull, Us;
    ULONG k, i;

    F->ApCache = (ULONG)MmCached;
    for (k = 0; k < 3; k++) {
        W64_MAP M;
        volatile const ULONG64 *Q = (volatile const ULONG64 *)MapSegAs(F, W64_SEG_APERTURE, Addr, 256u << 10, &M,
                                                                       Kinds[k]);
        ULONG64 Sum = 0;

        if (Q == NULL) {
            TRACE("WPRB", Kinds[k], ~0ull);
            continue;
        }
        T0 = KeQueryPerformanceCounter(&Freq);
        for (i = 0; i < (256u << 10) / 8; i++) {
            Sum += Q[i];
        }
        T1 = KeQueryPerformanceCounter(NULL);
        UnmapSeg(&M);
        Us = (ULONG64)(T1.QuadPart - T0.QuadPart) * 1000000ull / (ULONG64)Freq.QuadPart;
        TRACE("WPRB", Kinds[k], (Us << 8) | (Sum & 0xFF));
        if (Us < Best) {
            Best = Us;
            F->ApCache = Kinds[k];
        }
    }
    F->ApProbed = TRUE;
}

/* a 4-row block's content (Width pixels a row): two CRC-32C lanes over alternate words, 64 bits */
static ULONG64 BlockHash(const UCHAR *Va, LONG Pitch, ULONG Width)
{
    ULONG a = 0xFFFFFFFFu, b = 0x12345678u, y, i, Words = Width / 2;

    for (y = 0; y < 4; y++) {
        const ULONG64 *Q = (const ULONG64 *)(Va + (SSIZE_T)y * Pitch);
        for (i = 0; i + 1 < Words; i += 2) {
            a = __crc32cd(a, Q[i]);
            b = __crc32cd(b, Q[i + 1]);
        }
        if (i < Words) {
            a = __crc32cd(a, Q[i]);
        }
        if (Width & 1) {
            b = __crc32cw(b, ((const ULONG *)Q)[Width - 1]);
        }
    }
    return ((ULONG64)a << 32) | b;
}

/*
 * One band of the desktop (whole 4-row blocks) to the framebuffer. Skip: each block whose hash is the one the panel
 * already shows (W64_SCHED_SKIP_SAME) is left as it is; runs of changed blocks are copied as one rectangle. The
 * hashes of what was copied are kept either way (each band its own blocks).
 */
static VOID BandCopy(W64_FULL *F, const UCHAR *Va, LONG Pitch, const RECT *R, BOOLEAN Skip, ULONG *Calls,
                     ULONG *Redrawn)
{
    PWOA64_DISPLAY Dev = F->Dev;
    LONG y, Run = -1;
    RECT C = *R;

    *Calls = 0;
    *Redrawn = 0;
    if (F->BlockHash == NULL || (R->top & 3) != 0 || Dev->DeskWidth == 0 || Dev->DeskHeight / 4 > W64_BLOCKS_MAX) {
        Woa64FbCopyRect(Dev, Va, Pitch, R);
        *Calls = 1;
        *Redrawn = (ULONG)(R->bottom - R->top + 3) / 4;
        return;
    }
    for (y = R->top; y < R->bottom; y += 4) {
        ULONG Blk = (ULONG)y / 4;
        BOOLEAN Same = FALSE;

        if (y + 4 <= (LONG)Dev->DeskHeight) {
            ULONG64 H = BlockHash(Va + (SSIZE_T)y * Pitch, Pitch, Dev->DeskWidth);
            Same = Skip && F->BlockHash[Blk] == H;
            F->BlockHash[Blk] = H;
        }
        if (Same) {
            if (Run >= 0) {
                C.top = Run;
                C.bottom = y;
                Woa64FbCopyRect(Dev, Va, Pitch, &C);
                (*Calls)++;
                Run = -1;
            }
        } else {
            (*Redrawn)++;
            if (Run < 0) {
                Run = y;
            }
        }
    }
    if (Run >= 0) {
        C.top = Run;
        C.bottom = R->bottom;
        Woa64FbCopyRect(Dev, Va, Pitch, &C);
        (*Calls)++;
    }
}

/* the whole current primary to the framebuffer */
static VOID W64BandThread(PVOID Context)
{
    struct _W64_BAND *B = (struct _W64_BAND *)Context;

    if (B->F->Sched & W64_SCHED_BAND_PRIO) {
        (VOID)KeSetPriorityThread(KeGetCurrentThread(), LOW_REALTIME_PRIORITY);
    }
    for (;;) {
        (VOID)KeWaitForSingleObject(&B->Go, Executive, KernelMode, FALSE, NULL);
        if (B->F->StopBands) {
            break;
        }
        BandCopy(B->F, B->Va, B->Pitch, &B->R, B->Skip, &B->Calls, &B->Redrawn);
        KeSetEvent(&B->Done, 0, FALSE);
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* The whole desktop to the panel in F->Bands bands of whole 4-row blocks (the reduction works in such blocks), the
 * last by this thread: (r130) one thread took 40 to 70 ms for it. */
static VOID ScanoutBands(W64_FULL *F, const UCHAR *Va, const W64_SURF *S)
{
    PWOA64_DISPLAY Dev = F->Dev;
    LONG Height = (LONG)Dev->DeskHeight, Step = ((Height / (LONG)F->Bands) + 3) & ~3, Top = 0, Seq0;
    BOOLEAN Sent[W64_BANDS_MAX - 1], Skip;
    ULONG i, Calls, Redrawn, AllCalls = 0, AllRedrawn = 0;
    RECT R;

    ScanoutRects(F, Va, S, NULL, 0);            /* (its checks, and the bands above and below cleared once) */
    if (!Dev->Visible || Dev->Fb == NULL || !SurfCoversDesk(Dev, S)) {
        F->HashValid = FALSE;
        return;
    }
    /* the hashes say what the panel shows only if nothing else wrote it since the last whole scanout */
    Seq0 = Dev->PanelSeq;
    Skip = (F->Sched & W64_SCHED_SKIP_SAME) && F->HashValid && Seq0 == F->HashSeq;
    R.left = 0;
    R.right = (LONG)Dev->DeskWidth;
    for (i = 0; i + 1 < F->Bands; i++) {
        struct _W64_BAND *B = &F->Band[i];

        Sent[i] = FALSE;
        if (B->Thread == NULL || Top + Step >= Height) {
            continue;
        }
        B->Va = Va;
        B->Pitch = (LONG)S->Pitch;
        B->R = R;
        B->R.top = Top;
        B->R.bottom = Top + Step;
        B->Skip = Skip;
        Top += Step;
        Sent[i] = TRUE;
        KeSetEvent(&B->Go, 0, FALSE);
    }
    R.top = Top;
    R.bottom = Height;
    BandCopy(F, Va, (LONG)S->Pitch, &R, Skip, &AllCalls, &AllRedrawn);
    for (i = 0; i + 1 < F->Bands; i++) {
        if (Sent[i]) {
            (VOID)KeWaitForSingleObject(&F->Band[i].Done, Executive, KernelMode, FALSE, NULL);
            Calls = F->Band[i].Calls;
            Redrawn = F->Band[i].Redrawn;
            AllCalls += Calls;
            AllRedrawn += Redrawn;
        }
    }
    KeMemoryBarrier();
    /* (each copy steps PanelSeq once: any other step means another writer, and the next scanout redraws all) */
    F->HashSeq = Dev->PanelSeq;
    F->HashValid = F->BlockHash != NULL && F->HashSeq == Seq0 + (LONG)AllCalls;
    PerfAdd(PERF_BLOCKS, AllRedrawn);
}

static VOID ScanoutFull(W64_FULL *F)
{
    LARGE_INTEGER Freq, T0, T1;

    W64_MAP M;
    PUCHAR Va;
    BOOLEAN Reference = F->Cur.Reference != 0;

    F->Cur.Reference = 0;
    /* segment 2 (standard primaries) or the aperture (primaries of the UMD) */
    if (!F->Cur.Valid ||
        (F->Cur.Seg != W64_SEG_MEMORY && F->Cur.Seg != W64_SEG_APERTURE && F->Cur.Seg != W64_SEG_SYSTEM) ||
        !(Reference ? SurfUsable(&F->Cur.Surf) : SurfCoversDesk(F->Dev, &F->Cur.Surf))) {
        TRACE_FEW("WSKP", F->Cur.Seg, ((ULONG64)F->Cur.Surf.Width << 32) | F->Cur.Surf.Height);
        if (Reference) {
            W64ReplayScanout(NULL, 0, 0, 0, 0);
        }
        return;
    }
    if (F->Cur.Seg == W64_SEG_APERTURE && !F->ApProbed) {
        ProbeAperture(F, F->Cur.Addr);
    }
    T0 = KeQueryPerformanceCounter(&Freq);
    Va = MapSeg(F, F->Cur.Seg, F->Cur.Addr, F->Cur.Surf.Size, &M);
    if (Va == NULL) {
        if (Reference) {
            W64ReplayScanout(NULL, 0, 0, 0, 0);
        }
        return;
    }
    if (Reference) {
        /* step A1: the captured frame's image, before it goes to the panel */
        W64ReplayScanout(Va, F->Cur.Surf.Width, F->Cur.Surf.Height, F->Cur.Surf.Pitch, F->Cur.Surf.Bpp);
    }
    if (!SurfCoversDesk(F->Dev, &F->Cur.Surf)) {            /* (only with Reference) */
        UnmapSeg(&M);
        TRACE_FEW("WSKP", F->Cur.Seg, ((ULONG64)F->Cur.Surf.Width << 32) | F->Cur.Surf.Height);
        return;
    }
    {
        const UCHAR *Mali = NULL;
        ULONG Stride = 0;

        if (Reference && F->Cur.Surf.Bpp == 4 &&
            W64DirectBegin(F->Cur.Alloc, F->Cur.Surf.Width, F->Cur.Surf.Height, &Mali, &Stride)) {
            W64_SURF S = F->Cur.Surf;           /* the direct path: this frame as the Mali drew it */

            S.Pitch = Stride;
            ScanoutBands(F, Mali, &S);
            W64DirectCheck(Va, F->Cur.Surf.Pitch);
            W64DirectEnd();
        } else {
            ScanoutBands(F, Va, &F->Cur.Surf);
        }
    }
    /* step B: what this flip buffer holds now is the base of the next frame dwm draws into it */
    W64ReplayBase(F->Cur.Alloc, Va, F->Cur.Surf.Width, F->Cur.Surf.Height, F->Cur.Surf.Pitch, F->Cur.Surf.Bpp);
    UnmapSeg(&M);
    InterlockedExchange(&gShowLastWhole, F->Dev->PanelSeq);   /* (cut 1: the panel is this flip's picture) */
    {
        LONGLONG Done = PerfNow();
        PerfAdd(PERF_SCANOUT, PerfUs(T0.QuadPart, Done));
        if (F->Dev->Visible) {
            InterlockedExchange64((volatile LONG64 *)&gPerfShown, Done);
        }
    }
    if (Reference) {
        W64ReplayOnPanel(F->Dev->PanelSeq);         /* cut 1: what the panel had once the frame's flip was on it */
    }
    T1 = KeQueryPerformanceCounter(NULL);
    TRACE_FEW("WFLT", ((ULONG64)F->Cur.Seg << 32) | F->Dev->Visible,
              (ULONG64)(T1.QuadPart - T0.QuadPart) * 1000000ull / (ULONG64)Freq.QuadPart);
}

/*
 * Cut 1: a finished replay's target on the panel (W64Show posts it, the scanout worker takes it: one at a time, no
 * other write to the framebuffer meanwhile). The worker writes it only while the panel has had no write since the
 * replayed frame's flip was copied to it (PanelSeq): the target then stands in for exactly that flip. Any later
 * flip, blt or repaint copies the primary again, as always. The CRC of the panel's lines as written is worked out
 * from the target; read back from the framebuffer, it must be the same.
 */
static VOID ScanWake(W64_FULL *F);

#define SHOW_IDLE       0
#define SHOW_POSTED     1
#define SHOW_BUSY       2
#define SHOW_DONE       3

static struct {
    volatile LONG       State;
    const UCHAR        *Va;
    ULONG               Width, Height, Pitch, Every, RefCrc;
    LONG                Panel;
    W64_SHOW_RESULT     Out;
    KEVENT              Done;
    volatile LONG       Init;
} gShow;

/*
 * The panel changed since the replayed frame's flip: still that frame's picture when every write since was a whole
 * flip (a still screen flips identical frames) and the last one's picture is the reference's (r164: 50 of 50 late,
 * the target came about a second after its flip). Checked on the primary itself, as the last flip left it.
 */
static BOOLEAN ShowSame(W64_FULL *F, W64_SHOW_RESULT *O)
{
    LARGE_INTEGER Freq, T0, T1;
    W64_MAP M;
    PUCHAR Va;

    if (gShow.RefCrc == 0 || F->Dev->PanelSeq != gShowLastWhole || !F->Cur.Valid ||
        (F->Cur.Seg != W64_SEG_MEMORY && F->Cur.Seg != W64_SEG_APERTURE && F->Cur.Seg != W64_SEG_SYSTEM) ||
        F->Cur.Surf.Width != gShow.Width || F->Cur.Surf.Height != gShow.Height || F->Cur.Surf.Bpp != 4 ||
        F->Cur.Surf.Pitch < gShow.Width * 4) {
        return FALSE;
    }
    T0 = KeQueryPerformanceCounter(&Freq);
    Va = MapSeg(F, F->Cur.Seg, F->Cur.Addr, F->Cur.Surf.Size, &M);
    if (Va == NULL) {
        return FALSE;
    }
    O->ShownCrc = Woa64RowsCrc(Va, F->Cur.Surf.Pitch, gShow.Width, gShow.Height);
    UnmapSeg(&M);
    T1 = KeQueryPerformanceCounter(NULL);
    O->SameUs = (ULONG)((ULONG64)(T1.QuadPart - T0.QuadPart) * 1000000ull / (ULONG64)Freq.QuadPart);
    O->Checked = TRUE;
    O->Same = O->ShownCrc == gShow.RefCrc;
    return O->Same && F->Dev->PanelSeq == gShowLastWhole;
}

static VOID ShowNow(W64_FULL *F)
{
    PWOA64_DISPLAY Dev = F->Dev;
    W64_SHOW_RESULT *O = &gShow.Out;
    LARGE_INTEGER Freq, T0, T1, T2;

    RtlZeroMemory(O, sizeof(*O));
    O->Every = gShow.Every;
    if (!Dev->Visible || Dev->Fb == NULL) {
        O->Outcome = W64_SHOW_HIDDEN;
    } else if (gShow.Width != Dev->DeskWidth || gShow.Height != Dev->DeskHeight || gShow.Pitch < gShow.Width * 4) {
        O->Outcome = W64_SHOW_SIZE;
    } else if (Dev->PanelSeq != gShow.Panel && !ShowSame(F, O)) {
        O->Outcome = W64_SHOW_LATE;
    } else {
        T0 = KeQueryPerformanceCounter(&Freq);
        if (!Woa64FbShow(Dev, gShow.Va, (LONG)gShow.Pitch, gShow.Every, &O->Expect)) {
            O->Outcome = W64_SHOW_SIZE;
            return;
        }
        T1 = KeQueryPerformanceCounter(NULL);
        O->Panel = Woa64FbCrc(Dev, gShow.Every);
        T2 = KeQueryPerformanceCounter(NULL);
        O->WriteUs = (ULONG)((ULONG64)(T1.QuadPart - T0.QuadPart) * 1000000ull / (ULONG64)Freq.QuadPart);
        O->ReadUs = (ULONG)((ULONG64)(T2.QuadPart - T1.QuadPart) * 1000000ull / (ULONG64)Freq.QuadPart);
        O->Outcome = W64_SHOW_SHOWN;
    }
}

/* the worker (any of its calls of ProcessScanout): a posted show, now */
static VOID ShowTake(W64_FULL *F)
{
    if (gShow.State == SHOW_POSTED && InterlockedCompareExchange(&gShow.State, SHOW_BUSY, SHOW_POSTED) == SHOW_POSTED) {
        KeMemoryBarrier();
        ShowNow(F);
        KeMemoryBarrier();
        InterlockedExchange(&gShow.State, SHOW_DONE);
        KeSetEvent(&gShow.Done, 0, FALSE);
    }
}

/* the replay's loop thread (PASSIVE_LEVEL): Va stays readable until this returns */
VOID W64Show(const UCHAR *Va, ULONG Width, ULONG Height, ULONG Pitch, LONG Panel, ULONG RefCrc, ULONG Every,
             W64_SHOW_RESULT *Out)
{
    W64_FULL *F = gShowFull;
    LARGE_INTEGER T;

    RtlZeroMemory(Out, sizeof(*Out));
    Out->Every = Every;
    if (InterlockedCompareExchange(&gShow.Init, 1, 0) == 0) {
        KeInitializeEvent(&gShow.Done, NotificationEvent, FALSE);
        InterlockedExchange(&gShow.Init, 2);
    }
    if (F == NULL || gShow.Init != 2 || gShow.State != SHOW_IDLE) {
        Out->Outcome = F == NULL ? W64_SHOW_NO_ADAPTER : W64_SHOW_TIMEOUT;
        return;
    }
    gShow.Va = Va;
    gShow.Width = Width;
    gShow.Height = Height;
    gShow.Pitch = Pitch;
    gShow.Every = Every;
    gShow.Panel = Panel;
    gShow.RefCrc = RefCrc;
    KeClearEvent(&gShow.Done);
    KeMemoryBarrier();
    InterlockedExchange(&gShow.State, SHOW_POSTED);
    ScanWake(F);
    T.QuadPart = -10000ll * 1000;
    if (KeWaitForSingleObject(&gShow.Done, Executive, KernelMode, FALSE, &T) != STATUS_SUCCESS) {
        if (InterlockedCompareExchange(&gShow.State, SHOW_IDLE, SHOW_POSTED) == SHOW_POSTED) {
            Out->Outcome = W64_SHOW_TIMEOUT;        /* (not taken: the worker never sees it) */
            return;
        }
        (VOID)KeWaitForSingleObject(&gShow.Done, Executive, KernelMode, FALSE, NULL);  /* (taken: let it finish) */
    }
    KeMemoryBarrier();
    *Out = gShow.Out;
    InterlockedExchange(&gShow.State, SHOW_IDLE);
}

/* a new primary from SetVidPnSourceAddress, or a repaint request: copy it, then let the vsync report it. Under
   ScanLock; Try: a worker between packets (another thread doing it is as good) */
static VOID ProcessScanoutLocked(W64_FULL *F);

static VOID ProcessScanout(W64_FULL *F, BOOLEAN Try)
{
    if (Try) {
        if (!ExTryToAcquireFastMutex(&F->ScanLock)) {
            return;
        }
    } else {
        ExAcquireFastMutex(&F->ScanLock);
    }
    ProcessScanoutLocked(F);
    ExReleaseFastMutex(&F->ScanLock);
}

/* (the workers' calls: only when the scanout has no thread of its own) */
#define WORKER_SCANOUT(F) do { if (!((F)->Sched & W64_SCHED_SCAN_THREAD)) ProcessScanout((F), TRUE); } while (0)

static VOID ProcessScanoutLocked(W64_FULL *F)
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
            LONGLONG Now = PerfNow();
            PerfAdd(PERF_SVA_SCAN, PerfUs(P.SvaQpc, Now));
            ScanoutFull(F);
            TRACE_FEW("WFLP", ((ULONG64)F->Cur.Seg << 32) | F->Cur.Gen, F->Cur.Addr);
            Now = PerfNow();
            if (P.PresentQpc != 0) {
                PerfAdd(PERF_PRESENT_SVA, PerfUs(P.PresentQpc, P.SvaQpc));
            }
            PerfAdd(PERF_SVA_SHOWN, PerfUs(P.SvaQpc, Now));
            if (gPerfLastPanel != 0) {
                PerfAdd(PERF_PANEL, PerfUs(gPerfLastPanel, Now));
            }
            gPerfLastPanel = Now;
        }
        InterlockedExchange64((volatile LONG64 *)&F->Displayed, F->Cur.Report);
        InterlockedExchange(&F->Repaint, 0);
    } else if (InterlockedExchange(&F->Repaint, 0) != 0 && F->Cur.Seg != 0) {
        ScanoutFull(F);
    }
    ShowTake(F);                    /* cut 1: after any flip or repaint (which make it late) */
    {
        LONGLONG Shown = gPerfShown, Vs = gPerfVsync;
        if (Shown != 0 && Vs != 0 && Vs >= Shown &&
            InterlockedCompareExchange64((volatile LONG64 *)&gPerfShown, 0, Shown) == Shown) {
            PerfAdd(PERF_SHOWN_VSYNC, PerfUs(Shown, Vs));
        }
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
    ExAcquireFastMutex(&F->ScanLock);           /* (Cur, and the framebuffer, are the scanout's) */
    Scanout = (F->Cur.Valid && P->DstSeg == F->Cur.Seg && P->DstAddr == F->Cur.Addr);
    if (!Scanout) {
        ExReleaseFastMutex(&F->ScanLock);
    }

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
    if (Scanout) {
        ExReleaseFastMutex(&F->ScanLock);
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

/*
 * SYNC: let the UMD's CPU work start, then hold the timeline until it says it is done. ExecMutex is held (APC_LEVEL):
 * the wait is sliced so that flips keep reaching the panel and a reset or stop is noticed, and it is bounded so that
 * a frozen or dying process cannot stall the adapter into a TDR.
 */
static VOID ExecSync(W64_FULL *F, W64_NODE *N, const W64_PKT_SYNC *P)
{
    W64_SYNC S;
    LARGE_INTEGER Slice;
    ULONG Waited = 0, Limit, Outcome = 0;

    if (!SyncTake(F, P->Slot, P->Id, &S)) {
        TRACE_FEW("WSYS", P->Slot, P->Id);
        return;
    }
    LONGLONG W0 = PerfNow();

    if (S.Start != NULL) {
        (VOID)KeSetEvent(S.Start, 0, FALSE);
    }
    Limit = (S.Process == N->Stalled) ? W64_SYNC_STALLED_MS : W64_SYNC_LIMIT_MS;
    Slice.QuadPart = -(LONGLONG)W64_SYNC_SLICE_MS * 10000;
    while (S.Finish != NULL) {
        if (KeWaitForSingleObject(S.Finish, Executive, KernelMode, FALSE, &Slice) == STATUS_SUCCESS) {
            if (N->Stalled == S.Process) {
                N->Stalled = NULL;
            }
            break;
        }
        Waited += W64_SYNC_SLICE_MS;
        WORKER_SCANOUT(F);
        if (N->AbortWait || F->StopWorker) {
            Outcome = 3;
        } else if (PsGetProcessExitStatus(S.Process) != STATUS_PENDING) {
            Outcome = 2;
        } else if (Waited >= Limit) {
            Outcome = 1;
            N->Stalled = S.Process;
        }
        if (Outcome != 0) {
            InterlockedIncrement(&F->Cnt.SyncTimeout);
            break;
        }
    }
    InterlockedIncrement(&F->Cnt.Sync);
    PerfAdd(PerfIsDwm(S.Process) ? PERF_SYNC_DWM : PERF_SYNC_OTHER, PerfUs(W0, PerfNow()));
    TRACE_FEW("WSYN", ((ULONG64)P->Slot << 32) | P->Id, ((ULONG64)Waited << 32) | Outcome);
    SyncRelease(&S, FALSE);
}

/* the UMD's wait of the WDDMv2 protocol: as ExecSync, with a pair the context registered. ExecMutex is held, which
   is what DestroyContext waits for before it lets the pairs go */
static VOID ExecEventSync(W64_FULL *F, W64_NODE *N, PKEVENT Start, PKEVENT Finish, PEPROCESS Process, ULONG Index,
                          UINT Fence);

static VOID ExecCtxSync(W64_FULL *F, W64_NODE *N, const W64_SUBMISSION *Sub)
{
    W64_CONTEXT *C = Sub->Ctx;

    if (C->Magic != W64_MAGIC_CONTEXT || Sub->Index >= (ULONG)C->Pairs || C->Device == NULL) {
        TRACE_FEW("WSYS", Sub->Index, C->Pairs);
        return;
    }
    ExecEventSync(F, N, C->Start[Sub->Index], C->Finish[Sub->Index], C->Device->Process, Sub->Index, Sub->Fence);
}

/* set Start (if any), then wait for Finish (if any) in slices, giving up as ExecSync does */
static VOID ExecEventSync(W64_FULL *F, W64_NODE *N, PKEVENT Start, PKEVENT Finish, PEPROCESS Process, ULONG Index,
                          UINT Fence)
{
    LARGE_INTEGER Slice;
    ULONG Waited = 0, Limit, Outcome = 0;
    LONGLONG W0;

    W0 = PerfNow();
    if (Start != NULL) {
        (VOID)KeSetEvent(Start, 0, FALSE);
    }
    if (Finish == NULL) {
        InterlockedIncrement(&F->Cnt.Sync);
        return;
    }
    Limit = (Process == N->Stalled) ? W64_SYNC_STALLED_MS : W64_SYNC_LIMIT_MS;
    Slice.QuadPart = -(LONGLONG)W64_SYNC_SLICE_MS * 10000;
    for (;;) {
        if (KeWaitForSingleObject(Finish, Executive, KernelMode, FALSE, &Slice) == STATUS_SUCCESS) {
            if (N->Stalled == Process) {
                N->Stalled = NULL;
            }
            break;
        }
        Waited += W64_SYNC_SLICE_MS;
        WORKER_SCANOUT(F);
        if (N->AbortWait || F->StopWorker) {
            Outcome = 3;
        } else if (PsGetProcessExitStatus(Process) != STATUS_PENDING) {
            Outcome = 2;
        } else if (Waited >= Limit) {
            Outcome = 1;
            N->Stalled = Process;
        }
        if (Outcome != 0) {
            InterlockedIncrement(&F->Cnt.SyncTimeout);
            break;
        }
    }
    InterlockedIncrement(&F->Cnt.Sync);
    PerfAdd(PerfIsDwm(Process) ? PERF_SYNC_DWM : PERF_SYNC_OTHER, PerfUs(W0, PerfNow()));
    TRACE_FEW("WSY2", ((ULONG64)Index << 32) | Fence, ((ULONG64)Waited << 32) | Outcome);
}

/* the events of a submission are let go: its start event is set first, so a UMD task still waiting for its turn goes
   on by itself. At DISPATCH_LEVEL or below */
static VOID SubmissionRelease(W64_SUBMISSION *S)
{
    if (S->EvStart != NULL) {
        (VOID)KeSetEvent(S->EvStart, 0, FALSE);
        ObDereferenceObject(S->EvStart);
        S->EvStart = NULL;
    }
    if (S->EvFinish != NULL) {
        ObDereferenceObject(S->EvFinish);
        S->EvFinish = NULL;
    }
}

/* every queued submission of N is dropped; N->QueueLock is held */
static VOID RingDrop(W64_NODE *N)
{
    ULONG i;

    for (i = 0; i < N->Count; i++) {
        SubmissionRelease(&N->Ring[(N->Head + i) % W64_RING]);
    }
    N->Count = 0;
    N->Head = 0;
}

static VOID ExecSubmission(W64_FULL *F, W64_NODE *N, const W64_SUBMISSION *S)
{
    PUCHAR P, End;

    if (S->Ctx != NULL) {
        ExecCtxSync(F, N, S);
        return;
    }
    if (S->EvStart != NULL || S->EvFinish != NULL) {
        ExecEventSync(F, N, S->EvStart, S->EvFinish, S->EvProcess, W64_PAIRS, S->Fence);
        return;
    }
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
    RtlCopyMemory(N->Scratch, S->Base + S->Start, S->End - S->Start);
    P = N->Scratch;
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
        case W64_OP_SYNC:
            if (H->Size < sizeof(W64_PKT_SYNC)) {
                TRACE_FEW("WPKX", H->Op, __LINE__);
                return;
            }
            ExecSync(F, N, (const W64_PKT_SYNC *)H);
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

static BOOLEAN Dequeue(W64_NODE *N, W64_SUBMISSION *S)
{
    KIRQL OldIrql;
    BOOLEAN Got = FALSE;

    KeAcquireSpinLock(&N->QueueLock, &OldIrql);
    if (N->Count != 0 && !N->PreemptPending) {
        *S = N->Ring[N->Head];
        N->Head = (N->Head + 1) % W64_RING;
        N->Count--;
        Got = TRUE;
    }
    KeReleaseSpinLock(&N->QueueLock, OldIrql);
    return Got;
}

static VOID Complete(W64_FULL *F, W64_NODE *N, UINT Fence)
{
    DXGKARGCB_NOTIFY_INTERRUPT_DATA Data;

    RtlZeroMemory(&Data, sizeof(Data));
    Data.InterruptType = DXGK_INTERRUPT_DMA_COMPLETED;
    Data.DmaCompleted.SubmissionFenceId = Fence;
    Data.DmaCompleted.NodeOrdinal = N->Ordinal;
    Data.DmaCompleted.EngineOrdinal = 0;
    W64Notify(F, &Data);
    InterlockedExchange(&N->LastCompleted, (LONG)Fence);
    InterlockedIncrement(&F->Cnt.Complete);
}

/* a pending preemption of node N: drop what has not started (VidSch resubmits it) and report; its ExecMutex held */
static VOID HandlePreempt(W64_FULL *F, W64_NODE *N)
{
    DXGKARGCB_NOTIFY_INTERRUPT_DATA Data;
    DXGKARG_PREEMPTCOMMAND Req;
    LONGLONG Asked = 0;
    KIRQL OldIrql;
    BOOLEAN Have = FALSE;

    RtlZeroMemory(&Req, sizeof(Req));
    KeAcquireSpinLock(&N->QueueLock, &OldIrql);
    if (N->PreemptPending) {
        Req = N->Preempt;
        Asked = N->PreemptQpc;
        N->PreemptPending = FALSE;
        RingDrop(N);
        Have = TRUE;
    }
    KeReleaseSpinLock(&N->QueueLock, OldIrql);
    if (!Have) {
        return;
    }
    RtlZeroMemory(&Data, sizeof(Data));
    Data.InterruptType = DXGK_INTERRUPT_DMA_PREEMPTED;
    Data.DmaPreempted.PreemptionFenceId = Req.PreemptionFenceId;
    Data.DmaPreempted.LastCompletedFenceId = (UINT)N->LastCompleted;
    Data.DmaPreempted.NodeOrdinal = N->Ordinal;
    Data.DmaPreempted.EngineOrdinal = Req.EngineOrdinal;
    W64Notify(F, &Data);
    if (Asked != 0) {
        PerfAdd(PERF_PREEMPT, PerfUs(Asked, PerfNow()));
    }
    TRACE_FEW("PRDN", Req.PreemptionFenceId, ((ULONG64)N->Ordinal << 32) | (ULONG)N->LastCompleted);
}

static VOID DumpCounters(W64_FULL *F)
{
    W64_COUNTERS *C = &F->Cnt;
    LONG Now[W64_NCOUNTERS];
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
    Now[10] = C->Render;
    Now[11] = C->Escape;
    Now[12] = C->UmPresent;
    Now[13] = C->Sync;
    Now[14] = C->SyncTimeout;
    Now[15] = C->SyncDropped;
    Now[16] = C->SyncSlots;
    Now[17] = C->UmAllocs;
    for (i = 0; i < W64_NCOUNTERS; i++) {
        if (Now[i] != F->Dumped[i]) {
            Changed = TRUE;
        }
        F->Dumped[i] = Now[i];
    }
    for (i = 0; i < 7; i++) {
        gWddmDiag[1 + i] = (ULONG)Now[i];
    }
    gWddmDiag[8] = ((ULONG64)(ULONG)F->Node[0].LastCompleted << 32) | (ULONG)F->Node[0].LastSubmitted;
    if (!Changed) {
        return;
    }
    TRACE("CNT1", ((ULONG64)(ULONG)Now[0] << 32) | (ULONG)Now[1], ((ULONG64)(ULONG)Now[2] << 32) | (ULONG)Now[4]);
    TRACE("CNT2", ((ULONG64)(ULONG)Now[5] << 32) | (ULONG)Now[6], gWddmDiag[8]);
    TRACE("CNT3", ((ULONG64)(ULONG)Now[3] << 32) | (ULONG)Now[7], ((ULONG64)(ULONG)Now[8] << 32) | (ULONG)Now[9]);
    TRACE("CNT4", ((ULONG64)(ULONG)Now[10] << 32) | (ULONG)Now[11], ((ULONG64)(ULONG)Now[12] << 32) | (ULONG)Now[13]);
    TRACE("CNT5", ((ULONG64)(ULONG)Now[14] << 32) | (ULONG)Now[15], ((ULONG64)(ULONG)Now[16] << 32) | (ULONG)Now[17]);
}

/* the counters, the timers' file and the UMD's censuses, every W64_DUMP_PERIOD: by the scanout thread, or (without
   one) by node 0's worker between packets */
static VOID PeriodicDumps(W64_FULL *F, LONGLONG *LastDump, LONGLONG Began, ULONG *UmdDumps)
{
    if ((LONGLONG)KeQueryInterruptTime() - *LastDump >= W64_DUMP_PERIOD) {
        *LastDump = (LONGLONG)KeQueryInterruptTime();
        DumpCounters(F);
        PerfWrite();
        /* our user-mode driver's censuses: once, then the totals once more */
        if (*UmdDumps < 2 && *LastDump - Began >= (*UmdDumps == 0 ? W64_UMD_DUMP1_S : W64_UMD_DUMP2_S) * 10000000LL) {
            DumpUmdCensus(*UmdDumps == 1);
            (*UmdDumps)++;
        }
    }
}

/* one node's worker: its submissions in order, each completed when done */
static VOID W64Worker(PVOID Context)
{
    W64_NODE *N = (W64_NODE *)Context;
    W64_FULL *F = N->F;
    LARGE_INTEGER Timeout;
    LONGLONG LastDump = (LONGLONG)KeQueryInterruptTime();
    LONGLONG Began = LastDump;
    ULONG UmdDumps = 0;
    BOOLEAN Dumps = N->Ordinal == 0 && !(F->Sched & W64_SCHED_SCAN_THREAD);
    W64_SUBMISSION S;

    KeSetPriorityThread(KeGetCurrentThread(), LOW_REALTIME_PRIORITY);
    TRACE("WRUN", F, N->Ordinal);
    Timeout.QuadPart = -10000000LL;     /* 1 s: the counter dump needs a pulse */
    for (;;) {
        BOOLEAN Got;

        (VOID)KeWaitForSingleObject(&N->WorkEvent, Executive, KernelMode, FALSE, &Timeout);
        if (F->StopWorker) {
            break;
        }
        WORKER_SCANOUT(F);
        do {
            ExAcquireFastMutex(&N->ExecMutex);
            Got = Dequeue(N, &S);
            if (Got) {
                LONGLONG E0 = PerfNow(), Busy;
                BOOLEAN Dwm = S.Ctx != NULL && S.Ctx->Device != NULL && PerfIsDwm(S.Ctx->Device->Process);
                TRACE_FEW("WDEQ", S.Fence, S.Base);
                if (S.Queued != 0) {
                    PerfAdd(Dwm ? PERF_QUEUE_DWM : PERF_QUEUE_OTHER, PerfUs(S.Queued, E0));
                }
                ExecSubmission(F, N, &S);
                SubmissionRelease(&S);
                Busy = PerfUs(E0, PerfNow());
                PerfAdd(PERF_BUSY, (ULONG)Busy);
                if (N->Ordinal == 0 && F->Nodes > 1) {
                    PerfAdd(PERF_BUSY_DWM, (ULONG)Busy);
                }
                TRACE_FEW("WEXE", S.Fence, ((ULONG64)S.Start << 32) | S.End);
                Complete(F, N, S.Fence);
                TRACE_FEW("WCMP", S.Fence, N->Ordinal);
            }
            HandlePreempt(F, N);
            ExReleaseFastMutex(&N->ExecMutex);
            /* flips between packets keep the vsync's address fresh (without a scanout thread) */
            WORKER_SCANOUT(F);
        } while (Got && !F->StopWorker);

        if (Dumps) {
            PeriodicDumps(F, &LastDump, Began, &UmdDumps);
        }
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* W64_SCHED_SCAN_THREAD: flips, repaints and cut 1's shows to the panel, away from the submissions; and the dumps */
static VOID W64ScanThread(PVOID Context)
{
    W64_FULL *F = (W64_FULL *)Context;
    LARGE_INTEGER Timeout;
    LONGLONG LastDump = (LONGLONG)KeQueryInterruptTime();
    LONGLONG Began = LastDump;
    ULONG UmdDumps = 0;

    /* (above the workers: a flip waits for no packet, and the copy's helpers run at 16 too) */
    KeSetPriorityThread(KeGetCurrentThread(), LOW_REALTIME_PRIORITY + 1);
    TRACE("WSCN", F, F->Bands);
    Timeout.QuadPart = -10000000LL;
    for (;;) {
        (VOID)KeWaitForSingleObject(&F->ScanEvent, Executive, KernelMode, FALSE, &Timeout);
        if (F->StopWorker) {
            break;
        }
        ProcessScanout(F, FALSE);
        PeriodicDumps(F, &LastDump, Began, &UmdDumps);
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* whoever does the scanout: a new flip, a repaint or a show is waiting */
static VOID ScanWake(W64_FULL *F)
{
    KeSetEvent((F->Sched & W64_SCHED_SCAN_THREAD) ? &F->ScanEvent : &F->Node[0].WorkEvent, 0, FALSE);
}

static VOID W64WakeDpc(PKDPC Dpc, PVOID Context, PVOID Arg1, PVOID Arg2)
{
    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(Arg1);
    UNREFERENCED_PARAMETER(Arg2);
    ScanWake((W64_FULL *)Context);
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
    if (gPerfShown != 0 && gPerfVsync < gPerfShown) {
        InterlockedExchange64((volatile LONG64 *)&gPerfVsync, PerfNow());   /* the first report of the new picture */
    }
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* adapter lifetime                                                                                                 */

/* the adapter's memory (not the carve-out) */
static VOID FullFree(W64_FULL *F)
{
    ULONG i;

    for (i = 0; i < W64_NODES_MAX; i++) {
        if (F->Node[i].Scratch != NULL) {
            ExFreePoolWithTag(F->Node[i].Scratch, WOA64_TAG);
        }
    }
    if (F->BlockHash != NULL) {
        ExFreePoolWithTag(F->BlockHash, WOA64_TAG);
    }
    if (F->ApPfn != NULL) {
        ExFreePoolWithTag(F->ApPfn, WOA64_TAG);
    }
    ExFreePoolWithTag(F, WOA64_TAG);
}

NTSTATUS Woa64FullAdd(PWOA64_DISPLAY Dev)
{
    W64_FULL *F;
    PHYSICAL_ADDRESS Low, High, Boundary;
    SIZE_T Size;

    F = (W64_FULL *)ExAllocatePool2 (POOL_FLAG_NON_PAGED, sizeof(*F), WOA64_TAG);
    if (F == NULL) {
        return STATUS_NO_MEMORY;
    }
    RtlZeroMemory(F, sizeof(*F));
    F->Dev = Dev;
    BoostOpen();
    F->Sched = gSchedConfig;
    F->Nodes = (F->Sched & W64_SCHED_NODES) ? min(max(W64_SCHED_NODES_OF(F->Sched), 2u), W64_NODES_MAX) : 1;
    F->Bands = min(max(W64_SCHED_BANDS_OF(F->Sched), 1u), W64_BANDS_MAX);
    gPerfNodes = F->Nodes;
    gPerfBands = F->Bands;
    {
        ULONG i;

        for (i = 0; i < F->Nodes; i++) {
            W64_NODE *N = &F->Node[i];

            N->F = F;
            N->Ordinal = i;
            KeInitializeSpinLock(&N->QueueLock);
            ExInitializeFastMutex(&N->ExecMutex);
            KeInitializeEvent(&N->WorkEvent, SynchronizationEvent, FALSE);
            N->Scratch = (PUCHAR)ExAllocatePool2 (POOL_FLAG_NON_PAGED, W64_DMA_SIZE, WOA64_TAG);
            if (N->Scratch == NULL) {
                while (i-- > 0) {
                    ExFreePoolWithTag(F->Node[i].Scratch, WOA64_TAG);
                }
                ExFreePoolWithTag(F, WOA64_TAG);
                return STATUS_NO_MEMORY;
            }
        }
    }
    ExInitializeFastMutex(&F->ScanLock);
    KeInitializeEvent(&F->ScanEvent, SynchronizationEvent, FALSE);
    F->BlockHash = (ULONG64 *)ExAllocatePool2 (POOL_FLAG_NON_PAGED, W64_BLOCKS_MAX * sizeof(ULONG64), WOA64_TAG);
    if (!gSysInit) {
        ExInitializeResourceLite(&gSysLock);
        InitializeListHead(&gSysList);
        gSysInit = TRUE;
    }
    KeInitializeSpinLock(&F->FakeIsrLock);
    KeInitializeSpinLock(&F->SyncLock);
    KeInitializeDpc(&F->WakeDpc, W64WakeDpc, F);

    F->ApPages = W64_APERTURE_SIZE >> PAGE_SHIFT;
    F->ApPfn = (PPFN_NUMBER)ExAllocatePool2 (POOL_FLAG_NON_PAGED, (SIZE_T)F->ApPages * sizeof(PFN_NUMBER), WOA64_TAG);
    if (F->ApPfn == NULL) {
        FullFree(F);
        return STATUS_NO_MEMORY;
    }
    RtlZeroMemory(F->ApPfn, (SIZE_T)F->ApPages * sizeof(PFN_NUMBER));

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
        FullFree(F);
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

static VOID StopThreads(W64_FULL *F);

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

    {
        ULONG i;

        for (i = 0; i < F->Nodes; i++) {
            F->Node[i].Head = 0;
            F->Node[i].Count = 0;
            F->Node[i].PreemptPending = FALSE;
            F->Node[i].AbortWait = 0;
            F->Node[i].Stalled = NULL;
            F->Node[i].Worker = NULL;
        }
    }
    F->VsyncOn = 0;
    F->StopWorker = 0;
    F->HashValid = FALSE;
    F->ScanThread = NULL;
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
    {
        ULONG i;

        Status = STATUS_SUCCESS;
        for (i = 0; i < F->Nodes + 1 && NT_SUCCESS(Status); i++) {
            BOOLEAN Scan = (i == F->Nodes);
            PKTHREAD *Where = Scan ? &F->ScanThread : &F->Node[i].Worker;

            if (Scan && !(F->Sched & W64_SCHED_SCAN_THREAD)) {
                break;
            }
            Status = PsCreateSystemThread(&Thread, THREAD_ALL_ACCESS, &Oa, NULL, NULL, Scan ? W64ScanThread : W64Worker,
                                          Scan ? (PVOID)F : (PVOID)&F->Node[i]);
            TRACE("FWRK", Status, i);
            if (NT_SUCCESS(Status)) {
                Status = ObReferenceObjectByHandle(Thread, THREAD_ALL_ACCESS, *PsThreadType, KernelMode,
                                                   (PVOID *)Where, NULL);
                ZwClose(Thread);
                if (!NT_SUCCESS(Status)) {
                    *Where = NULL;              /* (it runs but cannot be waited for: stopped below) */
                }
            }
        }
    }
    if (!NT_SUCCESS(Status)) {
        TRACE("FSTX", Status, __LINE__);
        StopThreads(F);
        (VOID)ExDeleteTimer(F->Timer, TRUE, TRUE, NULL);
        F->Timer = NULL;
        return Status;
    }
    /* the scanout helpers: without one, the worker copies that band itself */
    InterlockedExchange(&F->StopBands, 0);
    {
        ULONG i;

        for (i = 0; i + 1 < F->Bands; i++) {
            struct _W64_BAND *B = &F->Band[i];
            HANDLE Helper;

            B->F = F;
            B->Thread = NULL;
            KeInitializeEvent(&B->Go, SynchronizationEvent, FALSE);
            KeInitializeEvent(&B->Done, SynchronizationEvent, FALSE);
            if (NT_SUCCESS(PsCreateSystemThread(&Helper, THREAD_ALL_ACCESS, &Oa, NULL, NULL, W64BandThread, B))) {
                if (!NT_SUCCESS(ObReferenceObjectByHandle(Helper, THREAD_ALL_ACCESS, *PsThreadType, KernelMode,
                                                          (PVOID *)&B->Thread, NULL))) {
                    /* (it waits for a Go that never comes while this adapter runs, and ends with the next stop) */
                    B->Thread = NULL;
                }
                ZwClose(Helper);
            }
        }
    }
    InterlockedExchange(&F->Started, 1);
    InterlockedExchangePointer((PVOID volatile *)&gShowFull, F);
    return STATUS_SUCCESS;
}

/* the node workers and the scanout thread told to stop and waited for */
static VOID StopThreads(W64_FULL *F)
{
    ULONG i;

    InterlockedExchange(&F->StopWorker, 1);
    for (i = 0; i < F->Nodes; i++) {
        KeSetEvent(&F->Node[i].WorkEvent, 0, FALSE);
    }
    KeSetEvent(&F->ScanEvent, 0, FALSE);
    for (i = 0; i < F->Nodes; i++) {
        if (F->Node[i].Worker != NULL) {
            (VOID)KeWaitForSingleObject(F->Node[i].Worker, Executive, KernelMode, FALSE, NULL);
            ObDereferenceObject(F->Node[i].Worker);
            F->Node[i].Worker = NULL;
        }
    }
    if (F->ScanThread != NULL) {
        (VOID)KeWaitForSingleObject(F->ScanThread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(F->ScanThread);
        F->ScanThread = NULL;
    }
}

VOID Woa64FullStop(PWOA64_DISPLAY Dev)
{
    W64_FULL *F = Dev->Full;
    KIRQL OldIrql;

    if (F == NULL) {
        return;
    }
    TRACE("FSTP", F->Node[0].LastSubmitted, F->Node[0].LastCompleted);
    (VOID)InterlockedCompareExchangePointer((PVOID volatile *)&gShowFull, NULL, F);
    InterlockedExchange(&F->Started, 0);
    InterlockedExchange(&F->VsyncOn, 0);
    if (F->Timer != NULL) {
        (VOID)ExDeleteTimer(F->Timer, TRUE, TRUE, NULL);
        F->Timer = NULL;
    }
    StopThreads(F);
    InterlockedExchange(&F->StopBands, 1);
    {
        ULONG i;

        for (i = 0; i < W64_BANDS_MAX - 1; i++) {
            if (F->Band[i].F == NULL) {
                continue;                       /* (never started) */
            }
            KeSetEvent(&F->Band[i].Go, 0, FALSE);
            if (F->Band[i].Thread != NULL) {
                (VOID)KeWaitForSingleObject(F->Band[i].Thread, Executive, KernelMode, FALSE, NULL);
                ObDereferenceObject(F->Band[i].Thread);
                F->Band[i].Thread = NULL;
            }
        }
    }
    KeFlushQueuedDpcs();
    {
        ULONG i;

        for (i = 0; i < F->Nodes; i++) {
            KeAcquireSpinLock(&F->Node[i].QueueLock, &OldIrql);
            F->Node[i].Count = 0;
            F->Node[i].Head = 0;
            F->Node[i].PreemptPending = FALSE;
            KeReleaseSpinLock(&F->Node[i].QueueLock, OldIrql);
        }
    }
    /* nothing executes any more: release the UMD's waiting work */
    SyncDrop(F, NULL);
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
    if (gSysInit) {
        gSysInit = FALSE;
        ExDeleteResourceLite(&gSysLock);
    }
    Dev->Full = NULL;
    FullFree(F);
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
        ScanWake(F);
    }
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* QueryAdapterInfo                                                                                                 */

static ULONG PagingSegment(VOID)
{
    /* the aperture on both paths: (r132) the WDDMv2 memory manager makes its paging buffer pool in this segment at
       adapter start and refuses 0 or a segment that is not an aperture */
    return W64_SEG_APERTURE;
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
        /* (r130) not CPU visible: with SoftGPUAdapter the memory manager reads a CPU-visible memory segment's
           CpuTranslatedAddress as an MDL. Nothing is placed here; every allocation is behind the aperture. */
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
        /* (r130) not CPU visible: with SoftGPUAdapter the memory manager reads a CPU-visible memory segment's
           CpuTranslatedAddress as an MDL. Nothing is placed here; every allocation is behind the aperture. */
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
    Caps.ApertureSegmentCommitLimit = W64_APERTURE_SIZE;     /* the UMD's allocations all live in the aperture */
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
    Caps.SchedulingCaps.CancelCommandAware = gWddmCaps != 1;    /* with W64CancelCommand */
    Caps.MemoryManagementCaps.CrossAdapterResource = 1;
    /*
     * (r127) A primary of the UMD is CPU drawn and CPU read (our scanout copy). Without this, VidMm takes a cached
     * primary for one that needs the segment's CPU range (r124: creation fails) and an uncached one costs about
     * 1 us per 8 bytes read (r126/r127: 2 s per frame). With it primaries are plain section memory.
     */
    Caps.MemoryManagementCaps.SectionBackedPrimary = 1;
    Caps.MemoryManagementCaps.PagingNode = 0;
    if (gWddmCaps != 1) {
        /* WDDMv2: virtual contexts, as the software rasterizer's UMD wants them of a WDDMv2 adapter. "IoMmu" with no
           hardware: the memory manager adds a system memory segment of its own and calls nothing of an IOMMU. */
        Caps.MemoryManagementCaps.VirtualAddressingSupported = 1;
        Caps.MemoryManagementCaps.IoMmuSupported = 1;
    }
    Caps.GpuEngineTopology.NbAsymetricProcessingNodes = (gSchedConfig & W64_SCHED_NODES) ?
        min(max(W64_SCHED_NODES_OF(gSchedConfig), 2u), W64_NODES_MAX) : 1;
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
    case DXGKQAITYPE_UMDRIVERPRIVATE:
        /* the software rasterizer UMD: {revision, protocol version, flags (bit 0: WDDM2 protocol)} */
        if (Q->pOutputData == NULL || Q->OutputDataSize < 2 * sizeof(ULONG)) {
            Status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        RtlZeroMemory(Q->pOutputData, Q->OutputDataSize);
        ((ULONG *)Q->pOutputData)[0] = W64_UM_REVISION;
        ((ULONG *)Q->pOutputData)[1] = gWddmCaps != 1 ? W64_UM_VERSION2 : W64_UM_VERSION;
        if (gWddmCaps != 1 && Q->OutputDataSize >= 3 * sizeof(ULONG)) {
            ((ULONG *)Q->pOutputData)[2] = 1;
        }
        /* our UMD asks for more: its configuration (Parameters\UmdConfig) after the rasterizer's three ULONGs */
        if (Q->OutputDataSize >= W64UMD_CFG_QUERY_SIZE) {
            ((ULONG *)Q->pOutputData)[4] = W64UMD_CFG_MAGIC;
            ((ULONG *)Q->pOutputData)[5] = gUmdConfig;
        }
        TRACE_FEW("QUMP", Q->OutputDataSize, ((ULONG *)Q->pOutputData)[1]);
        Status = STATUS_SUCCESS;
        break;
    default:
        /* PHYSICALADAPTERCAPS, GPUMMUCAPS, UEFI ranges, ... */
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
    D = (W64_DEVICE *)ExAllocatePool2 (POOL_FLAG_NON_PAGED, sizeof(*D), WOA64_TAG);
    if (D == NULL) {
        return STATUS_NO_MEMORY;
    }
    RtlZeroMemory(D, sizeof(*D));
    D->Magic = W64_MAGIC_DEVICE;
    D->Flags = Flags;
    D->Dev = (PWOA64_DISPLAY)hAdapter;
    D->hRtDevice = pCreateDevice->hDevice;
    /* the UMD protocol only ever touches user memory of this process; released at DestroyDevice */
    D->Process = PsGetCurrentProcess();
    ObReferenceObject(D->Process);
    pCreateDevice->hDevice = D;
    if (PerfIsDwm(D->Process)) {
        LONG n = InterlockedIncrement(&gDwmDevices);

        if (n == 6 || n == 30) {
            InterlockedExchange64(&gTraceWindowEnd, (LONG64)(KeQueryInterruptTime() + 15000000ull));
        }
    }
    TRACE_FEW("CDEV", Flags, ProcessName8());
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY W64DestroyDevice(IN_CONST_HANDLE hDevice)
{
    W64_DEVICE *D = (W64_DEVICE *)hDevice;

    TRACE_FEW("DDEV", hDevice, ProcessName8());
    if (D == NULL || D->Magic != W64_MAGIC_DEVICE) {
        return STATUS_INVALID_PARAMETER;
    }
    /* SYNCs this device rendered but that never ran (process exit, discarded buffers): release the UMD's events */
    if (D->Dev != NULL && D->Dev->Full != NULL) {
        SyncDrop(D->Dev->Full, D);
    }
    D->Magic = W64_DEAD;
    D->CmdBuf = NULL;
    if (D->Process != NULL) {
        ObDereferenceObject(D->Process);
        D->Process = NULL;
    }
    ExFreePoolWithTag(D, WOA64_TAG);
    return STATUS_SUCCESS;
}

/* the allocation a standard type needs; also writes the pitch back where dxgkrnl wants it */
static NTSTATUS DescribeStandard(W64_FULL *F, DXGKARG_GETSTANDARDALLOCATIONDRIVERDATA *p, W64_ALLOC_INFO *I)
{
    ULONG Width, Height, Rows, Bpp;
    D3DDDIFORMAT Format;
    BOOLEAN Aperture = TRUE;        /* (r130) every allocation: system memory behind the aperture */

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
        Aperture = TRUE;                /* (r128) section backed, as every primary is with SectionBackedPrimary */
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
        p->AllocationPrivateDriverDataSize = max(sizeof(W64_ALLOC_INFO), sizeof(W64_UM_ALLOC_DATA));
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
    if (NT_SUCCESS(Status) && gOsBuild >= 22000 && gWddmCaps != 1 &&
        p->StandardAllocationType != D3DKMDT_STANDARDALLOCATION_SHAREDPRIMARYSURFACE &&
        p->AllocationPrivateDriverDataSize >= sizeof(W64_UM_ALLOC_DATA)) {
        /* Windows 11's rasterizer opens these surfaces itself and reads its own description of them: a plain 2D
           texture, as the system's software adapter writes it (CreateAllocation then takes it as a UMD allocation) */
        W64_UM_ALLOC_DATA U;
        ULONG Bytes = Info.Surf.Bpp != 0 ? Info.Surf.Bpp : 4;
        ULONG Pitch = (Info.Surf.Width * Bytes + 3) & ~3u;
        ULONG64 Size = (ULONG64)Pitch * Info.Surf.Height;

        /* the rasterizer lays a surface out from its width and format alone, and GDI draws into it with the pitch
           handed back here: both must be the rasterizer's own rules, per kind of surface */
        if (p->StandardAllocationType == D3DKMDT_STANDARDALLOCATION_GDISURFACE) {
            if (Info.GdiType == D3DKMDT_GDISURFACE_TEXTURE || Info.GdiType == D3DKMDT_GDISURFACE_TEXTURE_CPUVISIBLE) {
                Pitch = (((Info.Surf.Width + 1) & ~1u) * Bytes + 3) & ~3u;
                Size = ((ULONG64)Pitch * ((Info.Surf.Height + 1) & ~1u) + 15) & ~15ull;
            } else if (Info.GdiType == D3DKMDT_GDISURFACE_TEXTURE_CROSSADAPTER ||
                       Info.GdiType == D3DKMDT_GDISURFACE_TEXTURE_CPUVISIBLE_CROSSADAPTER) {
                Pitch = (Pitch + 127) & ~127u;
                Size = (ULONG64)Pitch * ((Info.Surf.Height + 3) & ~3u);
            }
            p->pCreateGdiSurfaceData->Pitch = Pitch;
        } else if (p->StandardAllocationType == D3DKMDT_STANDARDALLOCATION_SHADOWSURFACE) {
            p->pCreateShadowSurfaceData->Pitch = Pitch;
        } else {
            p->pCreateStagingSurfaceData->Pitch = Pitch;
        }
        Info.Surf.Pitch = Pitch;
        Info.Surf.Size = Size;
        RtlZeroMemory(&U, sizeof(U));
        U.Dimension = 3;
        U.Width = Info.Surf.Width;
        U.Height = Info.Surf.Height;
        U.Depth = 1;
        U.DxgiFormat = Info.Format == D3DDDIFMT_A8R8G8B8 ? 87u : Info.Format == D3DDDIFMT_X8R8G8B8 ? 88u : 0u;
        U.Pitch = Info.Surf.Pitch;
        U.Size = (ULONG)Info.Surf.Size;
        U.ArraySize = 1;
        U.MipLevels = 1;
        U.BindFlags = 0x28;             /* render target, shader resource */
        U.SampleCount = 1;
        switch (p->StandardAllocationType) {
        case D3DKMDT_STANDARDALLOCATION_SHADOWSURFACE:
            U.Flags = 2;
            break;
        case D3DKMDT_STANDARDALLOCATION_STAGINGSURFACE:
            U.Flags = 4;
            break;
        default:
            U.Flags = (Info.GdiType == D3DKMDT_GDISURFACE_TEXTURE_CROSSADAPTER ||
                       Info.GdiType == D3DKMDT_GDISURFACE_TEXTURE_CPUVISIBLE_CROSSADAPTER) ? 0xA08u : 8u;
            if (Info.GdiType == D3DKMDT_GDISURFACE_EXISTINGSYSMEM) {
                U.Flags |= 0x20;
            }
            break;
        }
        RtlCopyMemory(p->pAllocationPrivateDriverData, &U, sizeof(U));
        p->AllocationPrivateDriverDataSize = sizeof(U);
        if (p->pResourcePrivateDriverData != NULL) {
            W64_RES_INFO *R = (W64_RES_INFO *)p->pResourcePrivateDriverData;
            R->Magic = W64_MAGIC_RESINFO;
            R->Reserved = 0;
            p->ResourcePrivateDriverDataSize = sizeof(W64_RES_INFO);
        }
    } else if (NT_SUCCESS(Status)) {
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
        if (Std == (ULONG)D3DKMDT_STANDARDALLOCATION_GDISURFACE) {
            InterlockedExchange64(&gTraceWindowEnd, (LONG64)(KeQueryInterruptTime() + 15000000ull));
        }
    }
    return Status;
}

/* undo the W64_SEG_SYSTEM mapping of an allocation, if it has one */
static VOID SysUnmap(W64_ALLOC *A)
{
    if (!gSysInit) {
        return;
    }
    KeEnterCriticalRegion();
    ExAcquireResourceExclusiveLite(&gSysLock, TRUE);
    if (A->SysMdl != NULL) {
        InterlockedIncrement(&A->Moves);
        RemoveEntryList(&A->SysLink);
        MmUnmapLockedPages(A->SysBase, A->SysMdl);
        A->SysMdl = NULL;
        A->SysBase = NULL;
        A->SysVa = NULL;
        A->SysBytes = 0;
    }
    ExReleaseResourceLite(&gSysLock);
    KeLeaveCriticalRegion();
}

/* MAP_APERTURE_SEGMENT into a segment that is not ours: keep the pages mapped for the worker */
static VOID SysMap(W64_ALLOC *A, PMDL Mdl, SIZE_T MdlOffset, SIZE_T Pages)
{
    SIZE_T MdlPages = ADDRESS_AND_SIZE_TO_SPAN_PAGES(MmGetMdlVirtualAddress(Mdl), MmGetMdlByteCount(Mdl));
    PVOID Base;

    TRACE_FEW("BPSM", ((ULONG64)Mdl->MdlFlags << 48) | ((ULONG64)MdlOffset << 24) | Pages,
              ((ULONG64)MdlPages << 32) | (ULONG)A->Info.Surf.Size);
    if (MdlOffset > MdlPages || Pages > MdlPages - MdlOffset) {
        TRACE_FEW("BPMX", __LINE__, MdlPages);
        return;
    }
    if ((Mdl->MdlFlags & (MDL_PAGES_LOCKED | MDL_SOURCE_IS_NONPAGED_POOL | MDL_PARTIAL)) == 0) {
        TRACE_FEW("BPML", Mdl->MdlFlags, Mdl->Process);
        return;
    }
    SysUnmap(A);
    Base = MmMapLockedPagesSpecifyCache(Mdl, KernelMode, MmCached, NULL, FALSE,
                                        NormalPagePriority | MdlMappingNoExecute);
    if (Base == NULL) {
        TRACE_FEW("BPMX", __LINE__, MdlPages);
        return;
    }
    KeEnterCriticalRegion();
    ExAcquireResourceExclusiveLite(&gSysLock, TRUE);
    A->SysMdl = Mdl;
    A->SysBase = Base;
    A->SysVa = (PUCHAR)Base + MdlOffset * PAGE_SIZE;
    A->SysBytes = Pages * PAGE_SIZE - (MdlOffset == 0 ? MmGetMdlByteOffset(Mdl) : 0);
    InsertTailList(&gSysList, &A->SysLink);
    InterlockedIncrement(&A->Moves);
    ExReleaseResourceLite(&gSysLock);
    KeLeaveCriticalRegion();
}

static VOID FreeAlloc(W64_FULL *F, W64_ALLOC *A)
{
    SysUnmap(A);
    if (A->Kind == W64_KIND_UMD && F != NULL) {
        InterlockedDecrement(&F->Cnt.UmAllocs);
    }
    PendDrop(A);
    A->Magic = W64_DEAD;
    ExFreePoolWithTag(A, WOA64_TAG);
}

static VOID FreeAllocations(W64_FULL *F, const DXGKARG_CREATEALLOCATION *p, ULONG Count)
{
    ULONG i;

    for (i = 0; i < Count; i++) {
        W64_ALLOC *A = AllocFromHandle(p->pAllocationInfo[i].hAllocation);
        if (A != NULL) {
            FreeAlloc(F, A);
        }
        p->pAllocationInfo[i].hAllocation = NULL;
    }
}

/*
 * The UMD's allocation data (any process may send anything): the allocation it asks for, in the aperture. The
 * surface description we keep is only used by our own blts and scanout, which check it again (SurfUsable).
 */
static NTSTATUS DescribeUmAlloc(const W64_UM_ALLOC_DATA *U, W64_ALLOC *A)
{
    ULONG Bpp;

    if (U->Size == 0 || U->Size > W64_APERTURE_SIZE) {
        TRACE_FEW("CUMX", U->Size, __LINE__);
        return STATUS_INVALID_PARAMETER;
    }
    if (U->Dimension == 1) {
        if (U->Height != 1 || U->Depth != 1) {
            TRACE_FEW("CUMX", U->Dimension, __LINE__);
            return STATUS_INVALID_PARAMETER;
        }
    } else if (U->Width - 1 > 0x7FFFFFu || U->Height - 1 > 0x7FFFFFu || U->Depth - 1 > 0x7FFu) {
        TRACE_FEW("CUMX", ((ULONG64)U->Width << 32) | U->Height, __LINE__);
        return STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(&A->Info, sizeof(A->Info));
    A->Info.Magic = W64_MAGIC_ALLOCINFO;
    A->Info.SegmentSet = W64_SEGSET_APERTURE;
    A->Info.Format = DxgiToDdi(U->DxgiFormat, &Bpp);
    A->Info.Surf.Width = U->Width;
    A->Info.Surf.Height = U->Height;
    A->Info.Surf.Pitch = U->Pitch;
    /* only a plain 2D texture of 32-bit pixels is something our blts and the scanout copy may touch */
    A->Info.Surf.Bpp = (U->Dimension == 3 && U->SampleCount <= 1) ? Bpp : 0;
    A->Info.Surf.Size = ((ULONG64)U->Size + PAGE_SIZE - 1) & ~(ULONG64)(PAGE_SIZE - 1);
    A->UmFlags = U->Flags;
    A->DxgiFormat = U->DxgiFormat;
    A->Samples = U->SampleCount != 0 ? U->SampleCount : 1;
    A->Alpha8 = U->Dimension == 3 && U->SampleCount <= 1 && U->DxgiFormat == 65;
    A->Rotation = D3DDDI_ROTATION_IDENTITY;
    if (U->Flags & (W64_UMF_PRIMARY | W64_UMF_KERNEL_PRIMARY)) {
        A->Info.VidPnSourceId = U->VidPnSourceId;
        A->Info.Refresh = U->Refresh;
        if (U->Rotation >= D3DDDI_ROTATION_IDENTITY && U->Rotation <= D3DDDI_ROTATION_270) {
            A->Rotation = U->Rotation;
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY W64CreateAllocation(IN_CONST_HANDLE hAdapter,
                                             INOUT_PDXGKARG_CREATEALLOCATION pCreateAllocation)
{
    DXGKARG_CREATEALLOCATION *p = pCreateAllocation;
    W64_FULL *F = ((PWOA64_DISPLAY)hAdapter)->Full;
    W64_RESOURCE *Res = NULL;
    ULONG i;

    if (p == NULL || p->NumAllocations == 0 || p->pAllocationInfo == NULL) {
        TRACE_FEW("CALX", STATUS_INVALID_PARAMETER, __LINE__);
        return STATUS_INVALID_PARAMETER;
    }
    for (i = 0; i < p->NumAllocations; i++) {
        DXGK_ALLOCATIONINFO *Ai = &p->pAllocationInfo[i];
        const W64_ALLOC_INFO *I = (const W64_ALLOC_INFO *)Ai->pPrivateDriverData;
        W64_ALLOC *A;
        NTSTATUS Status;

        /* our own description is told by its magic (dxgkrnl passes the size the first pass of
           GetStandardAllocationDriverData asked for, which is the larger of the two); a UMD's begins with a dimension */
        if (Ai->pPrivateDriverData != NULL && Ai->PrivateDriverDataSize == W64_UM_ALLOC_DATA_SIZE &&
            I->Magic != W64_MAGIC_ALLOCINFO) {
            /* described by the software rasterizer UMD: lockable system memory behind the aperture */
            const W64_UM_ALLOC_DATA *U = (const W64_UM_ALLOC_DATA *)Ai->pPrivateDriverData;

            A = (W64_ALLOC *)ExAllocatePool2 (POOL_FLAG_NON_PAGED, sizeof(*A), WOA64_TAG);
            if (A == NULL) {
                TRACE_FEW("CALX", STATUS_NO_MEMORY, __LINE__);
                FreeAllocations(F, p, i);
                return STATUS_NO_MEMORY;
            }
            RtlZeroMemory(A, sizeof(*A));
            Status = DescribeUmAlloc(U, A);
            if (!NT_SUCCESS(Status)) {
                ExFreePoolWithTag(A, WOA64_TAG);
                FreeAllocations(F, p, i);
                return Status;
            }
            A->Magic = W64_MAGIC_ALLOC;
            A->Kind = W64_KIND_UMD;
            if (F != NULL) {
                InterlockedIncrement(&F->Cnt.UmAllocs);
            }
            Ai->Alignment = PAGE_SIZE;
            Ai->Size = (SIZE_T)A->Info.Surf.Size;
            Ai->PitchAlignedSize = 0;
            Ai->HintedBank.Value = 0;
            Ai->PreferredSegment.Value = 0;
            Ai->PreferredSegment.SegmentId0 = (A->Info.SegmentSet == W64_SEGSET_APERTURE) ? W64_SEG_APERTURE :
                                                                                            W64_SEG_MEMORY;
            Ai->SupportedReadSegmentSet = A->Info.SegmentSet;
            Ai->SupportedWriteSegmentSet = A->Info.SegmentSet;
            Ai->EvictionSegmentSet = 0;
            Ai->MaximumRenamingListLength = 0;
            Ai->hAllocation = A;
            Ai->Flags.Value = 0;
            Ai->Flags.CpuVisible = 1;                   /* the UMD keeps every allocation locked and draws into it */
            Ai->Flags.Cached = (U->Flags & W64_UMF_UNCACHED) == 0;
            /* virtual addressing: without this the memory manager keeps the allocation in a segment of its own and
               tells nobody where its pages are; with it the allocation stays behind our aperture */
            Ai->Flags.AccessedPhysically = gWddmCaps != 1;
            Ai->pAllocationUsageHint = NULL;
            Ai->AllocationPriority = (U->Flags & (W64_UMF_PRIMARY | W64_UMF_KERNEL_PRIMARY)) ?
                                     D3DDDI_ALLOCATIONPRIORITY_HIGH : D3DDDI_ALLOCATIONPRIORITY_NORMAL;
            TRACE_FEW("CUMA", ((ULONG64)U->Width << 32) | U->Height, ((ULONG64)U->Flags << 32) | U->DxgiFormat);
            continue;
        }

        /* else only what GetStandardAllocationDriverData described */
        if (I == NULL || Ai->PrivateDriverDataSize < sizeof(W64_ALLOC_INFO) || I->Magic != W64_MAGIC_ALLOCINFO ||
            I->Surf.Size == 0) {
            TRACE_FEW("CALX", ((ULONG64)Ai->PrivateDriverDataSize << 32) | (I != NULL ? I->Magic : 0), __LINE__);
            FreeAllocations(F, p, i);
            return STATUS_INVALID_PARAMETER;
        }
        A = (W64_ALLOC *)ExAllocatePool2 (POOL_FLAG_NON_PAGED, sizeof(*A), WOA64_TAG);
        if (A == NULL) {
            TRACE_FEW("CALX", STATUS_NO_MEMORY, __LINE__);
            FreeAllocations(F, p, i);
            return STATUS_NO_MEMORY;
        }
        RtlZeroMemory(A, sizeof(*A));
        A->Magic = W64_MAGIC_ALLOC;
        A->Kind = W64_KIND_STANDARD;
        A->Info = *I;
        A->Samples = 1;
        A->Rotation = D3DDDI_ROTATION_IDENTITY;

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
            /* (r128) section backed: plain system memory behind the aperture, CPU visible and cached */
            Ai->Flags.CpuVisible = 1;
            Ai->Flags.Cached = 1;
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
        if (gWddmCaps != 1 && !Ai->Flags.ExistingSysMem) {
            Ai->Flags.AccessedPhysically = 1;       /* as for the UMD's allocations */
        }
        TRACE_FEW("CALC", p->NumAllocations | (I->StdType << 8) | (I->GdiType << 16) | ((ULONG64)Ai->Flags.Value << 32),
                  (I->Surf.Size << 8) | I->SegmentSet);
    }
    if (p->Flags.Resource && p->hResource == NULL) {
        Res = (W64_RESOURCE *)ExAllocatePool2 (POOL_FLAG_NON_PAGED, sizeof(*Res), WOA64_TAG);
        if (Res == NULL) {
            TRACE_FEW("CALX", STATUS_NO_MEMORY, __LINE__);
            FreeAllocations(F, p, p->NumAllocations);
            return STATUS_NO_MEMORY;
        }
        Res->Magic = W64_MAGIC_RESOURCE;
        Res->Reserved = 0;
        p->hResource = Res;
    }
    PendSet(p);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY W64DestroyAllocation(IN_CONST_HANDLE hAdapter,
                                              IN_CONST_PDXGKARG_DESTROYALLOCATION pDestroyAllocation)
{
    const DXGKARG_DESTROYALLOCATION *p = pDestroyAllocation;
    W64_FULL *F = ((PWOA64_DISPLAY)hAdapter)->Full;
    ULONG i;

    if (p == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    TRACE_FEW("DALC", p->NumAllocations, p->Flags.Value);
    for (i = 0; i < p->NumAllocations && p->pAllocationList != NULL; i++) {
        W64_ALLOC *A = AllocFromHandle(p->pAllocationList[i]);
        if (A != NULL) {
            FreeAlloc(F, A);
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
    /* a pre-rotated UMD primary is stored rotated: describe it in the mode's orientation */
    if ((A->UmFlags & W64_UMF_ROTATED) &&
        (A->Rotation == D3DDDI_ROTATION_90 || A->Rotation == D3DDDI_ROTATION_270)) {
        pDescribeAllocation->Width = A->Info.Surf.Height;
        pDescribeAllocation->Height = A->Info.Surf.Width;
    }
    pDescribeAllocation->Format = A->Info.Format;
    pDescribeAllocation->MultisampleMethod.NumSamples = A->Samples;
    pDescribeAllocation->MultisampleMethod.NumQualityLevels = 0;
    pDescribeAllocation->RefreshRate = A->Info.Refresh;
    pDescribeAllocation->PrivateDriverFormatAttribute = 0;
    pDescribeAllocation->Rotation = (D3DDDI_ROTATION)A->Rotation;
    TRACE_FEW("DSAL", ((ULONG64)A->Info.Surf.Width << 32) | A->Info.Surf.Height, A->Info.Format);
    return STATUS_SUCCESS;
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* step A2: allocations a process opened (shared surfaces of other processes), found and read for the replay        */

static VOID OpenListAdd(W64_OPENALLOC *O)
{
    KIRQL Irql;

    KeAcquireSpinLock(&gOpenLock, &Irql);
    InsertTailList(&gOpenList, &O->Link);
    KeReleaseSpinLock(&gOpenLock, Irql);
}

static VOID OpenListRemove(W64_OPENALLOC *O)
{
    KIRQL Irql;

    KeAcquireSpinLock(&gOpenLock, &Irql);
    RemoveEntryList(&O->Link);
    InitializeListHead(&O->Link);
    KeReleaseSpinLock(&gOpenLock, Irql);
}

/* what is known of the allocation Process opened as Km, copied out under the lock (the allocation itself may go
   away after: what reads it maps its memory through MapSeg, which checks the range is still an allocation's, or
   checks Moves after) */
typedef struct _W64_OPENED {
    W64_FULL   *F;
    W64_ALLOC  *A;                  /* (a key only after the lock: never dereferenced) */
    W64_SURF    Surf;
    ULONG       Format;
    PUCHAR      SysVa;
    PMDL        SysMdl;
    LONGLONG    ApAddr;
    LONGLONG    MemAt;              /* segment address + 1, 0: not in the memory segment */
    LONG        Moves;
    BOOLEAN     Alpha8;
} W64_OPENED;

static BOOLEAN OpenedFind(PEPROCESS Process, ULONG Km, W64_OPENED *Out)
{
    PLIST_ENTRY L;
    BOOLEAN Found = FALSE;
    KIRQL Irql;

    KeAcquireSpinLock(&gOpenLock, &Irql);
    for (L = gOpenList.Flink; L != &gOpenList; L = L->Flink) {
        W64_OPENALLOC *O = CONTAINING_RECORD(L, W64_OPENALLOC, Link);

        if (O->Process == Process && O->hKmAllocation == Km && O->Alloc != NULL && O->Alloc->Magic == W64_MAGIC_ALLOC &&
            O->Full != NULL) {
            Out->F = O->Full;
            Out->A = O->Alloc;
            Out->Moves = O->Alloc->Moves;
            KeMemoryBarrier();
            Out->Surf = O->Alloc->Info.Surf;
            Out->Format = O->Alloc->DxgiFormat;
            Out->SysVa = O->Alloc->SysVa;
            Out->SysMdl = O->Alloc->SysMdl;
            Out->ApAddr = O->Alloc->ApAddr;
            Out->MemAt = O->Alloc->MemAt;
            Out->Alpha8 = O->Alloc->Alpha8;
            Found = TRUE;
            break;
        }
    }
    KeReleaseSpinLock(&gOpenLock, Irql);
    return Found;
}

/* A is still in gSysList with that MDL (gSysLock held: through a MapSeg of system memory): A may be dereferenced */
static BOOLEAN SysListHas(const W64_ALLOC *A, PMDL Mdl)
{
    PLIST_ENTRY L;

    for (L = gSysList.Flink; L != &gSysList; L = L->Flink) {
        if (CONTAINING_RECORD(L, W64_ALLOC, SysLink) == A) {
            return A->SysMdl == Mdl;
        }
    }
    return FALSE;
}

/* where it is now: W64_SEG_SYSTEM, W64_SEG_APERTURE, W64_SEG_MEMORY or 0 (nowhere the CPU reaches) */
static ULONG OpenedSeg(const W64_OPENED *O)
{
    if (O->SysVa != NULL) {
        return W64_SEG_SYSTEM;
    }
    if (O->ApAddr != 0) {
        return W64_SEG_APERTURE;
    }
    if (O->MemAt != 0 && O->F->CarveVa != NULL && (ULONG64)(O->MemAt - 1) < O->F->CarveSize &&
        O->Surf.Size <= O->F->CarveSize - (ULONG64)(O->MemAt - 1)) {
        return W64_SEG_MEMORY;
    }
    return 0;
}

/* the same allocation, not moved since O was taken */
static BOOLEAN OpenedStill(PEPROCESS Process, ULONG Km, const W64_OPENED *O)
{
    W64_OPENED Again;

    return OpenedFind(Process, Km, &Again) && Again.A == O->A && Again.Moves == O->Moves;
}

/* bytes a pixel of an opened allocation the replay may read: 4; 1, an A8 texture (read as 32-bit pixels 0, 0, 0, A,
   what a view of it samples); 0: not readable */
static ULONG OpenedBytes(const W64_OPENED *O)
{
    if (SurfUsable(&O->Surf)) {
        return 4;
    }
    if (O->Alpha8 && O->Surf.Width != 0 && O->Surf.Height != 0 && O->Surf.Width <= W64_MAX_DIM &&
        O->Surf.Height <= W64_MAX_DIM && O->Surf.Pitch >= O->Surf.Width &&
        (ULONG64)O->Surf.Pitch * (O->Surf.Height - 1) + O->Surf.Width <= O->Surf.Size) {
        return 1;
    }
    return 0;
}

/* a row of the allocation as 32-bit pixels */
static VOID SurfRow(UCHAR *Dst, const UCHAR *Src, ULONG Width, ULONG Bytes)
{
    ULONG x;

    if (Bytes == 4) {
        RtlCopyMemory(Dst, Src, (SIZE_T)Width * 4);
        return;
    }
    for (x = 0; x < Width; x++) {
        ((ULONG UNALIGNED *)Dst)[x] = (ULONG)Src[x] << 24;
    }
}

/* the allocation behind a handle of that process, as W64ReplayFlip names allocations (a key only); NULL: unknown */
PVOID W64SurfaceKey(PEPROCESS Process, ULONG Km)
{
    W64_OPENED O;

    return OpenedFind(Process, Km, &O) ? (PVOID)O.A : NULL;
}

NTSTATUS W64SurfaceDescribe(PEPROCESS Process, ULONG Km, W64_SURFACE_DESC *Out)
{
    W64_OPENED O;
    ULONG Bytes;

    RtlZeroMemory(Out, sizeof(*Out));
    if (!OpenedFind(Process, Km, &O)) {
        return STATUS_NOT_FOUND;
    }
    Bytes = OpenedBytes(&O);
    if (Bytes == 0) {
        return STATUS_NOT_SUPPORTED;
    }
    Out->Width = O.Surf.Width;
    Out->Height = O.Surf.Height;
    Out->Pitch = O.Surf.Pitch;
    Out->Bpp = Bytes;
    Out->Format = O.Format;
    Out->Segment = OpenedSeg(&O);
    return STATUS_SUCCESS;
}

/* the aperture pages M maps (MapSeg of Addr) are still the ones the aperture shows there: VidMm may unmap the range
   (or map other pages) while we copy. Our mapping cannot fault then (it maps the physical pages themselves, which stay
   memory), but what was read may be stale or another owner's: the copy is thrown away */
static BOOLEAN ApStill(W64_FULL *F, const W64_MAP *M, LONGLONG Addr)
{
    ULONG64 Off = (ULONG64)Addr;
    PPFN_NUMBER Pfn;
    SIZE_T i, Pages, First;

    if (M->Mdl == NULL) {
        return FALSE;
    }
    if (Off >= W64_APERTURE_BASE) {
        Off -= W64_APERTURE_BASE;
    }
    First = (SIZE_T)(Off >> PAGE_SHIFT);
    Pages = ADDRESS_AND_SIZE_TO_SPAN_PAGES(MmGetMdlVirtualAddress(M->Mdl), MmGetMdlByteCount(M->Mdl));
    Pfn = MmGetMdlPfnArray(M->Mdl);
    KeMemoryBarrier();
    for (i = 0; i < Pages; i++) {
        if (First + i >= F->ApPages || ((volatile PFN_NUMBER *)F->ApPfn)[First + i] != Pfn[i]) {
            return FALSE;
        }
    }
    return TRUE;
}

#define W64_SURF_BATCH_BYTES    (1024u * 1024u)     /* system memory: gSysLock held for this much copying at most */

/* Width x Height pixels of the allocation into Dst as 32-bit pixels (rows of DstPitch bytes); PASSIVE_LEVEL.
 * System memory: in batches of about 1 MiB of rows, gSysLock (shared) taken for each batch only, and the allocation
 * found again before each (not moved, or the copy fails): an allocation created or destroyed meanwhile waits for one
 * batch, not the whole surface. The aperture: mapped once (no lock is held), its pages checked after. The memory
 * segment (the carve-out, ours for good: no lock, nothing to map): copied, then checked not moved meanwhile.
 * STATUS_RETRY: it moved during the copy (the copy is not to be used) */
NTSTATUS W64SurfaceCopy(PEPROCESS Process, ULONG Km, UCHAR *Dst, ULONG DstPitch, ULONG Width, ULONG Height)
{
    W64_OPENED O;
    W64_MAP M;
    PUCHAR Va;
    ULONG y, y0, Rows, Seg, Bytes;
    BOOLEAN Ok;

    if (!OpenedFind(Process, Km, &O)) {
        return STATUS_NOT_FOUND;
    }
    Bytes = OpenedBytes(&O);
    if (Bytes == 0 || O.Surf.Width != Width || O.Surf.Height != Height || DstPitch < Width * 4) {
        return STATUS_NOT_SUPPORTED;
    }
    Seg = OpenedSeg(&O);
    if (Seg == W64_SEG_SYSTEM || Seg == W64_SEG_MEMORY) {
        Rows = W64_SURF_BATCH_BYTES / O.Surf.Pitch;
        if (Rows == 0) {
            Rows = 1;
        }
        for (y0 = 0; y0 < Height; y0 += Rows) {
            ULONG n = Height - y0 < Rows ? Height - y0 : Rows;

            if (y0 != 0 && !OpenedStill(Process, Km, &O)) {
                return STATUS_RETRY;                /* moved or gone during the copy */
            }
            if (Seg == W64_SEG_SYSTEM) {
                Va = MapSeg(O.F, W64_SEG_SYSTEM, (LONGLONG)(ULONG_PTR)(O.SysVa + (SIZE_T)y0 * O.Surf.Pitch),
                            (ULONG64)O.Surf.Pitch * (n - 1) + (ULONG64)Width * Bytes, &M);
            } else {
                Va = MapSeg(O.F, W64_SEG_MEMORY, O.MemAt - 1 + (LONGLONG)y0 * O.Surf.Pitch,
                            (ULONG64)O.Surf.Pitch * (n - 1) + (ULONG64)Width * Bytes, &M);
            }
            if (Va == NULL) {
                return STATUS_INVALID_ADDRESS;
            }
            for (y = 0; y < n; y++) {
                SurfRow(Dst + (SIZE_T)(y0 + y) * DstPitch, Va + (SIZE_T)y * O.Surf.Pitch, Width, Bytes);
            }
            UnmapSeg(&M);
        }
        return OpenedStill(Process, Km, &O) ? STATUS_SUCCESS : STATUS_RETRY;
    }
    if (Seg != W64_SEG_APERTURE) {
        return STATUS_DEVICE_NOT_READY;             /* in no segment the CPU reaches (or not resident) */
    }
    Va = MapSeg(O.F, W64_SEG_APERTURE, O.ApAddr, O.Surf.Size, &M);
    if (Va == NULL) {
        return STATUS_INVALID_ADDRESS;
    }
    for (y = 0; y < Height; y++) {
        SurfRow(Dst + (SIZE_T)y * DstPitch, Va + (SIZE_T)y * O.Surf.Pitch, Width, Bytes);
    }
    Ok = ApStill(O.F, &M, O.ApAddr) && OpenedStill(Process, Km, &O);
    UnmapSeg(&M);
    return Ok ? STATUS_SUCCESS : STATUS_RETRY;
}

/* step B0 (kept address space): the physical pages of the allocation, for the GPU to read in place. Pfn gets up to
 * Most page numbers from the page of its first byte; *Offset that byte's offset in its page; *Pitch, *Moves the
 * allocation's (W64SurfaceStill compares Moves after the job). Clean(Ctx, Va, Bytes) is called over the memory
 * through a kernel mapping first, so what the processors wrote is in memory for the GPU (it does not snoop them).
 * PASSIVE_LEVEL */
NTSTATUS W64SurfacePages(PEPROCESS Process, ULONG Km, ULONG Width, ULONG Height, PFN_NUMBER *Pfn, ULONG Most,
                         ULONG *Pages, ULONG *Offset, ULONG *Pitch, LONG *Moves, W64_CLEAN Clean, PVOID Ctx)
{
    W64_OPENED O;
    W64_MAP M;
    PUCHAR Va = NULL;
    ULONG64 Bytes, Phys;
    ULONG Seg, i, n;
    NTSTATUS Status = STATUS_SUCCESS;

    *Pages = 0;
    if (!OpenedFind(Process, Km, &O)) {
        return STATUS_NOT_FOUND;
    }
    if (!SurfUsable(&O.Surf) || O.Surf.Width != Width || O.Surf.Height != Height) {
        return STATUS_NOT_SUPPORTED;
    }
    Bytes = (ULONG64)O.Surf.Pitch * (Height - 1) + (ULONG64)Width * 4;
    Seg = OpenedSeg(&O);
    if (Seg == W64_SEG_MEMORY) {
        Phys = (ULONG64)O.F->CarvePhys.QuadPart + (ULONG64)(O.MemAt - 1);
        *Offset = (ULONG)(Phys & (PAGE_SIZE - 1));
        n = (ULONG)((*Offset + Bytes + PAGE_SIZE - 1) >> PAGE_SHIFT);
        if (n > Most) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        for (i = 0; i < n; i++) {
            Pfn[i] = (PFN_NUMBER)((Phys >> PAGE_SHIFT) + i);
        }
        Va = MapSeg(O.F, W64_SEG_MEMORY, O.MemAt - 1, Bytes, &M);
    } else if (Seg == W64_SEG_APERTURE) {
        ULONG64 Off = (ULONG64)O.ApAddr - W64_APERTURE_BASE;

        if ((ULONG64)O.ApAddr < W64_APERTURE_BASE) {
            return STATUS_NOT_SUPPORTED;
        }
        Va = MapSeg(O.F, W64_SEG_APERTURE, O.ApAddr, Bytes, &M);
        if (Va == NULL) {
            return STATUS_INVALID_ADDRESS;
        }
        *Offset = (ULONG)(Off & (PAGE_SIZE - 1));
        n = (ULONG)ADDRESS_AND_SIZE_TO_SPAN_PAGES(MmGetMdlVirtualAddress(M.Mdl), MmGetMdlByteCount(M.Mdl));
        if (n > Most) {
            Status = STATUS_BUFFER_TOO_SMALL;
        } else {
            RtlCopyMemory(Pfn, MmGetMdlPfnArray(M.Mdl), (SIZE_T)n * sizeof(PFN_NUMBER));
        }
    } else if (Seg == W64_SEG_SYSTEM) {
        Va = MapSeg(O.F, W64_SEG_SYSTEM, (LONGLONG)(ULONG_PTR)O.SysVa, Bytes, &M);  /* (gSysLock held: SysMdl stays) */
        if (Va == NULL) {
            return STATUS_INVALID_ADDRESS;
        }
        *Offset = (ULONG)((ULONG_PTR)O.SysVa & (PAGE_SIZE - 1));
        n = (ULONG)((*Offset + Bytes + PAGE_SIZE - 1) >> PAGE_SHIFT);
        if (n > Most) {
            Status = STATUS_BUFFER_TOO_SMALL;
        } else if (!SysListHas(O.A, O.SysMdl)) {
            Status = STATUS_RETRY;              /* (gone or mapped again since OpenedFind) */
        } else {
            /* the MDL's pages from the one of the first byte (SysBase maps the MDL from its first page) */
            SIZE_T First = (SIZE_T)(((ULONG_PTR)O.SysVa - ((ULONG_PTR)O.A->SysBase & ~(ULONG_PTR)(PAGE_SIZE - 1))) >>
                                    PAGE_SHIFT);
            SIZE_T MdlPages = ADDRESS_AND_SIZE_TO_SPAN_PAGES(MmGetMdlVirtualAddress(O.SysMdl),
                                                             MmGetMdlByteCount(O.SysMdl));

            if (First + n > MdlPages) {
                Status = STATUS_RETRY;
            } else {
                RtlCopyMemory(Pfn, MmGetMdlPfnArray(O.SysMdl) + First, (SIZE_T)n * sizeof(PFN_NUMBER));
            }
        }
    } else {
        return STATUS_DEVICE_NOT_READY;
    }
    if (Va == NULL) {
        return STATUS_INVALID_ADDRESS;
    }
    if (NT_SUCCESS(Status) && Clean != NULL) {
        Clean(Ctx, Va, (SIZE_T)Bytes);
    }
    UnmapSeg(&M);
    if (NT_SUCCESS(Status)) {
        *Pages = n;
        *Pitch = O.Surf.Pitch;
        *Moves = O.Moves;
        if (!OpenedStill(Process, Km, &O)) {
            Status = STATUS_RETRY;
        }
    }
    return Status;
}

/* not moved since W64SurfacePages gave Moves (the GPU read what it was given) */
BOOLEAN W64SurfaceStill(PEPROCESS Process, ULONG Km, LONG Moves)
{
    W64_OPENED O;

    return OpenedFind(Process, Km, &O) && O.Moves == Moves;
}

/* escape W64UMD_ESC_SURFACE (PASSIVE_LEVEL, the sending process): the answer is written into the escape's data */
static NTSTATUS EscUmdSurface(const DXGKARG_ESCAPE *p, ULONG Size, BOOLEAN User)
{
    W64UMD_SURFACE S;
    W64_SURFACE_DESC D;
    NTSTATUS Status;

    if (Size != sizeof(S)) {
        return STATUS_INVALID_PARAMETER;
    }
    __try {
        if (User) {
            ProbeForWrite(p->pPrivateDriverData, Size, sizeof(UCHAR));
        }
        RtlCopyMemory(&S, p->pPrivateDriverData, sizeof(S));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return STATUS_INVALID_PARAMETER;
    }
    if (S.Size != sizeof(S)) {
        return STATUS_INVALID_PARAMETER;
    }
    Status = W64SurfaceDescribe(PsGetCurrentProcess(), S.Km, &D);
    S.Status = Status;
    S.Width = D.Width;
    S.Height = D.Height;
    S.Pitch = D.Pitch;
    S.Bpp = D.Bpp;
    S.Format = D.Format;
    S.Segment = D.Segment;
    __try {
        RtlCopyMemory(p->pPrivateDriverData, &S, sizeof(S));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return STATUS_INVALID_PARAMETER;
    }
    TRACE_FEW("UMSF", ((ULONG64)S.Km << 32) | (ULONG)Status, ((ULONG64)D.Width << 32) | ((ULONG64)D.Height << 8) |
              (D.Segment == W64_SEG_SYSTEM ? 3 : D.Segment));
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
        {
            /* (r134) DxgkCbGetHandleData is refused for a WDDMv2 adapter: acquire and release, on this thread and
               before returning, as the graphics kernel expects of one (it serves the WDDMv1.3 path as well) */
            PVOID Raw;

            if (D->Dev->Dxgk.Size >= RTL_SIZEOF_THROUGH_FIELD(DXGKRNL_INTERFACE, DxgkCbReleaseHandleData) &&
                D->Dev->Dxgk.DxgkCbAcquireHandleData != NULL && D->Dev->Dxgk.DxgkCbReleaseHandleData != NULL) {
                DXGKARG_RELEASE_HANDLE Rel = NULL;

                Raw = D->Dev->Dxgk.DxgkCbAcquireHandleData(&Get, &Rel);
                if (Rel != NULL) {
                    DXGKARGCB_RELEASEHANDLEDATA R;

                    R.ReleaseHandle = Rel;
                    R.Type = DXGK_HANDLE_ALLOCATION;
                    D->Dev->Dxgk.DxgkCbReleaseHandleData(R);
                }
            } else {
                Raw = D->Dev->Dxgk.DxgkCbGetHandleData(&Get);
            }

            A = AllocFromHandle(Raw);
            if (A == NULL) {
                A = AllocFromHandle(PendGet(i, p->NumAllocations));
                TRACE_FEW("OAFB", Raw, A);
            }
        }
        if (A == NULL) {
            TRACE_FEW("OALX", Oi->hAllocation, ((ULONG64)p->Flags.Value << 32) | i);
            Status = STATUS_INVALID_PARAMETER;
            break;
        }
        O = (W64_OPENALLOC *)ExAllocatePool2 (POOL_FLAG_NON_PAGED, sizeof(*O), WOA64_TAG);
        if (O == NULL) {
            Status = STATUS_NO_MEMORY;
            break;
        }
        O->Magic = W64_MAGIC_OPENALLOC;
        O->hKmAllocation = Oi->hAllocation;
        O->Alloc = A;
        O->Process = D->Process;
        O->Full = D->Dev->Full;
        OpenListAdd(O);
        Oi->hDeviceSpecificAllocation = O;
    }
    if (!NT_SUCCESS(Status)) {
        ULONG j;
        for (j = 0; j < i; j++) {
            W64_OPENALLOC *O = (W64_OPENALLOC *)p->pOpenAllocation[j].hDeviceSpecificAllocation;
            if (O != NULL && O->Magic == W64_MAGIC_OPENALLOC) {
                OpenListRemove(O);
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
            OpenListRemove(O);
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
    if (D->Dev->Full == NULL || pCreateContext->NodeOrdinal >= D->Dev->Full->Nodes) {
        TRACE_FEW("CCTX", ((ULONG64)pCreateContext->NodeOrdinal << 32) | pCreateContext->Flags.Value,
                  STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }
    C = (W64_CONTEXT *)ExAllocatePool2 (POOL_FLAG_NON_PAGED, sizeof(*C), WOA64_TAG);
    if (C == NULL) {
        return STATUS_NO_MEMORY;
    }
    C->Magic = W64_MAGIC_CONTEXT;
    C->Flags = pCreateContext->Flags.Value;
    C->Node = pCreateContext->NodeOrdinal;
    C->Reserved = 0;
    C->Device = D;
    C->Dev = D->Dev;
    C->CmdBuf = NULL;
    C->CmdSize = 0;
    C->UmVirtual = 0;
    C->Pairs = 0;
    RtlZeroMemory(C->Start, sizeof(C->Start));
    RtlZeroMemory(C->Finish, sizeof(C->Finish));

    Ci = &pCreateContext->ContextInfo;
    RtlZeroMemory(Ci, sizeof(*Ci));
    Ci->DmaBufferSize = W64_DMA_SIZE;
    Ci->DmaBufferSegmentSet = W64_SEGSET_APERTURE;
    Ci->DmaBufferPrivateDataSize = sizeof(W64_DMA_PRIV);
    Ci->AllocationListSize = pCreateContext->Flags.GdiContext ? DXGK_ALLOCATION_LIST_SIZE_GDICONTEXT : W64_LIST_SIZE;
    Ci->PatchLocationListSize = Ci->AllocationListSize;
    if (gWddmCaps != 1) {
        Ci->DmaBufferPrivateDataSize = W64_DMA_PRIV2;       /* room for what the UMD attaches (W64_UM_PRIV2) */
    }
    /*
     * A context the UMD made with CreateContextVirtual: its private data is two user pointers, to where it wants
     * the address and the size of a command buffer in its process. Nobody else makes that buffer for a driver of
     * our name, so it is made here (and left to the process to free).
     */
    if (gWddmCaps != 1 && (C->Flags & 4) != 0 && (C->Flags & 0xB) == 0 && pCreateContext->pPrivateDriverData != NULL &&
        pCreateContext->PrivateDriverDataSize == 2 * sizeof(ULONG64) && D->Process == PsGetCurrentProcess()) {
        ULONG64 Ptrs[2];
        PVOID Base = NULL;
        SIZE_T Bytes = PAGE_SIZE;
        NTSTATUS Status;

        RtlCopyMemory(Ptrs, pCreateContext->pPrivateDriverData, sizeof(Ptrs));
        Status = ZwAllocateVirtualMemory(ZwCurrentProcess(), &Base, 0, &Bytes, MEM_COMMIT | MEM_RESERVE,
                                         PAGE_READWRITE);
        if (NT_SUCCESS(Status)) {
            __try {
                ProbeForWrite((PVOID)(ULONG_PTR)Ptrs[0], sizeof(ULONG64), 1);
                ProbeForWrite((PVOID)(ULONG_PTR)Ptrs[1], sizeof(ULONG64), 1);
                *(volatile ULONG64 *)(ULONG_PTR)Ptrs[0] = (ULONG64)(ULONG_PTR)Base;
                *(volatile ULONG64 *)(ULONG_PTR)Ptrs[1] = PAGE_SIZE;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                Status = STATUS_INVALID_PARAMETER;
            }
        }
        TRACE_FEW("CCTV", Base, ((ULONG64)(ULONG)Status << 32) | PAGE_SIZE);
        if (!NT_SUCCESS(Status)) {
            C->Magic = W64_DEAD;
            ExFreePoolWithTag(C, WOA64_TAG);
            return Status;
        }
        C->CmdBuf = (PUCHAR)Base;
        C->CmdSize = PAGE_SIZE;
        C->UmVirtual = 1;
        Ci->AllocationListSize = 16;
        Ci->PatchLocationListSize = 0;
        Ci->Caps.DriverManagesResidency = 1;
        Ci->Caps.UseIoMmu = 1;
    }
    pCreateContext->hContext = C;
    TRACE_FEW("CCTX", C->Flags | ((ULONG64)C->Node << 32), ProcessName8());
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY W64DestroyContext(IN_CONST_HANDLE hContext)
{
    W64_CONTEXT *C = (W64_CONTEXT *)hContext;

    TRACE_FEW("DCTX", hContext, ProcessName8());
    if (C == NULL || C->Magic != W64_MAGIC_CONTEXT) {
        return STATUS_INVALID_PARAMETER;
    }
    if (C->UmVirtual && C->Dev->Full != NULL) {
        W64_FULL *F = C->Dev->Full;
        KIRQL Irql;
        ULONG i;

        W64_NODE *N = &F->Node[C->Node < F->Nodes ? C->Node : 0];

        /* nothing of this context is executing or will (on its node): queued waits only complete their fences */
        ExAcquireFastMutex(&N->ExecMutex);
        KeAcquireSpinLock(&N->QueueLock, &Irql);
        for (i = 0; i < N->Count; i++) {
            W64_SUBMISSION *S = &N->Ring[(N->Head + i) % W64_RING];

            if (S->Ctx == C) {
                S->Ctx = NULL;
            }
        }
        i = (ULONG)InterlockedExchange(&C->Pairs, 0);
        KeReleaseSpinLock(&N->QueueLock, Irql);
        ExReleaseFastMutex(&N->ExecMutex);
        while (i != 0) {
            i--;
            (VOID)KeSetEvent(C->Start[i], 0, FALSE);
            ObDereferenceObject(C->Start[i]);
            ObDereferenceObject(C->Finish[i]);
        }
    }
    C->Magic = W64_DEAD;
    ExFreePoolWithTag(C, WOA64_TAG);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY W64GetNodeMetadata(IN_CONST_HANDLE hAdapter, UINT NodeOrdinalAndAdapterIndex,
                                            OUT_PDXGKARG_GETNODEMETADATA pGetNodeMetadata)
{
    PWOA64_DISPLAY Dev = (PWOA64_DISPLAY)hAdapter;
    WCHAR Name[] = L"3DNode00";
    ULONG Node = NodeOrdinalAndAdapterIndex & 0xFFFF;

    TRACE_FEW("GNMD", NodeOrdinalAndAdapterIndex, 0);
    if (pGetNodeMetadata == NULL || Dev == NULL || Dev->Full == NULL || Node >= Dev->Full->Nodes ||
        (NodeOrdinalAndAdapterIndex >> 16) != 0) {
        return STATUS_INVALID_PARAMETER;
    }
    Name[7] = (WCHAR)(L'0' + Node);
    RtlZeroMemory(pGetNodeMetadata, sizeof(*pGetNodeMetadata));
    pGetNodeMetadata->EngineType = DXGK_ENGINE_TYPE_3D;
    pGetNodeMetadata->IoMmuSupported = gWddmCaps != 1;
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

/* append a SYNC packet for slot Slot/Id to the DMA buffer being written (room checked by the caller) */
static VOID EmitSync(W64_DMA_PRIV *Priv, PVOID *pDmaBuffer, ULONG Slot, ULONG Id)
{
    W64_PKT_SYNC *Pkt = (W64_PKT_SYNC *)*pDmaBuffer;

    RtlZeroMemory(Pkt, sizeof(*Pkt));
    Pkt->Hdr.Magic = W64_MAGIC_PACKET;
    Pkt->Hdr.Op = W64_OP_SYNC;
    Pkt->Hdr.Size = sizeof(*Pkt);
    Pkt->Slot = Slot;
    Pkt->Id = Id;
    *pDmaBuffer = (PUCHAR)*pDmaBuffer + sizeof(*Pkt);
    Priv->Cursor += sizeof(*Pkt);
}

/* overwrite the first dword of the UMD's command buffer (a header we must never answer twice) */
static VOID UmCmdConsume(PUCHAR Cmd)
{
    ULONG Zero = 0;

    __try {
        ProbeForWrite(Cmd, sizeof(Zero), sizeof(UCHAR));
        RtlCopyMemory(Cmd, &Zero, sizeof(Zero));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        NOTHING;
    }
}

/*
 * The UMD's redirected blt: its command buffer holds {PRST, 0x20, start event, finish event, present data}. Answer
 * with the rectangles in the present data and PRAK, and emit a SYNC: the UMD copies on the CPU once the timeline
 * reaches us, and the timeline goes on once it has. Returns STATUS_SUCCESS (done), STATUS_GRAPHICS_INSUFFICIENT_DMA_
 * BUFFER (start a new buffer), or anything else: not answered, do the blt in the kernel (the UMD then drops its copy).
 */
static NTSTATUS UmPresent(W64_FULL *F, W64_CONTEXT *C, DXGKARG_PRESENT *p, W64_DMA_PRIV *Priv)
{
    W64_UM_PRESENT_HDR Hdr;
    W64_UM_PRESENT_DATA *Data;
    PUCHAR Cmd;
    PVOID Rects = NULL;
    SIZE_T RectBytes = 0;
    ULONG CmdSize, DataSize = 0, Count, Slot = 0, Id = 0, Ack[2], Line;
    NTSTATUS Status;

    Cmd = UmCmdBuf(C, &CmdSize);
    if (Cmd == NULL || CmdSize < sizeof(Hdr)) {
        return STATUS_NOT_FOUND;
    }
    __try {
        ProbeForRead(Cmd, sizeof(Hdr), sizeof(UCHAR));
        RtlCopyMemory(&Hdr, Cmd, sizeof(Hdr));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return STATUS_NOT_FOUND;
    }
    if (Hdr.Magic != W64_UM_PRESENT || Hdr.Size != W64_UM_PRESENT_SIZE) {
        return STATUS_NOT_FOUND;
    }
    if (p->DmaSize < sizeof(W64_PKT_SYNC)) {
        if (Priv->Cursor != 0) {
            return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;       /* header left for the next buffer */
        }
        Line = __LINE__;
        goto NotAnswered;
    }

    /* from here on the header is consumed whatever happens: a stale one must never be answered later */
    Count = p->SubRectCnt;
    Data = (W64_UM_PRESENT_DATA *)(ULONG_PTR)Hdr.PresentData;
    if (Count > W64_UM_MAX_RECTS || Data == NULL) {
        Line = __LINE__;
        goto NotAnswered;
    }
    __try {
        ProbeForWrite(Data, W64_UM_PDATA_MIN, sizeof(UCHAR));
        DataSize = *(volatile ULONG *)Data;          /* the UMD stores the size it has room for */
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        DataSize = 0;
    }
    if (DataSize < W64_UM_PDATA_MIN || DataSize > PAGE_SIZE) {
        Line = __LINE__;
        goto NotAnswered;
    }
    if (Count > W64_UM_PDATA_INLINE) {
        /* more than fit inline: in the process's own memory, which the UMD releases */
        RectBytes = (SIZE_T)Count * sizeof(RECT);
        Status = ZwAllocateVirtualMemory(ZwCurrentProcess(), &Rects, 0, &RectBytes, MEM_COMMIT | MEM_RESERVE,
                                         PAGE_READWRITE);
        if (!NT_SUCCESS(Status)) {
            Rects = NULL;
            Line = __LINE__;
            goto NotAnswered;
        }
    }
    Status = SyncCreate(F, C->Device, Hdr.StartEvent, Hdr.FinishEvent, &Slot, &Id);
    if (!NT_SUCCESS(Status)) {
        Line = __LINE__;
        goto NotAnswered;
    }
    Status = STATUS_SUCCESS;
    __try {
        RECT *To = (Count > W64_UM_PDATA_INLINE) ? (RECT *)Rects : Data->Inline;

        if (DataSize >= W64_UM_PDATA_FULL) {
            ULONG Extra[2];
            ProbeForWrite(Data, W64_UM_PDATA_FULL, sizeof(UCHAR));
            Extra[0] = p->Flags.Value;
            Extra[1] = p->Color;
            RtlCopyMemory((PUCHAR)Data + W64_UM_PDATA_MIN, Extra, sizeof(Extra));
        }
        Data->SrcRect = p->SrcRect;
        Data->DstRect = p->DstRect;
        Data->NumRects = Count;
        if (Count != 0) {
            RtlCopyMemory(To, p->pDstSubRects, (SIZE_T)Count * sizeof(RECT));
        }
        Data->Rects = (ULONG64)(ULONG_PTR)To;
        Ack[0] = W64_UM_PRESENT_ACK;
        Ack[1] = DataSize >= W64_UM_PDATA_FULL ? DataSize : W64_UM_PDATA_MIN;
        ProbeForWrite(Cmd, sizeof(Ack), sizeof(UCHAR));
        RtlCopyMemory(Cmd, Ack, sizeof(Ack));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Status = (NTSTATUS)GetExceptionCode();
    }
    if (!NT_SUCCESS(Status)) {
        W64_SYNC S;
        if (SyncTake(F, Slot, Id, &S)) {
            SyncRelease(&S, FALSE);
        }
        Line = __LINE__;
        goto NotAnswered;
    }
    EmitSync(Priv, &p->pDmaBuffer, Slot, Id);
    InterlockedIncrement(&F->Cnt.UmPresent);
    TRACE_FEW("UPRS", Count, ((ULONG64)Slot << 32) | (ULONG)Status);
    return STATUS_SUCCESS;

NotAnswered:
    if (Rects != NULL) {
        RectBytes = 0;
        (VOID)ZwFreeVirtualMemory(ZwCurrentProcess(), &Rects, &RectBytes, MEM_RELEASE);
    }
    UmCmdConsume(Cmd);
    TRACE_FEW("UPRN", DataSize, Line);
    return STATUS_NOT_FOUND;
}

static NTSTATUS APIENTRY W64Present(IN_CONST_HANDLE hContext, INOUT_PDXGKARG_PRESENT pPresent)
{
    W64_CONTEXT *C = (W64_CONTEXT *)hContext;
    DXGKARG_PRESENT *p = pPresent;
    W64_FULL *F;
    W64_DMA_PRIV *Priv;
    W64_PKT_PRESENT *Pkt;
    const W64_ALLOC *Src = NULL, *Dst;
    ULONG SrcSeg = 0, DstSeg = 0;
    LONGLONG SrcAddr = 0, DstAddr = 0;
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
        const W64_ALLOC *Shown = NULL;

        if (gWddmCaps != 1 && (C->Flags & 4) != 0) {
            if (p->pAllocationInfo != NULL) {
                Shown = AllocFromListEntry(p->pAllocationInfo[DXGK_PRESENT_SOURCE_INDEX].hDeviceSpecificAllocation);
            }
        } else if (p->pAllocationList != NULL) {
            Shown = AllocFromListEntry(p->pAllocationList[DXGK_PRESENT_SOURCE_INDEX].hDeviceSpecificAllocation);
        }
        W64ReplayFlip((PVOID)Shown);     /* step A1: the captured frame's flip, when it was marked */
        PerfPresent((PVOID)Shown);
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
    Priv = DmaPriv(p->pDmaBufferPrivateData, p->DmaBufferPrivateDataSize, p->pDmaBuffer, p->DmaSize, 0, FALSE);
    if (Priv == NULL) {
        TRACE_FEW("PRSX", p->DmaBufferPrivateDataSize, __LINE__);
        return STATUS_INVALID_PARAMETER;
    }
    /* a redirected blt of the UMD: it copies itself, ordered on our timeline */
    if (Blt && p->MultipassOffset == 0) {
        NTSTATUS Status = UmPresent(F, C, p, Priv);
        if (Status == STATUS_SUCCESS || Status == STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER) {
            return Status;
        }
    }
    if (gWddmCaps != 1 && (C->Flags & 4) != 0) {
        /* a context with virtual addressing (Flags.VirtualAddressing): the same indices, another kind of entry */
        const DXGK_PRESENTALLOCATIONINFO *E = &p->pAllocationInfo[DXGK_PRESENT_DESTINATION_INDEX];

        TRACE_FEW("PRVA", E->AllocationVirtualAddress,
                  ((ULONG64)E->SegmentId << 48) | (ULONG64)E->PhysicalAddress.QuadPart);
        Dst = AllocFromListEntry(E->hDeviceSpecificAllocation);
        DstSeg = E->SegmentId;
        DstAddr = E->PhysicalAddress.QuadPart;
        if (Blt) {
            E = &p->pAllocationInfo[DXGK_PRESENT_SOURCE_INDEX];
            Src = AllocFromListEntry(E->hDeviceSpecificAllocation);
            SrcSeg = E->SegmentId;
            SrcAddr = E->PhysicalAddress.QuadPart;
        }
    } else {
        Dst = AllocFromListEntry(p->pAllocationList[DXGK_PRESENT_DESTINATION_INDEX].hDeviceSpecificAllocation);
        DstSeg = p->pAllocationList[DXGK_PRESENT_DESTINATION_INDEX].SegmentId;
        DstAddr = p->pAllocationList[DXGK_PRESENT_DESTINATION_INDEX].PhysicalAddress.QuadPart;
        if (Blt) {
            Src = AllocFromListEntry(p->pAllocationList[DXGK_PRESENT_SOURCE_INDEX].hDeviceSpecificAllocation);
            SrcSeg = p->pAllocationList[DXGK_PRESENT_SOURCE_INDEX].SegmentId;
            SrcAddr = p->pAllocationList[DXGK_PRESENT_SOURCE_INDEX].PhysicalAddress.QuadPart;
        }
    }
    /* no address given: the allocation is in a segment that is not ours */
    if (Dst != NULL && DstSeg == 0 && Dst->ApAddr != 0) {
        DstSeg = W64_SEG_APERTURE;
        DstAddr = Dst->ApAddr;
    } else if (Dst != NULL && DstSeg == 0 && Dst->SysVa != NULL) {
        DstSeg = W64_SEG_SYSTEM;
        DstAddr = (LONGLONG)(ULONG_PTR)Dst->SysVa;
    }
    if (Src != NULL && SrcSeg == 0 && Src->ApAddr != 0) {
        SrcSeg = W64_SEG_APERTURE;
        SrcAddr = Src->ApAddr;
    } else if (Src != NULL && SrcSeg == 0 && Src->SysVa != NULL) {
        SrcSeg = W64_SEG_SYSTEM;
        SrcAddr = (LONGLONG)(ULONG_PTR)Src->SysVa;
    }
    if (Dst == NULL || (Blt && Src == NULL)) {
        TRACE_FEW("PRSX", ((ULONG64)(Src != NULL) << 1) | (Dst != NULL), __LINE__);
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
    if (Blt && SrcSeg != 0) {
        Pkt->SrcSeg = SrcSeg;
        Pkt->SrcAddr = SrcAddr;
    }
    if (DstSeg != 0) {
        Pkt->DstSeg = DstSeg;
        Pkt->DstAddr = DstAddr;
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
    if (Seg != W64_SEG_APERTURE && gWddmCaps != 1) {
        /* a segment of the memory manager's own (virtual addressing): where an allocation's pages are from now on */
        W64_ALLOC *A = AllocFromHandle(Map ? p->MapApertureSegment.hAllocation : p->UnmapApertureSegment.hAllocation);

        if (A != NULL) {
            if (Map && p->MapApertureSegment.pMdl != NULL) {
                SysMap(A, p->MapApertureSegment.pMdl, p->MapApertureSegment.MdlOffset, Pages);
            } else {
                SysUnmap(A);
            }
        } else {
            TRACE_FEW("BPS0", Seg, ((ULONG64)Map << 32) | (ULONG)Pages);
        }
        return STATUS_SUCCESS;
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
        {
            W64_ALLOC *A = AllocFromHandle(p->MapApertureSegment.hAllocation);

            if (A != NULL && Off >= p->MapApertureSegment.MdlOffset) {
                InterlockedExchange64(&A->ApAddr, (LONG64)W64_APERTURE_BASE +
                                      (LONG64)(Off - p->MapApertureSegment.MdlOffset) * PAGE_SIZE);
                InterlockedIncrement(&A->Moves);
            }
        }
    } else {
        W64_ALLOC *A = AllocFromHandle(p->UnmapApertureSegment.hAllocation);

        if (A != NULL) {
            InterlockedExchange64(&A->ApAddr, 0);
            InterlockedIncrement(&A->Moves);
        }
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
    {
        /* step A2: where the allocation is in the memory segment from now on (its content there once this runs) */
        W64_ALLOC *A = AllocFromHandle(p->Operation == DXGK_OPERATION_FILL ? p->Fill.hAllocation :
                                       p->Transfer.hAllocation);

        if (A != NULL) {
            if (p->Operation == DXGK_OPERATION_FILL) {
                if (p->Fill.Destination.SegmentId == W64_SEG_MEMORY) {
                    MemPlace(A, p->Fill.Destination.SegmentAddress.QuadPart);
                }
            } else if (p->Transfer.Destination.SegmentId == W64_SEG_MEMORY && p->Transfer.TransferOffset == 0) {
                MemPlace(A, p->Transfer.Destination.SegmentAddress.QuadPart);
            } else if (p->Transfer.Source.SegmentId == W64_SEG_MEMORY) {
                MemPlace(A, -1);                    /* moved out (evicted or to another segment) */
            }
        }
    }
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
    if (Status != STATUS_SUCCESS && Status != STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER) {
        TRACE("BPBX", Op, (ULONG)Status);       /* the memory manager takes no other failure */
        Status = STATUS_SUCCESS;
    }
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
    if (p->pAllocationList != NULL) {
        UINT i;

        /* step A2: every listed allocation in the memory segment is there, at that address, for this submission */
        for (i = 0; i < p->AllocationListSize; i++) {
            W64_ALLOC *A = AllocFromListEntry(p->pAllocationList[i].hDeviceSpecificAllocation);

            if (A != NULL && p->pAllocationList[i].SegmentId == W64_SEG_MEMORY) {
                MemPlace(A, p->pAllocationList[i].PhysicalAddress.QuadPart);
            }
        }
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
            if (p->pAllocationList != NULL && Pkt->DstIdx < p->AllocationListSize &&
                (Pkt->DstSeg != W64_SEG_SYSTEM || p->pAllocationList[Pkt->DstIdx].SegmentId != 0)) {
                Pkt->DstSeg = p->pAllocationList[Pkt->DstIdx].SegmentId;
                Pkt->DstAddr = p->pAllocationList[Pkt->DstIdx].PhysicalAddress.QuadPart;
            }
            if (H->Op == W64_OP_BLT && p->pAllocationList != NULL && Pkt->SrcIdx < p->AllocationListSize &&
                (Pkt->SrcSeg != W64_SEG_SYSTEM || p->pAllocationList[Pkt->SrcIdx].SegmentId != 0)) {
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

/* the node a submission names (out of range: node 0, traced) */
static W64_NODE *NodeOf(W64_FULL *F, UINT Node)
{
    if (Node >= F->Nodes) {
        TRACE_FEW("SUBN", Node, F->Nodes);
        Node = 0;
    }
    return &F->Node[Node];
}

/* a submission's node: its context's, else (paging, no context) the one it names */
static W64_NODE *SubmitNode(W64_FULL *F, HANDLE hContext, UINT Node)
{
    const W64_CONTEXT *C = (const W64_CONTEXT *)hContext;

    if (C != NULL && C->Magic == W64_MAGIC_CONTEXT) {
        Node = C->Node;
    }
    return NodeOf(F, Node);
}

/* a submission queued on its node (DISPATCH_LEVEL at most) and that node's worker woken */
static NTSTATUS Enqueue(W64_FULL *F, W64_NODE *N, const W64_SUBMISSION *S)
{
    KIRQL OldIrql;
    BOOLEAN Full;

    KeAcquireSpinLock(&N->QueueLock, &OldIrql);
    Full = (N->Count == W64_RING);
    if (!Full) {
        N->Ring[(N->Head + N->Count) % W64_RING] = *S;
        N->Count++;
        InterlockedExchange(&N->LastSubmitted, (LONG)S->Fence);
    }
    KeReleaseSpinLock(&N->QueueLock, OldIrql);
    if (Full) {
        TRACE_FEW("SUBX", S->Fence, __LINE__);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    InterlockedIncrement(&F->Cnt.Submit);
    KeSetEvent(&N->WorkEvent, 0, FALSE);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY W64SubmitCommand(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_SUBMITCOMMAND pSubmitCommand)
{
    PWOA64_DISPLAY Dev = (PWOA64_DISPLAY)hAdapter;
    const DXGKARG_SUBMITCOMMAND *p = pSubmitCommand;
    W64_FULL *F = Dev->Full;
    W64_SUBMISSION S;

    if (p == NULL || F == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    TRACE_FEW("SUBM", p->SubmissionFenceId | ((ULONG64)p->Flags.Value << 32),
              ((ULONG64)p->DmaBufferSubmissionStartOffset << 32) | p->DmaBufferSubmissionEndOffset);
    S.Base = NULL;
    S.Start = p->DmaBufferSubmissionStartOffset;
    S.End = p->DmaBufferSubmissionEndOffset;
    S.Fence = p->SubmissionFenceId;
    S.Queued = PerfNow();
    S.Flags = p->Flags.Value;
    S.Ctx = NULL;
    S.Index = 0;
    S.EvStart = S.EvFinish = NULL;
    S.EvProcess = NULL;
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

    return Enqueue(F, SubmitNode(F, p->hContext, p->NodeOrdinal), &S);
}

/* Windows 11's rasterizer names the events of its wait on the submission itself: two handles of the context's process,
   either of which may be none. They are looked up attached to that process and belong to the submission from here */
static VOID SubmitEvents(W64_CONTEXT *C, const UCHAR *Priv, W64_SUBMISSION *S)
{
    PEPROCESS Process = C->Device->Process;
    W64_APC_STATE Apc;
    ULONG64 hStart, hFinish;
    NTSTATUS Status = STATUS_SUCCESS;

    RtlCopyMemory(&hStart, Priv + W64_UM_PRIV3_START, sizeof(hStart));
    RtlCopyMemory(&hFinish, Priv + W64_UM_PRIV3_FINISH, sizeof(hFinish));
    if (KeGetCurrentIrql() > APC_LEVEL || PsGetProcessExitStatus(Process) != STATUS_PENDING) {
        TRACE_FEW("SCEX", S->Fence, KeGetCurrentIrql());
        return;
    }
    KeStackAttachProcess(Process, &Apc);
    if (hStart != 0) {
        Status = ObReferenceObjectByHandle((HANDLE)(ULONG_PTR)hStart, EVENT_MODIFY_STATE, *ExEventObjectType, UserMode,
                                           (PVOID *)&S->EvStart, NULL);
    }
    if (NT_SUCCESS(Status) && hFinish != 0) {
        Status = ObReferenceObjectByHandle((HANDLE)(ULONG_PTR)hFinish, EVENT_MODIFY_STATE, *ExEventObjectType,
                                           UserMode, (PVOID *)&S->EvFinish, NULL);
    }
    KeUnstackDetachProcess(&Apc);
    if (!NT_SUCCESS(Status)) {
        SubmissionRelease(S);
    }
    S->EvProcess = Process;
    TRACE_FEW("SCEV", S->Fence, ((ULONG64)(ULONG)Status << 32) | (hStart != 0) | ((hFinish != 0) << 1));
}

/* WDDMv2 with virtual addressing: what the scheduler submits for a context there. A buffer of our own making (paging,
 * present) carries W64_DMA_PRIV as on the other path and is executed up to its cursor. */
static NTSTATUS APIENTRY W64SubmitCommandVirtual(IN_CONST_HANDLE hAdapter,
                                                 IN_CONST_PDXGKARG_SUBMITCOMMANDVIRTUAL pSubmitCommand)
{
    PWOA64_DISPLAY Dev = (PWOA64_DISPLAY)hAdapter;
    const DXGKARG_SUBMITCOMMANDVIRTUAL *p = pSubmitCommand;
    W64_FULL *F = Dev->Full;
    W64_CONTEXT *C = p != NULL ? (W64_CONTEXT *)p->hContext : NULL;
    const W64_DMA_PRIV *Priv;
    W64_SUBMISSION S;

    if (p == NULL || F == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    TRACE_FEW("SCMV", p->SubmissionFenceId | ((ULONG64)p->Flags.Value << 32),
              ((ULONG64)p->DmaBufferUmdPrivateDataSize << 32) | p->DmaBufferPrivateDataSize);
    S.Base = NULL;
    S.Start = 0;
    S.End = 0;
    S.Fence = p->SubmissionFenceId;
    S.Queued = PerfNow();
    S.Flags = p->Flags.Value;
    S.Ctx = NULL;
    S.Index = 0;
    S.EvStart = S.EvFinish = NULL;
    S.EvProcess = NULL;
    Priv = (const W64_DMA_PRIV *)p->pDmaBufferPrivateData;
    if (C != NULL && C->Magic == W64_MAGIC_CONTEXT && C->UmVirtual && (p->Flags.Value & 3) == 0) {
        /* the UMD's own submission: no commands, an event pair to run its CPU work on our timeline */
        ULONG Index = W64_PAIRS;

        if (Priv != NULL && p->DmaBufferUmdPrivateDataSize >= W64_UM_PRIV2 &&
            p->DmaBufferPrivateDataSize >= W64_UM_PRIV2) {
            Index = *(const ULONG *)((const UCHAR *)Priv + W64_UM_PRIV2_INDEX);
        }
        if (Index < (ULONG)C->Pairs) {
            S.Ctx = C;
            S.Index = Index;
        } else if (C->Pairs == 0 && Priv != NULL && p->DmaBufferPrivateDataSize >= W64_UM_PRIV3 &&
                   C->Device != NULL && C->Device->Magic == W64_MAGIC_DEVICE) {
            SubmitEvents(C, (const UCHAR *)Priv, &S);
        } else {
            LONG i = C->Pairs;

            /* nothing to wait with: let every task of the UMD go on, the fence still completes */
            TRACE_FEW("SCMX", S.Fence, ((ULONG64)p->DmaBufferUmdPrivateDataSize << 32) | Index);
            while (i > 0) {
                i--;
                (VOID)KeSetEvent(C->Start[i], 0, FALSE);
            }
        }
    } else if (Priv != NULL && p->DmaBufferPrivateDataSize >= sizeof(*Priv) && Priv->Magic == W64_MAGIC_PRIV &&
        Priv->Base != NULL && Priv->Cursor != 0 && Priv->Cursor <= Priv->Size) {
        S.Base = Priv->Base;
        S.End = Priv->Cursor;
    } else {
        TRACE_FEW("SCMX", S.Fence, Priv != NULL ? Priv->Magic : 0);
    }
    {
        NTSTATUS Status = Enqueue(F, SubmitNode(F, p->hContext, p->NodeOrdinal), &S);

        if (!NT_SUCCESS(Status)) {
            SubmissionRelease(&S);
        }
        return Status;
    }
}

/* a submission the scheduler drops before it reached us. For a wait of the UMD (WDDMv2 protocol) the UMD's task is
   let go, as it would be had the wait run; nothing else was ours to undo */
static NTSTATUS APIENTRY W64CancelCommand(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_CANCELCOMMAND pCancelCommand)
{
    const DXGKARG_CANCELCOMMAND *p = pCancelCommand;
    W64_CONTEXT *C;
    ULONG Index = W64_PAIRS;

    UNREFERENCED_PARAMETER(hAdapter);
    if (p == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    C = (W64_CONTEXT *)p->hContext;
    if (C != NULL && C->Magic == W64_MAGIC_CONTEXT && C->UmVirtual) {
        if (p->pDmaBufferPrivateData != NULL && p->DmaBufferPrivateDataSize >= W64_UM_PRIV2) {
            Index = *(const ULONG *)((const UCHAR *)p->pDmaBufferPrivateData + W64_UM_PRIV2_INDEX);
        }
        if (Index < (ULONG)C->Pairs) {
            (VOID)KeSetEvent(C->Start[Index], 0, FALSE);
        }
    }
    TRACE_FEW("CNCL", p->hContext, ((ULONG64)p->DmaBufferPrivateDataSize << 32) | Index);
    return STATUS_SUCCESS;
}

/* GPU time is CPU time here: both readings are the performance counter */
static NTSTATUS APIENTRY W64CalibrateGpuClock(IN_CONST_HANDLE hAdapter, IN UINT32 NodeOrdinal, IN UINT32 EngineOrdinal,
                                              OUT_PDXGKARG_CALIBRATEGPUCLOCK pClockCalibration)
{
    LARGE_INTEGER Freq, Now;

    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(NodeOrdinal);
    UNREFERENCED_PARAMETER(EngineOrdinal);
    if (pClockCalibration == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    Now = KeQueryPerformanceCounter(&Freq);
    pClockCalibration->GpuFrequency = (ULONGLONG)Freq.QuadPart;
    pClockCalibration->GpuClockCounter = (ULONGLONG)Now.QuadPart;
    pClockCalibration->CpuClockCounter = (ULONGLONG)Now.QuadPart;
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY W64SetStablePowerState(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_SETSTABLEPOWERSTATE pArgs)
{
    UNREFERENCED_PARAMETER(hAdapter);
    TRACE_FEW("SSPS", pArgs != NULL ? pArgs->Enabled : 0, 0);
    return STATUS_SUCCESS;              /* no clock or voltage of ours to pin */
}

static NTSTATUS APIENTRY W64CreateProcess(IN_CONST_HANDLE hAdapter, INOUT_PDXGKARG_CREATEPROCESS pArgs)
{
    UNREFERENCED_PARAMETER(hAdapter);
    if (pArgs == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    TRACE_FEW("CPRC", pArgs->Flags.Value, ProcessName8());
    pArgs->hKmdProcess = NULL;          /* nothing is kept per process */
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY W64DestroyProcess(IN_CONST_HANDLE hAdapter, IN_CONST_HANDLE hKmdProcess)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(hKmdProcess);
    /* the replay's locks on the process's pages, if it is the one that marked (compared only; a call from another
       process's thread does nothing). Not the one bound: dxgkrnl may call this attached to another process, or late;
       the replay's own process-exit notification lets the pins go in time (Woa64Replay.c, PinBoundsArm) */
    W64ReplayProcessGone(PsGetCurrentProcess());
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY W64PreemptCommand(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_PREEMPTCOMMAND pPreemptCommand)
{
    PWOA64_DISPLAY Dev = (PWOA64_DISPLAY)hAdapter;
    W64_FULL *F = Dev->Full;
    W64_NODE *N;
    KIRQL OldIrql;

    if (pPreemptCommand == NULL || F == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    TRACE_FEW("PREE", pPreemptCommand->PreemptionFenceId, pPreemptCommand->NodeOrdinal);
    N = NodeOf(F, pPreemptCommand->NodeOrdinal);
    KeAcquireSpinLock(&N->QueueLock, &OldIrql);
    N->Preempt = *pPreemptCommand;
    N->PreemptPending = TRUE;
    N->PreemptQpc = PerfNow();
    KeReleaseSpinLock(&N->QueueLock, OldIrql);
    InterlockedIncrement(&F->Cnt.Preempt);
    KeSetEvent(&N->WorkEvent, 0, FALSE);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY W64QueryCurrentFence(IN_CONST_HANDLE hAdapter, INOUT_PDXGKARG_QUERYCURRENTFENCE pCurrentFence)
{
    PWOA64_DISPLAY Dev = (PWOA64_DISPLAY)hAdapter;

    if (pCurrentFence == NULL || Dev->Full == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    pCurrentFence->CurrentFence = (UINT)NodeOf(Dev->Full, pCurrentFence->NodeOrdinal)->LastCompleted;
    TRACE_FEW("QCFN", pCurrentFence->CurrentFence, 0);
    return STATUS_SUCCESS;
}

/* drop every queued submission of node N and treat everything submitted there as done (TDR); waits for a running
   packet */
static VOID DrainNode(W64_FULL *F, W64_NODE *N)
{
    KIRQL OldIrql;

    /* a SYNC wait in progress gives up at its next slice instead of holding the reset */
    InterlockedExchange(&N->AbortWait, 1);
    ExAcquireFastMutex(&N->ExecMutex);
    KeAcquireSpinLock(&N->QueueLock, &OldIrql);
    RingDrop(N);
    N->PreemptPending = FALSE;
    InterlockedExchange(&N->LastCompleted, N->LastSubmitted);
    KeReleaseSpinLock(&N->QueueLock, OldIrql);
    /* what was dropped never runs: let the UMD's waiting work go on */
    SyncDrop(F, NULL);
    N->Stalled = NULL;
    InterlockedExchange(&N->AbortWait, 0);
    ExReleaseFastMutex(&N->ExecMutex);
    InterlockedIncrement(&F->Cnt.Reset);
}

static VOID DrainQueue(W64_FULL *F)
{
    ULONG i;

    for (i = 0; i < F->Nodes; i++) {
        DrainNode(F, &F->Node[i]);
    }
}

static NTSTATUS APIENTRY W64ResetFromTimeout(IN_CONST_HANDLE hAdapter)
{
    PWOA64_DISPLAY Dev = (PWOA64_DISPLAY)hAdapter;

    if (Dev->Full == NULL) {
        return STATUS_SUCCESS;
    }
    TRACE_FEW("RSTO", Dev->Full->Node[0].LastSubmitted, Dev->Full->Node[0].LastCompleted);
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
        gWddmDiag[8] = ((ULONG64)(ULONG)Dev->Full->Node[0].LastCompleted << 32) |
                       (ULONG)Dev->Full->Node[0].LastSubmitted;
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
    pQueryDependentEngineGroup->DependentNodeOrdinalMask = 1ull << (pQueryDependentEngineGroup->NodeOrdinal & 63);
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
    W64_NODE *N;

    if (pResetEngine == NULL || Dev->Full == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    N = NodeOf(Dev->Full, pResetEngine->NodeOrdinal);
    pResetEngine->LastAbortedFenceId = (UINT)N->LastSubmitted;
    TRACE_FEW("RSEN", pResetEngine->NodeOrdinal, pResetEngine->LastAbortedFenceId);
    DrainNode(Dev->Full, N);
    return STATUS_SUCCESS;
}

/* a command buffer address and size from the UMD: inside its user space, writable; IRQL PASSIVE, its process */
static BOOLEAN UmBufferOk(ULONG64 Address, ULONG Size)
{
    if (Address == 0 || Size < W64_UM_CMDBUF_MIN || Size > W64_UM_CMDBUF_MAX ||
        Address + Size < Address || Address + Size > (ULONG64)MM_USER_PROBE_ADDRESS) {
        return FALSE;
    }
    __try {
        ProbeForWrite((PVOID)(ULONG_PTR)Address, Size, sizeof(UCHAR));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return FALSE;
    }
    return TRUE;
}

/* escape 0: {code, +8 UMD cookie, +10 command buffer, +18 size, +30 flags}; we answer +1C = 1, +20 = 0 */
static NTSTATUS EscRegister(const DXGKARG_ESCAPE *p, UCHAR *Buf)
{
    W64_DEVICE *D = (W64_DEVICE *)p->hDevice;
    ULONG64 Address;
    ULONG Size, Flags, One = 1, Zero = 0;

    if (D == NULL || D->Magic != W64_MAGIC_DEVICE || D->Process != PsGetCurrentProcess()) {
        return STATUS_INVALID_PARAMETER;
    }
    RtlCopyMemory(&Address, Buf + 0x10, sizeof(Address));
    RtlCopyMemory(&Size, Buf + 0x18, sizeof(Size));
    RtlCopyMemory(&Flags, Buf + 0x30, sizeof(Flags));
    if (!UmBufferOk(Address, Size)) {
        return STATUS_INVALID_PARAMETER;
    }
    D->CmdSize = Size;
    D->UmFlags = Flags;
    D->CmdBuf = (PUCHAR)(ULONG_PTR)Address;
    RtlCopyMemory(Buf + 0x1C, &One, sizeof(One));
    RtlCopyMemory(Buf + 0x20, &Zero, sizeof(Zero));
    return STATUS_SUCCESS;
}

/* escape 4: {code, +8 UMD cookie, +10 command buffer, +18 size} for one context */
static NTSTATUS EscRegisterContext(const DXGKARG_ESCAPE *p, const UCHAR *Buf)
{
    W64_CONTEXT *C = (W64_CONTEXT *)p->hContext;
    ULONG64 Address;
    ULONG Size;

    if (C == NULL || C->Magic != W64_MAGIC_CONTEXT || C->Device == NULL || C->Device->Magic != W64_MAGIC_DEVICE ||
        C->Device->Process != PsGetCurrentProcess()) {
        return STATUS_INVALID_PARAMETER;
    }
    RtlCopyMemory(&Address, Buf + 0x10, sizeof(Address));
    RtlCopyMemory(&Size, Buf + 0x18, sizeof(Size));
    if (!UmBufferOk(Address, Size)) {
        return STATUS_INVALID_PARAMETER;
    }
    C->CmdSize = Size;
    C->CmdBuf = (PUCHAR)(ULONG_PTR)Address;
    return STATUS_SUCCESS;
}

/*
 * escape 5 (WDDMv2 protocol): {code, +8 UMD cookie, +10 command buffer, +18 size, +1C count, +20 start event handles,
 * +A0 finish event handles} for one context; answered with +120 (address the UMD submits as its commands: none) and
 * +128 (their length, any nonzero value).
 */
static NTSTATUS EscPairs(const DXGKARG_ESCAPE *p, ULONG Size, BOOLEAN User)
{
    W64_CONTEXT *C = (W64_CONTEXT *)p->hContext;
    UCHAR Big[W64_ESC_PAIRS_SIZE];
    PKEVENT Start[W64_PAIRS], Finish[W64_PAIRS];
    ULONG64 Handle, Zero = 0;
    ULONG CmdSize, Count, Length = PAGE_SIZE, i;
    NTSTATUS Status = STATUS_SUCCESS;

    if (gWddmCaps == 1 || Size != W64_ESC_PAIRS_SIZE || C == NULL || C->Magic != W64_MAGIC_CONTEXT || !C->UmVirtual ||
        C->Device == NULL || C->Device->Process != PsGetCurrentProcess() || C->Pairs != 0) {
        return STATUS_INVALID_PARAMETER;
    }
    __try {
        if (User) {
            ProbeForWrite(p->pPrivateDriverData, Size, sizeof(UCHAR));
        }
        RtlCopyMemory(Big, p->pPrivateDriverData, sizeof(Big));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return STATUS_INVALID_PARAMETER;
    }
    RtlCopyMemory(&CmdSize, Big + 0x18, sizeof(CmdSize));
    RtlCopyMemory(&Count, Big + 0x1C, sizeof(Count));
    if (CmdSize != C->CmdSize || Count == 0 || Count > W64_PAIRS) {
        TRACE_FEW("ESCX", CmdSize, Count);
        return STATUS_INVALID_PARAMETER;
    }
    for (i = 0; i < Count && NT_SUCCESS(Status); i++) {
        Start[i] = Finish[i] = NULL;
        RtlCopyMemory(&Handle, Big + 0x20 + i * 8, sizeof(Handle));
        Status = ObReferenceObjectByHandle((HANDLE)(ULONG_PTR)Handle, EVENT_MODIFY_STATE, *ExEventObjectType, UserMode,
                                           (PVOID *)&Start[i], NULL);
        if (NT_SUCCESS(Status)) {
            RtlCopyMemory(&Handle, Big + 0xA0 + i * 8, sizeof(Handle));
            Status = ObReferenceObjectByHandle((HANDLE)(ULONG_PTR)Handle, EVENT_MODIFY_STATE, *ExEventObjectType,
                                               UserMode, (PVOID *)&Finish[i], NULL);
            if (!NT_SUCCESS(Status)) {
                ObDereferenceObject(Start[i]);
            }
        }
    }
    if (NT_SUCCESS(Status)) {
        RtlCopyMemory(Big + 0x120, &Zero, sizeof(Zero));
        RtlCopyMemory(Big + 0x128, &Length, sizeof(Length));
        __try {
            RtlCopyMemory(p->pPrivateDriverData, Big, sizeof(Big));
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            Status = STATUS_INVALID_PARAMETER;
            i = Count + 1;              /* all of them were referenced */
        }
    }
    if (!NT_SUCCESS(Status)) {
        /* the pair that failed referenced nothing: undo the ones before it */
        for (i = (i > 0 ? i - 1 : 0); i-- > 0; ) {
            ObDereferenceObject(Start[i]);
            ObDereferenceObject(Finish[i]);
        }
        return Status;
    }
    for (i = 0; i < Count; i++) {
        C->Start[i] = Start[i];
        C->Finish[i] = Finish[i];
    }
    InterlockedExchange(&C->Pairs, (LONG)Count);
    return STATUS_SUCCESS;
}

/*
 * The UMD's escapes (PROTOCOL.md section 2). The data is worked on in a local copy; it is copied back only on
 * success, and through probing if dxgkrnl ever handed us a user address.
 */
static NTSTATUS APIENTRY W64Escape(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_ESCAPE pEscape)
{
    PWOA64_DISPLAY Dev = (PWOA64_DISPLAY)hAdapter;
    const DXGKARG_ESCAPE *p = pEscape;
    UCHAR Buf[W64_ESC_REGISTER_SIZE];
    ULONG Code = 0, Size;
    BOOLEAN User;
    NTSTATUS Status;

    if (p == NULL || Dev->Full == NULL || p->pPrivateDriverData == NULL || p->PrivateDriverDataSize < sizeof(ULONG)) {
        TRACE_FEW("ESCP", p != NULL ? p->PrivateDriverDataSize : 0, p != NULL ? p->Flags.Value : 0);
        return STATUS_INVALID_PARAMETER;
    }
    Size = p->PrivateDriverDataSize;
    User = (ULONG_PTR)p->pPrivateDriverData < (ULONG_PTR)MmSystemRangeStart;
    RtlZeroMemory(Buf, sizeof(Buf));
    __try {
        if (User) {
            ProbeForWrite(p->pPrivateDriverData, Size, sizeof(UCHAR));
        }
        RtlCopyMemory(Buf, p->pPrivateDriverData, min(Size, (ULONG)sizeof(Buf)));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        TRACE_FEW("ESCP", Size, __LINE__);
        return STATUS_INVALID_PARAMETER;
    }
    RtlCopyMemory(&Code, Buf, sizeof(Code));

    switch (Code) {
    case W64_ESC_REGISTER:
        if (Size == W64_ESC_REGISTER_SIZE && p->hDevice != NULL) {
            Status = EscRegister(p, Buf);
            TRACE_FEW("ESC0", *(ULONG64 *)(Buf + 0x10), ((ULONG64)*(ULONG *)(Buf + 0x18) << 32) | (ULONG)Status);
        } else {
            /* the UMD's keep-alive while it waits for a start event: failing it lets the UMD go on by itself */
            Status = STATUS_INVALID_PARAMETER;
            TRACE_ONCE("ESCK", Size, p->hDevice != NULL);
        }
        break;
    case W64_ESC_NODE:
        if (Size == W64_ESC_NODE_SIZE) {
            /* the node of the device the rasterizer's UMD makes next (engine 0): dwm's on node 0, the others' round
               robin over the rest, as the system's software adapter places them */
            ULONG NodeAffinity[2] = { 0, 1 }, n = Dev->Full->Nodes;

            if (n > 1 && !PerfIsDwm(PsGetCurrentProcess())) {
                NodeAffinity[0] = 1 + (ULONG)InterlockedIncrement(&Dev->Full->NextNode) % (n - 1);
            }
            RtlCopyMemory(Buf + 8, NodeAffinity, sizeof(NodeAffinity));
            Status = STATUS_SUCCESS;
            TRACE_FEW("ESC1", ((ULONG64)NodeAffinity[0] << 32) | Size, ProcessName8());
        } else {
            Status = STATUS_INVALID_PARAMETER;
            TRACE_FEW("ESC1", Size, Status);
        }
        break;
    case W64_ESC_REVISION:
        if (Size == W64_ESC_REVISION_SIZE) {
            ULONG Revision = W64_UM_REVISION;
            RtlCopyMemory(Buf + 4, &Revision, sizeof(Revision));
            Status = STATUS_SUCCESS;
        } else {
            Status = STATUS_INVALID_PARAMETER;
        }
        TRACE_FEW("ESC3", Size, Status);
        break;
    case W64_ESC_CTX_REGISTER:
        if (Size == W64_ESC_CTX_SIZE && p->hContext != NULL) {
            Status = EscRegisterContext(p, Buf);
        } else {
            Status = STATUS_INVALID_PARAMETER;
        }
        TRACE_FEW("ESC4", *(ULONG64 *)(Buf + 0x10), ((ULONG64)*(ULONG *)(Buf + 0x18) << 32) | (ULONG)Status);
        break;
    case W64_ESC_PAIRS:
        Status = EscPairs(p, Size, User);
        TRACE_FEW("ESC5", Size, Status);
        if (NT_SUCCESS(Status)) {
            InterlockedIncrement(&Dev->Full->Cnt.Escape);
        }
        return Status;                  /* it wrote its answer itself */
    case W64UMD_ESC_CODE:
        return EscUmdCensus(p, Size, User);     /* our own UMD: census and report pieces, kept */
    case W64_ESC_FLIP_EVENTS:
        /* flip events of a kernel shared primary: none to give. The UMD finds its buffer unanswered and goes on */
        Status = gWddmCaps != 1 ? STATUS_SUCCESS : STATUS_NOT_SUPPORTED;
        TRACE_FEW("ESC6", Size, Status);
        break;
    case W64_ESC_CTX_REGISTER2:
        /* Windows 11's rasterizer registers a virtual context this way: escape 4's fields, answered with the length
           of the command area the kernel side keeps for the context (+28), which the UMD maps its own one by */
        if (Size == W64_ESC_CTX2_SIZE && p->hContext != NULL) {
            Status = EscRegisterContext(p, Buf);
            if (NT_SUCCESS(Status)) {
                ULONG Length = PAGE_SIZE;
                RtlCopyMemory(Buf + 0x28, &Length, sizeof(Length));
            }
        } else {
            Status = STATUS_INVALID_PARAMETER;
        }
        TRACE_FEW("ESC7", *(ULONG64 *)(Buf + 0x10), ((ULONG64)*(ULONG *)(Buf + 0x18) << 32) | (ULONG)Status);
        break;
    default:
        Status = STATUS_NOT_SUPPORTED;
        if (FirstSighting(gEscSeen, ARRAYSIZE(gEscSeen), (LONG)(Code + 1))) {
            TRACE("ESCU", Code, ((ULONG64)Size << 32) | p->Flags.Value);
        }
        break;
    }
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    __try {
        RtlCopyMemory(p->pPrivateDriverData, Buf, min(Size, (ULONG)sizeof(Buf)));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return STATUS_INVALID_PARAMETER;
    }
    InterlockedIncrement(&Dev->Full->Cnt.Escape);
    return STATUS_SUCCESS;
}

/*
 * The UMD's Render: one command in its command buffer (a user address of this process). SYNC becomes a SYNC packet
 * and is acknowledged in place; OPFE (flip events of a kernel shared primary) has nothing to give here.
 */
static NTSTATUS APIENTRY W64Render(IN_CONST_HANDLE hContext, INOUT_PDXGKARG_RENDER pRender)
{
    W64_CONTEXT *C = (W64_CONTEXT *)hContext;
    DXGKARG_RENDER *p = pRender;
    W64_DEVICE *D;
    W64_FULL *F;
    W64_DMA_PRIV *Priv;
    PUCHAR Cmd;
    ULONG Head[2], Ack[2], Slot = 0, Id = 0;
    ULONG64 Events[2];
    NTSTATUS Status;

    if (p == NULL || C == NULL || C->Magic != W64_MAGIC_CONTEXT || C->Dev->Full == NULL || C->Device == NULL ||
        C->Device->Magic != W64_MAGIC_DEVICE) {
        TRACE_FEW("RNDX", STATUS_INVALID_PARAMETER, __LINE__);
        return STATUS_INVALID_PARAMETER;
    }
    if (p->CommandLength == 0) {
        return STATUS_SUCCESS;
    }
    F = C->Dev->Full;
    D = C->Device;
    Cmd = (PUCHAR)p->pCommand;
    if (D->Process != PsGetCurrentProcess() || Cmd == NULL || p->CommandLength < sizeof(Head)) {
        TRACE_FEW("RNDX", p->CommandLength, __LINE__);
        return STATUS_INVALID_PARAMETER;
    }
    __try {
        ProbeForRead(Cmd, sizeof(Head), sizeof(UCHAR));
        RtlCopyMemory(Head, Cmd, sizeof(Head));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        TRACE_FEW("RNDX", Cmd, __LINE__);
        return STATUS_INVALID_PARAMETER;
    }

    if (Head[0] == W64_UM_FLIP_EVENTS) {
        /* only kernel shared primaries have flip events (PROTOCOL.md 5): no reply, as for any other allocation */
        Status = (Head[1] == W64_UM_SYNC_SIZE && p->CommandLength >= W64_UM_SYNC_SIZE) ? STATUS_SUCCESS :
                 STATUS_INVALID_PARAMETER;
        TRACE_FEW("ROPF", p->AllocationListSize != 0 && p->pAllocationList != NULL ?
                  p->pAllocationList[0].hDeviceSpecificAllocation : NULL, Status);
        return Status;
    }
    if (Head[0] != W64_UM_SYNC) {
        if (FirstSighting(gRndSeen, ARRAYSIZE(gRndSeen), Head[0] != 0 ? (LONG)Head[0] : 1)) {
            TRACE("RNDU", Head[0], p->CommandLength);
        }
        return STATUS_INVALID_PARAMETER;
    }

    /* SYNC: {SYNC, 0x18, start event (may be 0), finish event} */
    if (Head[1] != W64_UM_SYNC_SIZE || p->CommandLength < W64_UM_SYNC_SIZE) {
        TRACE_FEW("RNDX", Head[1], __LINE__);
        return STATUS_INVALID_PARAMETER;
    }
    Priv = DmaPriv(p->pDmaBufferPrivateData, p->DmaBufferPrivateDataSize, p->pDmaBuffer, p->DmaSize, 0, FALSE);
    if (Priv == NULL) {
        TRACE_FEW("RNDX", p->DmaBufferPrivateDataSize, __LINE__);
        return STATUS_INVALID_PARAMETER;
    }
    if (p->DmaSize < sizeof(W64_PKT_SYNC)) {
        return Priv->Cursor != 0 ? STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER : STATUS_INVALID_PARAMETER;
    }
    __try {
        ProbeForRead(Cmd, W64_UM_SYNC_SIZE, sizeof(UCHAR));
        RtlCopyMemory(Events, Cmd + sizeof(Head), sizeof(Events));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        TRACE_FEW("RNDX", Cmd, __LINE__);
        return STATUS_INVALID_PARAMETER;
    }
    Status = SyncCreate(F, D, Events[0], Events[1], &Slot, &Id);
    if (NT_SUCCESS(Status)) {
        /* the acknowledgement the UMD checks before it schedules the work that sets the finish event */
        Ack[0] = W64_UM_SYNC_ACK;
        Ack[1] = 8;
        __try {
            ProbeForWrite(Cmd, sizeof(Ack), sizeof(UCHAR));
            RtlCopyMemory(Cmd, Ack, sizeof(Ack));
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            Status = STATUS_INVALID_PARAMETER;
        }
        if (!NT_SUCCESS(Status)) {
            W64_SYNC S;
            if (SyncTake(F, Slot, Id, &S)) {
                SyncRelease(&S, FALSE);
            }
        }
    }
    TRACE_FEW("RSYN", ((Events[0] != 0) << 1) | (Events[1] != 0), ((ULONG64)Slot << 32) | (ULONG)Status);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    EmitSync(Priv, &p->pDmaBuffer, Slot, Id);
    InterlockedIncrement(&F->Cnt.Render);
    return STATUS_SUCCESS;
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
    F->Pending.Report = p->PrimaryAddress.QuadPart;     /* what the vsync reports: the address as it was given */
    if (F->Pending.Seg == 0 && A != NULL && A->SysVa != NULL) {
        F->Pending.Seg = W64_SEG_SYSTEM;
        F->Pending.Addr = (LONGLONG)(ULONG_PTR)A->SysVa;
    }
    F->Pending.Flags = p->Flags.Value;
    F->Pending.Valid = (A != NULL);
    F->Pending.Reference = !p->Flags.ModeChange && W64ReplaySourceAddress((PVOID)A);
    F->Pending.Alloc = (PVOID)A;
    F->Pending.PresentQpc = PerfPresentOf((PVOID)A);
    F->Pending.SvaQpc = PerfNow();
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
    Init->DxgkDdiSubmitCommandVirtual = W64SubmitCommandVirtual;
    if (gWddmCaps != 1) {
        Init->DxgkDdiCancelCommand = W64CancelCommand;
        Init->DxgkDdiCalibrateGpuClock = W64CalibrateGpuClock;
        Init->DxgkDdiSetStablePowerState = W64SetStablePowerState;
    }
    Init->DxgkDdiCreateProcess = W64CreateProcess;
    Init->DxgkDdiDestroyProcess = W64DestroyProcess;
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

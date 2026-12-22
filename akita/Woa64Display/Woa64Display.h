/*
 * Woa64Display.h: what the display-only mode (Woa64Display.c) and the full WDDM mode (Woa64Wddm.c) share.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#pragma once

#include <ntddk.h>
#include <dispmprt.h>

#define WOA64_TAG 'pDkA'

#define FB_DEFAULT_WIDTH  1080
#define FB_DEFAULT_HEIGHT 2400
#define FB_BPP            4

/* the desktop of a panel SCALED_PANEL_WIDTH wide (4 desktop pixels on 3 panel pixels) */
#define W64_EDID_BYTES     128
#define DESK_WIDTH         1440
#define DESK_HEIGHT        2560                     /* the shell's asset size; the desktop may be taller */
#define SCALED_PANEL_WIDTH (DESK_WIDTH / 4 * 3)
#define SCALED_HEIGHT      (DESK_HEIGHT / 4 * 3)

/* full mode: every surface pitch is a multiple of 128 bytes (DXGK_PRESENTATIONCAPS.AlignmentShift = 7) */
#define W64_PITCH_ALIGN    128u
#define W64_PITCH(Width, Bpp) ((((ULONG)(Width) * (ULONG)(Bpp)) + (W64_PITCH_ALIGN - 1)) & ~(W64_PITCH_ALIGN - 1))

/*
 * Bring-up tracing: with Parameters\MonitorTrace = 1 each step is reported to the EL2 monitor (HVC #0x415A), which
 * logs it to pstore. Never set it without that monitor: HVC is undefined at EL1 when nothing runs at EL2.
 */
extern void Woa64DisplayHvcTrace (ULONG Tag, ULONG64 A, ULONG64 B);
VOID Woa64Trace(ULONG Tag, ULONG64 A, ULONG64 B);
#define TAG4(a, b, c, d) ((ULONG)(a) | ((ULONG)(b) << 8) | ((ULONG)(c) << 16) | ((ULONG)(d) << 24))
#define TRACE(t, a, b) Woa64Trace(TAG4(t[0], t[1], t[2], t[3]), (ULONG64)(a), (ULONG64)(b))
/* for DDIs dxgkrnl calls in tight loops: only the first few calls, the monitor forwards 200 traces in all */
/* (a few more, from one budget for all sites, for calls made in processes other than the compositor and the system) */
BOOLEAN W64TraceMore(VOID);
extern ULONG gOsBuild;           /* the running Windows' build number */
#define TRACE_FEW(t, a, b) do { static LONG n_; if (InterlockedIncrement(&n_) <= 4 || W64TraceMore()) TRACE(t, a, b); } while (0)
/* once per call site */
#define TRACE_ONCE(t, a, b) do { static LONG n_; if (InterlockedIncrement(&n_) == 1) TRACE(t, a, b); } while (0)

typedef struct _W64_FULL W64_FULL;

typedef struct _WOA64_DISPLAY {
    PDEVICE_OBJECT        Pdo;
    DXGKRNL_INTERFACE     Dxgk;
    DXGK_DEVICE_INFO      DeviceInfo;
    PHYSICAL_ADDRESS      FbPhys;
    ULONG                 Width;
    ULONG                 Height;
    ULONG                 Pitch;
    ULONG                 DeskWidth;      /* what Windows sees: the panel's size, or DESK_* when Scaled */
    ULONG                 DeskHeight;
    BOOLEAN               HasEdid;        /* the panel is akita's: Edid describes the desktop on it */
    UCHAR                 Edid[W64_EDID_BYTES];
    BOOLEAN               Scaled;
    BOOLEAN               BandsCleared;
    ULONG                 OffsetY;        /* first panel line of the scaled picture */
    SIZE_T                FbSize;
    PUCHAR                Fb;
    volatile LONG         PanelSeq;       /* counts every write to the framebuffer (cut 1: has the panel changed?) */
    BOOLEAN               Started;
    BOOLEAN               Visible;
    W64_FULL             *Full;           /* full WDDM mode only (Woa64Wddm.c), else NULL */
} WOA64_DISPLAY, *PWOA64_DISPLAY;

/* the mode DriverEntry registered: FALSE = display-only (KMDOD), TRUE = full miniport */
extern BOOLEAN gFullWddm;
/* Parameters\WddmCaps: 0 = report DXGKDDI_WDDMv2 (QUERYSEGMENT4), 1 = DXGKDDI_WDDMv1_3 (QUERYSEGMENT3) */
extern ULONG   gWddmCaps;
/* Parameters\UmdConfig: W64UMD_CFG_* handed to our user-mode driver (UMDRIVERPRIVATE), 0 when absent */
extern ULONG   gUmdConfig;
/*
 * Parameters\SchedConfig (full mode): how submissions and the scanout are run. Absent: W64_SCHED_DEFAULT; 0: one
 * node, the scanout on the worker that executes submissions, every block copied (the behaviour before it existed).
 */
extern ULONG   gSchedConfig;
#define W64_SCHED_NODES         0x1u    /* several nodes, each with its own worker: dwm's devices on node 0, the
                                           other processes' round robin on the rest (as the software adapter does) */
#define W64_SCHED_SCAN_THREAD   0x2u    /* the scanout (copy to the panel, flip reports) on a thread of its own */
#define W64_SCHED_SKIP_SAME     0x4u    /* the scanout skips 4-row blocks the panel already shows */
#define W64_SCHED_BAND_PRIO     0x8u    /* the scanout's band helpers at the worker's priority (16), not 8 */
#define W64_SCHED_DEFAULT       0xFu
#define W64_SCHED_NODES_OF(c)   ((((c) >> 4) & 0xFu) == 0 ? 4u : (((c) >> 4) & 0xFu))   /* bits 4..7, 2..6 */
#define W64_SCHED_BANDS_OF(c)   ((((c) >> 8) & 0xFu) == 0 ? 4u : (((c) >> 8) & 0xFu))   /* bits 8..11, 1..8 */

/* framebuffer helpers of Woa64Display.c, for the full mode's scanout copy */
VOID Woa64FbFill(PWOA64_DISPLAY Dev, ULONG Value);
VOID Woa64FbCopyRect(PWOA64_DISPLAY Dev, const UCHAR *Src, LONG SrcPitch, const RECT *R);
/* cut 1: a whole desktop picture to the panel, with the CRC the panel's lines (every Every-th) must then have; and
   that CRC read back from the framebuffer */
BOOLEAN Woa64FbShow(PWOA64_DISPLAY Dev, const UCHAR *Src, LONG SrcPitch, ULONG Every, ULONG *Expect);
ULONG   Woa64FbCrc(PWOA64_DISPLAY Dev, ULONG Every);
/* the CRC of a picture's rows (Width * 4 bytes each; the replay's RplCrc and w64rj_crc32 give the same) */
ULONG   Woa64RowsCrc(const UCHAR *P, ULONG Pitch, ULONG Width, ULONG Height);

/* the full mode (Woa64Wddm.c) */
VOID     Woa64FullFillInit(PDRIVER_INITIALIZATION_DATA Init);
NTSTATUS Woa64FullAdd(PWOA64_DISPLAY Dev);
NTSTATUS Woa64FullStart(PWOA64_DISPLAY Dev, PDXGK_START_INFO StartInfo);
VOID     Woa64FullStop(PWOA64_DISPLAY Dev);
VOID     Woa64FullRemove(PWOA64_DISPLAY Dev);
NTSTATUS Woa64FullQueryAdapterInfo(PWOA64_DISPLAY Dev, const DXGKARG_QUERYADAPTERINFO *Query);
VOID     Woa64FullCommitVidPn(PWOA64_DISPLAY Dev, const DXGKARG_COMMITVIDPN *Commit);
VOID     Woa64FullVisibility(PWOA64_DISPLAY Dev, BOOLEAN Visible);

/* the replay of stage 3 step A (Woa64Replay.c): a piece of the UMD's job (escape W64UMD_ESC_REPLAY) */
NTSTATUS W64ReplayEscape(const DXGKARG_ESCAPE *p, ULONG Size, BOOLEAN User, ULONG64 Name);
/* step A1's reference, the image the captured frame presented: the UMD's mark (W64UMD_ESC_MARK), the flip that
   follows it (Present with Flags.Flip: its source allocation, NULL when not known), the SetVidPnSourceAddress that
   shows it (TRUE: this one; any IRQL), and the scanout worker's copy of it (Va NULL: not readable) */
NTSTATUS W64ReplayMark(const DXGKARG_ESCAPE *p, ULONG Size, BOOLEAN User, ULONG64 Name);
VOID     W64ReplayFlip(PVOID Alloc);
BOOLEAN  W64ReplaySourceAddress(PVOID Alloc);
VOID     W64ReplayScanout(const UCHAR *Va, ULONG Width, ULONG Height, ULONG Pitch, ULONG Bpp);
/* step B (W64UMD_CFG_STEPB): the scanout worker, each whole flip it put on the panel (Alloc its allocation, a key) */
VOID     W64ReplayBase(PVOID Alloc, const UCHAR *Va, ULONG Width, ULONG Height, ULONG Pitch, ULONG Bpp);
/* the direct path: the Mali's picture of the marked frame for its flip's scanout (see Woa64Replay.c) */
BOOLEAN  W64DirectBegin(PVOID Alloc, ULONG Width, ULONG Height, const UCHAR **Va, ULONG *Stride);
VOID     W64DirectCheck(const UCHAR *Ref, ULONG Pitch);
VOID     W64DirectEnd(VOID);
/* cut 1: that flip is now on the panel, which has had PanelSeq writes (the scanout worker, after copying it) */
VOID     W64ReplayOnPanel(LONG PanelSeq);
/* the A2 follow-up: a process is going away (DxgkDdiDestroyProcess): no page of it stays locked by the replay */
VOID     W64ReplayProcessGone(PEPROCESS Process);
/* the driver goes: the replay's process notification and pin timer removed, its pins let go */
VOID     W64ReplayUnload(VOID);
/* step B0: a job of the loop (W64UMD_ESC_JOB), copied from the sending process in the escape */
NTSTATUS W64ReplayJob(const DXGKARG_ESCAPE *p, ULONG Size, BOOLEAN User, ULONG64 Name);

/* step A2 (Woa64Wddm.c): an allocation a process opened (its kernel handle Km there): described, and read */
typedef struct _W64_SURFACE_DESC {
    ULONG   Width, Height, Pitch, Bpp, Format;
    ULONG   Segment;                    /* where it is read from: 1 aperture, 2 the memory segment (carve-out), 0x100
                                           system memory, 0 nowhere (yet) */
} W64_SURFACE_DESC;
NTSTATUS W64SurfaceDescribe(PEPROCESS Process, ULONG Km, W64_SURFACE_DESC *Out);
PVOID    W64SurfaceKey(PEPROCESS Process, ULONG Km);
NTSTATUS W64SurfaceCopy(PEPROCESS Process, ULONG Km, UCHAR *Dst, ULONG DstPitch, ULONG Width, ULONG Height);
typedef VOID (*W64_CLEAN)(PVOID Ctx, PVOID Va, SIZE_T Bytes);
NTSTATUS W64SurfacePages(PEPROCESS Process, ULONG Km, ULONG Width, ULONG Height, PFN_NUMBER *Pfn, ULONG Most,
                         ULONG *Pages, ULONG *Offset, ULONG *Pitch, LONG *Moves, W64_CLEAN Clean, PVOID Ctx);
BOOLEAN  W64SurfaceStill(PEPROCESS Process, ULONG Km, LONG Moves);

/* cut 1 (Woa64Wddm.c): a finished replay's target (Width x Height, Pitch bytes a row) put on the panel by the
   scanout worker, once, only if the panel has had no write since PanelSeq Panel (the frame's own flip is what it
   still shows). Waits for the worker (about a second at most) */
#define W64_SHOW_SHOWN          1u      /* on the panel */
#define W64_SHOW_LATE           2u      /* the panel changed since the frame's flip */
#define W64_SHOW_HIDDEN         3u      /* the panel is off, or there is no framebuffer */
#define W64_SHOW_SIZE           4u      /* not the desktop's size, or its area does not fit the panel */
#define W64_SHOW_TIMEOUT        5u      /* the worker did not take it in time */
#define W64_SHOW_NO_ADAPTER     6u
typedef struct _W64_SHOW_RESULT {
    ULONG   Outcome;                    /* W64_SHOW_* */
    ULONG   Expect;                     /* SHOWN: the CRC of the panel's lines as written (every Every-th) ... */
    ULONG   Panel;                      /* ... and as read back from the framebuffer */
    ULONG   Every;
    ULONG   WriteUs, ReadUs;
    /* the panel had later writes: all of them whole flips, the last one's picture checked against the reference
       (Same: the same picture, so the panel still shows the replayed frame), its CRC and the check's time */
    BOOLEAN Checked, Same;
    ULONG   ShownCrc, SameUs;
} W64_SHOW_RESULT;
/* RefCrc: the reference's Woa64RowsCrc (0: no check, a later write makes it late) */
VOID W64Show(const UCHAR *Va, ULONG Width, ULONG Height, ULONG Pitch, LONG Panel, ULONG RefCrc, ULONG Every,
             W64_SHOW_RESULT *Out);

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
    BOOLEAN               Scaled;
    BOOLEAN               BandsCleared;
    ULONG                 OffsetY;        /* first panel line of the scaled picture */
    SIZE_T                FbSize;
    PUCHAR                Fb;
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

/* framebuffer helpers of Woa64Display.c, for the full mode's scanout copy */
VOID Woa64FbFill(PWOA64_DISPLAY Dev, ULONG Value);
VOID Woa64FbCopyRect(PWOA64_DISPLAY Dev, const UCHAR *Src, LONG SrcPitch, const RECT *R);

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
/* step B0: a job of the loop (W64UMD_ESC_JOB), copied from the sending process in the escape */
NTSTATUS W64ReplayJob(const DXGKARG_ESCAPE *p, ULONG Size, BOOLEAN User, ULONG64 Name);

/* step A2 (Woa64Wddm.c): an allocation a process opened (its kernel handle Km there): described, and read */
typedef struct _W64_SURFACE_DESC {
    ULONG   Width, Height, Pitch, Bpp, Format;
    ULONG   Segment;                    /* where it is read from: 1 aperture, 2 the memory segment (carve-out), 0x100
                                           system memory, 0 nowhere (yet) */
} W64_SURFACE_DESC;
NTSTATUS W64SurfaceDescribe(PEPROCESS Process, ULONG Km, W64_SURFACE_DESC *Out);
NTSTATUS W64SurfaceCopy(PEPROCESS Process, ULONG Km, UCHAR *Dst, ULONG DstPitch, ULONG Width, ULONG Height);
typedef VOID (*W64_CLEAN)(PVOID Ctx, PVOID Va, SIZE_T Bytes);
NTSTATUS W64SurfacePages(PEPROCESS Process, ULONG Km, ULONG Width, ULONG Height, PFN_NUMBER *Pfn, ULONG Most,
                         ULONG *Pages, ULONG *Offset, ULONG *Pitch, LONG *Moves, W64_CLEAN Clean, PVOID Ctx);
BOOLEAN  W64SurfaceStill(PEPROCESS Process, ULONG Km, LONG Moves);

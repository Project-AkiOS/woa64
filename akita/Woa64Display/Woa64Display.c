/*
 * Woa64Display: WDDM display-only (KMDOD) driver for the Tensor G3 (akita) boot framebuffer.
 *
 * The firmware leaves DECON0 scanning a linear A8R8G8B8 framebuffer in DRAM (hardware trigger, panel refreshed
 * from memory), so the OS only has to write pixels there. This driver takes the framebuffer over from the boot
 * display (DxgkCbAcquirePostDisplayOwnership) or, failing that, from the largest memory resource of ACPI\AKWP0003,
 * maps it write-combined and copies DWM's dirty rectangles into it. No interrupts, no hardware cursor, one source,
 * one internal panel target, one mode.
 *
 * The mode is not the panel's. Windows 10 Mobile's shell (UIXMobile.dll) lays out for a fixed list of screen sizes,
 * each with its own asset DLLs, and the image has the assets of one: 1440 x 2560. On akita's 1080 x 2400 panel that
 * layout does not fit (a quarter of it is off the right edge, the navigation bar below the bottom). So on a panel
 * 1080 wide the desktop is 1440 wide (the assets' width) and as tall as the panel at the same 4:3 reduction:
 * 1440 x 3200 on akita's 1080 x 2400, the whole panel (until r49 it was 1440 x 2560 shown as 1080 x 1920 between
 * two black bands of 240 lines). Any other panel gets its own size, unscaled.
 *
 * That is Windows 10 Mobile's need, so it is a switch: Parameters\ScaledDesktop = 1. Without it (Windows 11) the mode
 * is the panel's own, 1080 x 2400, and the monitor descriptor gives its physical size, from which Windows picks the
 * scale of its UI.
 *
 * With Parameters\FullWddm = 1 the same driver registers as a full WDDM miniport instead (Woa64Wddm.c): no GPU, no
 * user-mode driver, a CPU worker executes the DMA buffers and copies the primary into the framebuffer. The VidPN,
 * child, EDID, post-display and system-display code here serves both modes.
 */

#include "Woa64Display.h"
#include <intrin.h>

static BOOLEAN gTrace;
static ULONG   gPresents;
BOOLEAN        gFullWddm;
ULONG          gWddmCaps;
ULONG          gUmdConfig;
ULONG   gOsBuild;                      /* the running Windows' build number */
static ULONG   gScaledDesktop;         /* Parameters\ScaledDesktop: Windows 10 Mobile's 1440-wide desktop */
static VOID    BuildEdid(PWOA64_DISPLAY Dev);
ULONG          gSchedConfig = W64_SCHED_DEFAULT;

/*
 * Diagnostics block, always kept (no HVC needed): the bring-up monitor finds it in the loaded image by its magic
 * "W64DIAG1" and prints it, so a boot shows how far the driver got even when no trace reached the monitor.
 * Words: trace points hit, MonitorTrace query status, MonitorTrace value, last tag, its two values, first tag.
 */
static volatile ULONG64 gDiag[8] = { 0x3147414944343657ULL, 0, 0, 0, 0, 0, 0, 0 };

VOID Woa64Trace(ULONG Tag, ULONG64 A, ULONG64 B)
{
    if (gDiag[1]++ == 0) {
        gDiag[7] = Tag;
    }
    gDiag[4] = Tag;
    gDiag[5] = A;
    gDiag[6] = B;
    if (gTrace) {
        Woa64DisplayHvcTrace(Tag, A, B);
    }
}

DRIVER_INITIALIZE DriverEntry;

static DXGKDDI_ADD_DEVICE                     Woa64AddDevice;
static DXGKDDI_START_DEVICE                   Woa64StartDevice;
static DXGKDDI_STOP_DEVICE                    Woa64StopDevice;
static DXGKDDI_REMOVE_DEVICE                  Woa64RemoveDevice;
static DXGKDDI_DISPATCH_IO_REQUEST            Woa64DispatchIoRequest;
static DXGKDDI_INTERRUPT_ROUTINE              Woa64InterruptRoutine;
static DXGKDDI_DPC_ROUTINE                    Woa64DpcRoutine;
static DXGKDDI_QUERY_CHILD_RELATIONS          Woa64QueryChildRelations;
static DXGKDDI_QUERY_CHILD_STATUS             Woa64QueryChildStatus;
static DXGKDDI_QUERY_DEVICE_DESCRIPTOR        Woa64QueryDeviceDescriptor;
static DXGKDDI_SET_POWER_STATE                Woa64SetPowerState;
static DXGKDDI_RESET_DEVICE                   Woa64ResetDevice;
static DXGKDDI_UNLOAD                         Woa64Unload;
static DXGKDDI_QUERY_INTERFACE                Woa64QueryInterface;
static DXGKDDI_CONTROL_ETW_LOGGING            Woa64ControlEtwLogging;
static DXGKDDI_QUERYADAPTERINFO               Woa64QueryAdapterInfo;
static DXGKDDI_SETPOINTERPOSITION             Woa64SetPointerPosition;
static DXGKDDI_SETPOINTERSHAPE                Woa64SetPointerShape;
static DXGKDDI_ISSUPPORTEDVIDPN               Woa64IsSupportedVidPn;
static DXGKDDI_RECOMMENDFUNCTIONALVIDPN       Woa64RecommendFunctionalVidPn;
static DXGKDDI_ENUMVIDPNCOFUNCMODALITY        Woa64EnumVidPnCofuncModality;
static DXGKDDI_SETVIDPNSOURCEVISIBILITY       Woa64SetVidPnSourceVisibility;
static DXGKDDI_COMMITVIDPN                    Woa64CommitVidPn;
static DXGKDDI_UPDATEACTIVEVIDPNPRESENTPATH   Woa64UpdateActiveVidPnPresentPath;
static DXGKDDI_RECOMMENDMONITORMODES          Woa64RecommendMonitorModes;
static DXGKDDI_QUERYVIDPNHWCAPABILITY         Woa64QueryVidPnHWCapability;
static DXGKDDI_PRESENTDISPLAYONLY             Woa64PresentDisplayOnly;
static DXGKDDI_STOP_DEVICE_AND_RELEASE_POST_DISPLAY_OWNERSHIP Woa64StopDeviceAndReleasePostDisplayOwnership;
static DXGKDDI_SYSTEM_DISPLAY_ENABLE          Woa64SystemDisplayEnable;
static DXGKDDI_SYSTEM_DISPLAY_WRITE           Woa64SystemDisplayWrite;

/* ---------------------------------------------------------------------------------------------------------------- */

static NTSTATUS FindFramebufferResource(PWOA64_DISPLAY Dev)
{
    PCM_RESOURCE_LIST List = Dev->DeviceInfo.TranslatedResourceList;
    ULONG i, j;
    SIZE_T Need = (SIZE_T)FB_DEFAULT_WIDTH * FB_DEFAULT_HEIGHT * FB_BPP;
    ULONGLONG BestLen = 0;

    if (List == NULL) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    for (i = 0; i < List->Count; i++) {
        PCM_PARTIAL_RESOURCE_LIST Partial = &List->List[i].PartialResourceList;
        for (j = 0; j < Partial->Count; j++) {
            PCM_PARTIAL_RESOURCE_DESCRIPTOR D = &Partial->PartialDescriptors[j];
            if (D->Type == CmResourceTypeMemory && D->u.Memory.Length >= Need && D->u.Memory.Length > BestLen) {
                BestLen = D->u.Memory.Length;
                Dev->FbPhys = D->u.Memory.Start;
            }
        }
    }
    if (BestLen == 0) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Dev->Width = FB_DEFAULT_WIDTH;
    Dev->Height = FB_DEFAULT_HEIGHT;
    Dev->Pitch = FB_DEFAULT_WIDTH * FB_BPP;
    return STATUS_SUCCESS;
}

static VOID FillModeSignal(PWOA64_DISPLAY Dev, D3DKMDT_VIDEO_SIGNAL_INFO *Sig)
{
    Sig->VideoStandard = D3DKMDT_VSS_OTHER;
    Sig->TotalSize.cx = Dev->DeskWidth;
    Sig->TotalSize.cy = Dev->DeskHeight;
    Sig->ActiveSize = Sig->TotalSize;
    /* as the KMDOD sample: the panel timing is not ours to know (the firmware set it up), so leave it unspecified.
       Target and monitor source modes must agree here or dxgkrnl finds no common mode and never commits a VidPn;
       real numbers on the target side are refused with STATUS_GRAPHICS_INVALID_FREQUENCY. */
    if (gFullWddm) {
        /* (r119) a full miniport with vsync interrupts is the other way round: unspecified frequencies are refused
           with STATUS_GRAPHICS_INVALID_FREQUENCY. 60 Hz, as the vsync timer runs; no blanking (total = active). */
        Sig->VSyncFreq.Numerator = 60;
        Sig->VSyncFreq.Denominator = 1;
        Sig->HSyncFreq.Numerator = 60 * Dev->DeskHeight;
        Sig->HSyncFreq.Denominator = 1;
        Sig->PixelRate = (SIZE_T)60 * Dev->DeskHeight * Dev->DeskWidth;
        Sig->ScanLineOrdering = D3DDDI_VSSLO_PROGRESSIVE;
        return;
    }
    Sig->VSyncFreq.Numerator = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    Sig->VSyncFreq.Denominator = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    Sig->HSyncFreq.Numerator = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    Sig->HSyncFreq.Denominator = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    Sig->PixelRate = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    Sig->ScanLineOrdering = D3DDDI_VSSLO_PROGRESSIVE;
}

static VOID FillSourceMode(PWOA64_DISPLAY Dev, D3DKMDT_VIDPN_SOURCE_MODE *Mode)
{
    Mode->Type = D3DKMDT_RMT_GRAPHICS;
    Mode->Format.Graphics.PrimSurfSize.cx = Dev->DeskWidth;
    Mode->Format.Graphics.PrimSurfSize.cy = Dev->DeskHeight;
    Mode->Format.Graphics.VisibleRegionSize = Mode->Format.Graphics.PrimSurfSize;
    if (gFullWddm) {
        /* the primary is our allocation, not the framebuffer: its pitch (GetStandardAllocationDriverData) */
        Mode->Format.Graphics.Stride = W64_PITCH(Dev->DeskWidth, FB_BPP);
    } else {
        Mode->Format.Graphics.Stride = Dev->Scaled ? Dev->DeskWidth * FB_BPP : Dev->Pitch;
    }
    Mode->Format.Graphics.PixelFormat = D3DDDIFMT_A8R8G8B8;
    Mode->Format.Graphics.ColorBasis = D3DKMDT_CB_SCRGB;
    Mode->Format.Graphics.PixelValueAccessMode = D3DKMDT_PVAM_DIRECT;
}

static VOID FillFramebuffer(PWOA64_DISPLAY Dev, ULONG Value)
{
    ULONG y, x;
    if (Dev->Fb == NULL) {
        return;
    }
    InterlockedIncrement(&Dev->PanelSeq);
    for (y = 0; y < Dev->Height; y++) {
        volatile ULONG *Row = (volatile ULONG *)(Dev->Fb + (SIZE_T)y * Dev->Pitch);
        for (x = 0; x < Dev->Width; x++) {
            Row[x] = Value;
        }
    }
    KeMemoryBarrier();
}

/*
 * One panel pixel of the reduced picture: the weighted mean of 2 x 2 desktop pixels (A B above C D), weights Wa:Wb
 * across and Va:Vb down, each pair summing to 4. Red/blue and alpha/green are summed in 16-bit lanes (255 * 16 fits).
 */
static __forceinline ULONG Mix(ULONG A, ULONG B, ULONG C, ULONG D, ULONG Wa, ULONG Wb, ULONG Va, ULONG Vb)
{
    ULONG Rb = (((A & 0x00FF00FF) * Wa + (B & 0x00FF00FF) * Wb) * Va +
                ((C & 0x00FF00FF) * Wa + (D & 0x00FF00FF) * Wb) * Vb) >> 4;
    ULONG Ag = ((((A >> 8) & 0x00FF00FF) * Wa + ((B >> 8) & 0x00FF00FF) * Wb) * Va +
                (((C >> 8) & 0x00FF00FF) * Wa + ((D >> 8) & 0x00FF00FF) * Wb) * Vb) >> 4;

    return (Rb & 0x00FF00FF) | ((Ag & 0x00FF00FF) << 8);
}

/*
 * Reduce one desktop rectangle 4:3 into the framebuffer. Each block of 4 x 4 desktop pixels becomes 3 x 3 panel
 * pixels, each the area mean of the desktop pixels it covers: panel pixel j of a block (0, 1, 2) covers desktop
 * pixels j and j + 1 with weights 3 - j and j + 1. The rectangle is widened to whole blocks.
 */
static VOID ScaleRect(PWOA64_DISPLAY Dev, const UCHAR *Src, LONG SrcPitch, const RECT *R)
{
    LONG Left = max(R->left, 0) / 4, Top = max(R->top, 0) / 4;
    LONG Right = (min(R->right, (LONG)Dev->DeskWidth) + 3) / 4, Bottom = (min(R->bottom, (LONG)Dev->DeskHeight) + 3) / 4;
    LONG By, Bx;
    ULONG j;

    for (By = Top; By < Bottom; By++) {
        for (j = 0; j < 3; j++) {
            const ULONG *S0 = (const ULONG *)(Src + (SSIZE_T)(By * 4 + (LONG)j) * SrcPitch) + Left * 4;
            const ULONG *S1 = (const ULONG *)((const UCHAR *)S0 + SrcPitch);
            ULONG *Dst = (ULONG *)(Dev->Fb + (SIZE_T)(Dev->OffsetY + (ULONG)By * 3 + j) * Dev->Pitch) + Left * 3;
            ULONG Va = 3 - j, Vb = j + 1;

            for (Bx = Left; Bx < Right; Bx++, S0 += 4, S1 += 4, Dst += 3) {
                Dst[0] = Mix(S0[0], S0[1], S1[0], S1[1], 3, 1, Va, Vb);
                Dst[1] = Mix(S0[1], S0[2], S1[1], S1[2], 2, 2, Va, Vb);
                Dst[2] = Mix(S0[2], S0[3], S1[2], S1[3], 1, 3, Va, Vb);
            }
        }
    }
}

/* Copy one rectangle (clipped to the panel) from a 32 bpp source image into the framebuffer. */
static VOID CopyRect(PWOA64_DISPLAY Dev, const UCHAR *Src, LONG SrcPitch, const RECT *R)
{
    LONG Left = max(R->left, 0), Top = max(R->top, 0);
    LONG Right = min(R->right, (LONG)Dev->Width), Bottom = min(R->bottom, (LONG)Dev->Height);
    LONG y;

    InterlockedIncrement(&Dev->PanelSeq);
    if (Dev->Scaled) {
        ScaleRect(Dev, Src, SrcPitch, R);
        return;
    }
    if (Right <= Left || Bottom <= Top) {
        return;
    }
    for (y = Top; y < Bottom; y++) {
        RtlCopyMemory(Dev->Fb + (SIZE_T)y * Dev->Pitch + (SIZE_T)Left * FB_BPP,
                      Src + (SSIZE_T)y * SrcPitch + (SSIZE_T)Left * FB_BPP,
                      (SIZE_T)(Right - Left) * FB_BPP);
    }
}

/* the same two for the full mode's scanout copy (Woa64Wddm.c): the caller guarantees that Src covers the desktop */
VOID Woa64FbFill(PWOA64_DISPLAY Dev, ULONG Value)
{
    FillFramebuffer(Dev, Value);
}

VOID Woa64FbCopyRect(PWOA64_DISPLAY Dev, const UCHAR *Src, LONG SrcPitch, const RECT *R)
{
    if (Dev->Fb != NULL) {
        CopyRect(Dev, Src, SrcPitch, R);
    }
}

/* zlib's CRC-32 (as the replay's), with the processors' CRC32 instructions */
static ULONG FbCrc32(ULONG Crc, const UCHAR *P, SIZE_T Bytes)
{
    Crc = ~Crc;
    while (Bytes != 0 && ((ULONG_PTR)P & 7) != 0) {
        Crc = __crc32b(Crc, *P++);
        Bytes--;
    }
    while (Bytes >= 8) {
        Crc = __crc32d(Crc, *(const unsigned __int64 *)P);
        P += 8;
        Bytes -= 8;
    }
    while (Bytes != 0) {
        Crc = __crc32b(Crc, *P++);
        Bytes--;
    }
    return ~Crc;
}

ULONG Woa64RowsCrc(const UCHAR *P, ULONG Pitch, ULONG Width, ULONG Height)
{
    ULONG y, Crc = 0;

    for (y = 0; y < Height; y++) {
        Crc = FbCrc32(Crc, P + (SIZE_T)y * Pitch, (SIZE_T)Width * 4);
    }
    return Crc;
}

/* the panel area a whole desktop picture covers: first line, lines, pixels a line */
static VOID ShowArea(PWOA64_DISPLAY Dev, ULONG *Y0, ULONG *Rows, ULONG *Cols)
{
    if (Dev->Scaled) {
        *Y0 = Dev->OffsetY;
        *Rows = (Dev->DeskHeight + 3) / 4 * 3;
        *Cols = (Dev->DeskWidth + 3) / 4 * 3;
    } else {
        *Y0 = 0;
        *Rows = min(Dev->Height, Dev->DeskHeight);
        *Cols = min(Dev->Width, Dev->DeskWidth);
    }
}

/*
 * Cut 1: a whole desktop picture (DeskWidth x DeskHeight, SrcPitch bytes a line) to the panel, as the scanout copies
 * a primary (CopyRect: reduced when Scaled). Returns FALSE when the picture's area does not fit the panel (nothing
 * written). *Expect: the CRC of what the panel's lines of that area must now hold, every Every-th line from its
 * first (each line's pixels in order), worked out from Src as CopyRect writes it; Woa64FbCrc reads the same lines.
 */
BOOLEAN Woa64FbShow(PWOA64_DISPLAY Dev, const UCHAR *Src, LONG SrcPitch, ULONG Every, ULONG *Expect)
{
    ULONG Y0, Rows, Cols, r, Crc = 0;
    RECT R;

    ShowArea(Dev, &Y0, &Rows, &Cols);
    if (Dev->Fb == NULL || Every == 0 || Rows == 0 || Cols == 0 || Y0 + Rows > Dev->Height || Cols > Dev->Width) {
        return FALSE;
    }
    R.left = 0;
    R.top = 0;
    R.right = (LONG)Dev->DeskWidth;
    R.bottom = (LONG)Dev->DeskHeight;
    CopyRect(Dev, Src, SrcPitch, &R);
    KeMemoryBarrier();
    for (r = 0; r < Rows; r += Every) {
        if (!Dev->Scaled) {
            Crc = FbCrc32(Crc, Src + (SSIZE_T)r * SrcPitch, (SIZE_T)Cols * FB_BPP);
        } else {
            /* panel line r is line j of block row r / 3 (ScaleRect's arithmetic) */
            ULONG j = r % 3, Bx, Va = 3 - j, Vb = j + 1, St = ~Crc;
            const ULONG *S0 = (const ULONG *)(Src + (SSIZE_T)((r / 3) * 4 + j) * SrcPitch);
            const ULONG *S1 = (const ULONG *)((const UCHAR *)S0 + SrcPitch);

            for (Bx = 0; Bx < Cols / 3; Bx++, S0 += 4, S1 += 4) {
                St = __crc32w(St, Mix(S0[0], S0[1], S1[0], S1[1], 3, 1, Va, Vb));
                St = __crc32w(St, Mix(S0[1], S0[2], S1[1], S1[2], 2, 2, Va, Vb));
                St = __crc32w(St, Mix(S0[2], S0[3], S1[2], S1[3], 1, 3, Va, Vb));
            }
            Crc = ~St;
        }
    }
    *Expect = Crc;
    return TRUE;
}

/* the CRC of the panel's lines Woa64FbShow names (read from the framebuffer: write-combined, slow to read) */
ULONG Woa64FbCrc(PWOA64_DISPLAY Dev, ULONG Every)
{
    ULONG Y0, Rows, Cols, r, Crc = 0;

    ShowArea(Dev, &Y0, &Rows, &Cols);
    if (Dev->Fb == NULL || Every == 0 || Y0 + Rows > Dev->Height || Cols > Dev->Width) {
        return 0;
    }
    for (r = 0; r < Rows; r += Every) {
        Crc = FbCrc32(Crc, Dev->Fb + (SIZE_T)(Y0 + r) * Dev->Pitch, (SIZE_T)Cols * FB_BPP);
    }
    return Crc;
}

/* ---------------------------------------------------------------------------------------------------------------- */

static NTSTATUS Woa64AddDevice(IN_CONST_PDEVICE_OBJECT PhysicalDeviceObject, OUT_PPVOID MiniportDeviceContext)
{
    PWOA64_DISPLAY Dev;

    if (PhysicalDeviceObject == NULL || MiniportDeviceContext == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    Dev = (PWOA64_DISPLAY)ExAllocatePool2 (POOL_FLAG_NON_PAGED, sizeof(*Dev), WOA64_TAG);
    if (Dev == NULL) {
        return STATUS_NO_MEMORY;
    }
    RtlZeroMemory(Dev, sizeof(*Dev));
    Dev->Pdo = PhysicalDeviceObject;
    if (gFullWddm) {
        /* the segment memory must exist before dxgkrnl asks for the segments */
        NTSTATUS Status = Woa64FullAdd(Dev);
        if (!NT_SUCCESS(Status)) {
            TRACE("ADDX", Status, __LINE__);
            ExFreePoolWithTag(Dev, WOA64_TAG);
            return Status;
        }
    }
    *MiniportDeviceContext = Dev;
    TRACE("ADDD", Dev, 0);
    return STATUS_SUCCESS;
}

static NTSTATUS Woa64StartDevice(IN_CONST_PVOID MiniportDeviceContext, IN_PDXGK_START_INFO DxgkStartInfo,
                                 IN_PDXGKRNL_INTERFACE DxgkInterface, OUT_PULONG NumberOfVideoPresentSources,
                                 OUT_PULONG NumberOfChildren)
{
    PWOA64_DISPLAY Dev = (PWOA64_DISPLAY)MiniportDeviceContext;
    DXGK_DISPLAY_INFORMATION Info;
    NTSTATUS Status;

    /* built against a newer header than the WIN8 interface a display-only driver registers: never copy more than
       dxgkrnl says its interface holds */
    RtlZeroMemory(&Dev->Dxgk, sizeof(Dev->Dxgk));
    RtlCopyMemory(&Dev->Dxgk, DxgkInterface,
                  DxgkInterface->Size != 0 ? min((SIZE_T)DxgkInterface->Size, sizeof(Dev->Dxgk)) : sizeof(Dev->Dxgk));
    TRACE("STRT", 0, 0);
    if (gFullWddm) {
        TRACE("FIFS", DxgkInterface->Size, ((ULONG64)DxgkInterface->Version << 32) | (ULONG)sizeof(Dev->Dxgk));
    }
    Status = Dev->Dxgk.DxgkCbGetDeviceInformation(Dev->Dxgk.DeviceHandle, &Dev->DeviceInfo);
    TRACE("SDEV", Status, Dev->DeviceInfo.TranslatedResourceList);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    /* Prefer what the boot loader handed over (the UEFI GOP framebuffer); fall back to our ACPI resource. */
    RtlZeroMemory(&Info, sizeof(Info));
    Status = Dev->Dxgk.DxgkCbAcquirePostDisplayOwnership(Dev->Dxgk.DeviceHandle, &Info);
    TRACE("SPDO", Status, ((ULONG64)Info.Width << 32) | Info.Height);
    TRACE("SPD2", Info.PhysicAddress.QuadPart, ((ULONG64)Info.Pitch << 32) | (ULONG)Info.ColorFormat);
    if (NT_SUCCESS(Status) && Info.Width != 0 && Info.Height != 0 && Info.PhysicAddress.QuadPart != 0 &&
        Info.Pitch >= Info.Width * FB_BPP &&
        (Info.ColorFormat == D3DDDIFMT_A8R8G8B8 || Info.ColorFormat == D3DDDIFMT_X8R8G8B8)) {
        Dev->Width = Info.Width;
        Dev->Height = Info.Height;
        Dev->Pitch = Info.Pitch;
        Dev->FbPhys = Info.PhysicAddress;
    } else {
        Status = FindFramebufferResource(Dev);
        TRACE("SRES", Status, Dev->FbPhys.QuadPart);
        if (!NT_SUCCESS(Status)) {
            return Status;
        }
    }

    Dev->DeskWidth = Dev->Width;
    Dev->DeskHeight = Dev->Height;
    if (gScaledDesktop && Dev->Width == SCALED_PANEL_WIDTH && Dev->Height >= SCALED_HEIGHT) {
        Dev->Scaled = TRUE;
        Dev->DeskWidth = DESK_WIDTH;
        Dev->DeskHeight = Dev->Height / 3 * 4;      /* the whole panel: 2400 lines -> 3200 */
        Dev->OffsetY = (Dev->Height - Dev->DeskHeight / 4 * 3) / 2;
    }
    TRACE("DESK", ((ULONG64)Dev->DeskWidth << 32) | Dev->DeskHeight, Dev->OffsetY);
    Dev->HasEdid = (Dev->Width == SCALED_PANEL_WIDTH && Dev->Height >= SCALED_HEIGHT);
    if (Dev->HasEdid) {
        BuildEdid(Dev);
    }
    Dev->FbSize = (SIZE_T)Dev->Pitch * Dev->Height;
    Dev->BandsCleared = FALSE;          /* a restart clears the bands again */
    Dev->Fb = (PUCHAR)MmMapIoSpaceEx(Dev->FbPhys, Dev->FbSize, PAGE_READWRITE | PAGE_WRITECOMBINE);
    TRACE("SMAP", Dev->Fb, Dev->FbSize);
    if (Dev->Fb == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    if (gFullWddm) {
        Dev->Visible = TRUE;            /* the scanout copy starts with the first primary */
        Status = Woa64FullStart(Dev, DxgkStartInfo);
        if (!NT_SUCCESS(Status)) {
            MmUnmapIoSpace(Dev->Fb, Dev->FbSize);
            Dev->Fb = NULL;
            return Status;
        }
    }

    Dev->Started = TRUE;
    Dev->Visible = TRUE;
    *NumberOfVideoPresentSources = 1;
    *NumberOfChildren = 1;
    return STATUS_SUCCESS;
}

static NTSTATUS Woa64StopDevice(IN_CONST_PVOID MiniportDeviceContext)
{
    PWOA64_DISPLAY Dev = (PWOA64_DISPLAY)MiniportDeviceContext;

    TRACE("STOP", 0, 0);
    if (Dev->Full != NULL) {
        Woa64FullStop(Dev);             /* worker and vsync timer first: they write the framebuffer */
    }
    if (Dev->Fb != NULL) {
        MmUnmapIoSpace(Dev->Fb, Dev->FbSize);
        Dev->Fb = NULL;
    }
    Dev->Started = FALSE;
    return STATUS_SUCCESS;
}

static NTSTATUS Woa64RemoveDevice(IN_CONST_PVOID MiniportDeviceContext)
{
    TRACE("REMV", 0, 0);
    if (MiniportDeviceContext != NULL) {
        if (((PWOA64_DISPLAY)MiniportDeviceContext)->Full != NULL) {
            Woa64FullRemove((PWOA64_DISPLAY)MiniportDeviceContext);
        }
        ExFreePoolWithTag((PVOID)MiniportDeviceContext, WOA64_TAG);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS Woa64DispatchIoRequest(IN_CONST_PVOID MiniportDeviceContext, IN_ULONG VidPnSourceId,
                                       IN_PVIDEO_REQUEST_PACKET VideoRequestPacket)
{
    UNREFERENCED_PARAMETER(MiniportDeviceContext);
    TRACE("DIOR", VidPnSourceId, VideoRequestPacket->IoControlCode);
    return STATUS_NOT_IMPLEMENTED;
}

static BOOLEAN Woa64InterruptRoutine(IN_CONST_PVOID MiniportDeviceContext, IN_ULONG MessageNumber)
{
    UNREFERENCED_PARAMETER(MiniportDeviceContext);
    UNREFERENCED_PARAMETER(MessageNumber);
    return FALSE;
}

static VOID Woa64DpcRoutine(IN_CONST_PVOID MiniportDeviceContext)
{
    PWOA64_DISPLAY Dev = (PWOA64_DISPLAY)MiniportDeviceContext;
    Dev->Dxgk.DxgkCbNotifyDpc((HANDLE)Dev->Dxgk.DeviceHandle);
}

static NTSTATUS Woa64QueryChildRelations(IN_CONST_PVOID MiniportDeviceContext,
                                         PDXGK_CHILD_DESCRIPTOR ChildRelations, ULONG ChildRelationsSize)
{
    UNREFERENCED_PARAMETER(MiniportDeviceContext);

    /* dxgkrnl passes room for NumberOfChildren + 1 (zeroed terminator) entries */
    if (ChildRelationsSize < 2 * sizeof(DXGK_CHILD_DESCRIPTOR)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    ChildRelations[0].ChildDeviceType = TypeVideoOutput;
    ChildRelations[0].ChildCapabilities.HpdAwareness = HpdAwarenessAlwaysConnected;
    ChildRelations[0].ChildCapabilities.Type.VideoOutput.InterfaceTechnology = D3DKMDT_VOT_INTERNAL;
    ChildRelations[0].ChildCapabilities.Type.VideoOutput.MonitorOrientationAwareness = D3DKMDT_MOA_NONE;
    ChildRelations[0].ChildCapabilities.Type.VideoOutput.SupportsSdtvModes = FALSE;
    ChildRelations[0].AcpiUid = 0;
    ChildRelations[0].ChildUid = 0;
    TRACE("QCHR", ChildRelationsSize, 0);
    return STATUS_SUCCESS;
}

static NTSTATUS Woa64QueryChildStatus(IN_CONST_PVOID MiniportDeviceContext, INOUT_PDXGK_CHILD_STATUS ChildStatus,
                                      IN_BOOLEAN NonDestructiveOnly)
{
    UNREFERENCED_PARAMETER(MiniportDeviceContext);

    TRACE("QCHS", ChildStatus->Type, ((ULONG64)ChildStatus->ChildUid << 32) | NonDestructiveOnly);
    switch (ChildStatus->Type) {
    case StatusConnection:
        ChildStatus->HotPlug.Connected = TRUE;
        return STATUS_SUCCESS;
    case StatusRotation:
        ChildStatus->Rotation.Angle = 0;
        return STATUS_SUCCESS;
    default:
        return STATUS_NOT_SUPPORTED;
    }
}

/*
 * The monitor descriptor (EDID 1.4) of akita's 6.1" panel, 64 mm x 142 mm; the table is that of the scaled picture,
 * 1440 x 3200, and BuildEdid makes the one of the mode in use from it. Windows takes the physical size from it;
 * without one it assumes a desktop monitor
 * (96 dpi) and draws its UI at 100 %, a quarter of the size a phone of this resolution gets. Manufacturer "AKI",
 * one detailed timing (60 Hz), name "akita panel". Generated, checksum included.
 */
static const UCHAR gScaledEdid[W64_EDID_BYTES] = {
    0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x05, 0x69, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x24, 0x01, 0x04, 0x80, 0x06, 0x0E, 0x78, 0x02, 0xEE, 0x91, 0xA3, 0x54, 0x4C, 0x99, 0x26,
    0x0F, 0x50, 0x54, 0x00, 0x00, 0x00, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x80, 0x79, 0xA0, 0xA0, 0x50, 0x80, 0x28, 0xC0, 0x30, 0x20,
    0x3A, 0x00, 0x40, 0x8E, 0x00, 0x00, 0x00, 0x18, 0x00, 0x00, 0x00, 0xFC, 0x00, 0x61, 0x6B, 0x69,
    0x74, 0x61, 0x20, 0x70, 0x61, 0x6E, 0x65, 0x6C, 0x0A, 0x20, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x3B,
};

/* the descriptor of the desktop's size: the detailed timing's active pixels and lines and its pixel clock (the
   table's blanking, 160 pixels and 40 lines, at 60 Hz), and the checksum */
static VOID BuildEdid(PWOA64_DISPLAY Dev)
{
    ULONG Clock = (Dev->DeskWidth + 160) * (Dev->DeskHeight + 40) * 60 / 10000, i;
    UCHAR Sum = 0;

    RtlCopyMemory(Dev->Edid, gScaledEdid, W64_EDID_BYTES);
    Dev->Edid[54] = (UCHAR)Clock;
    Dev->Edid[55] = (UCHAR)(Clock >> 8);
    Dev->Edid[56] = (UCHAR)Dev->DeskWidth;
    Dev->Edid[58] = (UCHAR)(((Dev->DeskWidth >> 8) << 4) | (Dev->Edid[58] & 0x0F));
    Dev->Edid[59] = (UCHAR)Dev->DeskHeight;
    Dev->Edid[61] = (UCHAR)(((Dev->DeskHeight >> 8) << 4) | (Dev->Edid[61] & 0x0F));
    for (i = 0; i < W64_EDID_BYTES - 1; i++) {
        Sum = (UCHAR)(Sum + Dev->Edid[i]);
    }
    Dev->Edid[W64_EDID_BYTES - 1] = (UCHAR)(0 - Sum);
}

static NTSTATUS Woa64QueryDeviceDescriptor(IN_CONST_PVOID MiniportDeviceContext, IN_ULONG ChildUid,
                                           INOUT_PDXGK_DEVICE_DESCRIPTOR DeviceDescriptor)
{
    PWOA64_DISPLAY Dev = (PWOA64_DISPLAY)MiniportDeviceContext;
    ULONG Length;

    TRACE("QDES", ChildUid, ((ULONG64)DeviceDescriptor->DescriptorOffset << 32) | DeviceDescriptor->DescriptorLength);
    if (!Dev->HasEdid) {
        return STATUS_MONITOR_NO_DESCRIPTOR;
    }
    if (DeviceDescriptor->DescriptorOffset >= W64_EDID_BYTES) {
        return STATUS_MONITOR_NO_MORE_DESCRIPTOR_DATA;
    }
    Length = min(DeviceDescriptor->DescriptorLength, (ULONG)W64_EDID_BYTES - DeviceDescriptor->DescriptorOffset);
    RtlCopyMemory(DeviceDescriptor->DescriptorBuffer, Dev->Edid + DeviceDescriptor->DescriptorOffset, Length);
    return STATUS_SUCCESS;
}

static NTSTATUS Woa64SetPowerState(IN_CONST_PVOID MiniportDeviceContext, IN_ULONG DeviceUid,
                                   IN_DEVICE_POWER_STATE DevicePowerState, IN_POWER_ACTION ActionType)
{
    UNREFERENCED_PARAMETER(MiniportDeviceContext);
    TRACE("SPWR", DeviceUid, ((ULONG64)DevicePowerState << 32) | ActionType);
    return STATUS_SUCCESS;
}

static VOID Woa64ResetDevice(IN_CONST_PVOID MiniportDeviceContext)
{
    UNREFERENCED_PARAMETER(MiniportDeviceContext);
}

static VOID Woa64Unload(VOID)
{
    W64ReplayUnload();
}

static NTSTATUS Woa64QueryInterface(IN_CONST_PVOID MiniportDeviceContext, IN_PQUERY_INTERFACE QueryInterface)
{
    UNREFERENCED_PARAMETER(MiniportDeviceContext);
    TRACE("QINT", *(const ULONG64 *)QueryInterface->InterfaceType, QueryInterface->Version);
    return STATUS_NOT_SUPPORTED;
}

static VOID Woa64ControlEtwLogging(IN_BOOLEAN Enable, IN_ULONG Flags, IN_UCHAR Level)
{
    UNREFERENCED_PARAMETER(Enable);
    UNREFERENCED_PARAMETER(Flags);
    UNREFERENCED_PARAMETER(Level);
}

static NTSTATUS APIENTRY Woa64QueryAdapterInfo(IN_CONST_HANDLE hAdapter,
                                               IN_CONST_PDXGKARG_QUERYADAPTERINFO pQueryAdapterInfo)
{
    DXGK_DRIVERCAPS *Caps;

    if (gFullWddm) {
        return Woa64FullQueryAdapterInfo((PWOA64_DISPLAY)hAdapter, pQueryAdapterInfo);
    }

    TRACE("QAIF", pQueryAdapterInfo->Type, pQueryAdapterInfo->OutputDataSize);
    if (pQueryAdapterInfo->Type != DXGKQAITYPE_DRIVERCAPS) {
        return STATUS_NOT_SUPPORTED;
    }
    /* the header's DXGK_DRIVERCAPS (0x700A) is longer than the WIN8 one dxgkrnl may hand a display-only driver;
       everything written here lies before SupportSmoothRotation */
    if (pQueryAdapterInfo->OutputDataSize < (UINT)FIELD_OFFSET(DXGK_DRIVERCAPS, SupportSmoothRotation)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    Caps = (DXGK_DRIVERCAPS *)pQueryAdapterInfo->pOutputData;
    RtlZeroMemory(Caps, pQueryAdapterInfo->OutputDataSize);
    Caps->WDDMVersion = DXGKDDI_WDDMv1_2;
    Caps->HighestAcceptableAddress.QuadPart = -1;
    Caps->SupportNonVGA = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY Woa64SetPointerPosition(IN_CONST_HANDLE hAdapter,
                                                 IN_CONST_PDXGKARG_SETPOINTERPOSITION pSetPointerPosition)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pSetPointerPosition);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY Woa64SetPointerShape(IN_CONST_HANDLE hAdapter,
                                              IN_CONST_PDXGKARG_SETPOINTERSHAPE pSetPointerShape)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pSetPointerShape);
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS APIENTRY Woa64IsSupportedVidPn(IN_CONST_HANDLE hAdapter, INOUT_PDXGKARG_ISSUPPORTEDVIDPN pIsSupportedVidPn)
{
    UNREFERENCED_PARAMETER(hAdapter);
    /* one source, one target, one mode: any topology dxgkrnl can build from that is fine */
    TRACE_FEW("ISVP", 0, 0);
    pIsSupportedVidPn->IsVidPnSupported = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY Woa64RecommendFunctionalVidPn(IN_CONST_HANDLE hAdapter,
    IN_CONST_PDXGKARG_RECOMMENDFUNCTIONALVIDPN_CONST pRecommendFunctionalVidPn)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pRecommendFunctionalVidPn);
    TRACE("RFVP", 0, 0);
    return STATUS_GRAPHICS_NO_RECOMMENDED_FUNCTIONAL_VIDPN;
}

static NTSTATUS AddSourceModeSet(PWOA64_DISPLAY Dev, D3DKMDT_HVIDPN hVidPn, const DXGK_VIDPN_INTERFACE *VidPnIf,
                                 D3DDDI_VIDEO_PRESENT_SOURCE_ID SourceId)
{
    D3DKMDT_HVIDPNSOURCEMODESET hSet;
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *SetIf;
    D3DKMDT_VIDPN_SOURCE_MODE *Mode;
    NTSTATUS Status;

    Status = VidPnIf->pfnCreateNewSourceModeSet(hVidPn, SourceId, &hSet, &SetIf);
    if (!NT_SUCCESS(Status)) {
        if (!NT_SUCCESS(Status)) { TRACE("AMSX", Status, __LINE__); }
        return Status;
    }
    Status = SetIf->pfnCreateNewModeInfo(hSet, &Mode);
    if (NT_SUCCESS(Status)) {
        FillSourceMode(Dev, Mode);
        Status = SetIf->pfnAddMode(hSet, Mode);
        if (!NT_SUCCESS(Status)) {
            TRACE("ADMX", Status, __LINE__);
            SetIf->pfnReleaseModeInfo(hSet, Mode);
        }
    }
    if (NT_SUCCESS(Status)) {
        Status = VidPnIf->pfnAssignSourceModeSet(hVidPn, SourceId, hSet);
    }
    if (!NT_SUCCESS(Status)) {
        VidPnIf->pfnReleaseSourceModeSet(hVidPn, hSet);
    }
    if (!NT_SUCCESS(Status)) { TRACE("AMSX", Status, __LINE__); }
    return Status;
}

static NTSTATUS AddTargetModeSet(PWOA64_DISPLAY Dev, D3DKMDT_HVIDPN hVidPn, const DXGK_VIDPN_INTERFACE *VidPnIf,
                                 D3DDDI_VIDEO_PRESENT_TARGET_ID TargetId)
{
    D3DKMDT_HVIDPNTARGETMODESET hSet;
    const DXGK_VIDPNTARGETMODESET_INTERFACE *SetIf;
    D3DKMDT_VIDPN_TARGET_MODE *Mode;
    NTSTATUS Status;

    Status = VidPnIf->pfnCreateNewTargetModeSet(hVidPn, TargetId, &hSet, &SetIf);
    if (!NT_SUCCESS(Status)) {
        if (!NT_SUCCESS(Status)) { TRACE("AMSX", Status, __LINE__); }
        return Status;
    }
    Status = SetIf->pfnCreateNewModeInfo(hSet, &Mode);
    if (NT_SUCCESS(Status)) {
        FillModeSignal(Dev, &Mode->VideoSignalInfo);
        Mode->Preference = D3DKMDT_MP_PREFERRED;
        Status = SetIf->pfnAddMode(hSet, Mode);
        if (!NT_SUCCESS(Status)) {
            TRACE("ADMX", Status, __LINE__);
            SetIf->pfnReleaseModeInfo(hSet, Mode);
        }
    }
    if (NT_SUCCESS(Status)) {
        Status = VidPnIf->pfnAssignTargetModeSet(hVidPn, TargetId, hSet);
    }
    if (!NT_SUCCESS(Status)) {
        VidPnIf->pfnReleaseTargetModeSet(hVidPn, hSet);
    }
    if (!NT_SUCCESS(Status)) { TRACE("AMSX", Status, __LINE__); }
    return Status;
}

static NTSTATUS EnumPath(PWOA64_DISPLAY Dev, const DXGKARG_ENUMVIDPNCOFUNCMODALITY *Arg, const DXGK_VIDPN_INTERFACE *VidPnIf,
                         D3DKMDT_HVIDPNTOPOLOGY hTopology, const DXGK_VIDPNTOPOLOGY_INTERFACE *TopologyIf,
                         const D3DKMDT_VIDPN_PRESENT_PATH *Path)
{
    D3DKMDT_HVIDPN hVidPn = Arg->hConstrainingVidPn;
    NTSTATUS Status;
    BOOLEAN Pinned;

    /* source: offer our single mode unless a mode is already pinned or this source is the pivot */
    if (Arg->EnumPivotType != D3DKMDT_EPT_VIDPNSOURCE || Arg->EnumPivot.VidPnSourceId != Path->VidPnSourceId) {
        D3DKMDT_HVIDPNSOURCEMODESET hSet;
        const DXGK_VIDPNSOURCEMODESET_INTERFACE *SetIf;
        CONST D3DKMDT_VIDPN_SOURCE_MODE *PinnedMode = NULL;

        Status = VidPnIf->pfnAcquireSourceModeSet(hVidPn, Path->VidPnSourceId, &hSet, &SetIf);
        if (!NT_SUCCESS(Status)) {
            { TRACE("ECFX", Status, __LINE__); return Status; }
        }
        Status = SetIf->pfnAcquirePinnedModeInfo(hSet, &PinnedMode);
        Pinned = (NT_SUCCESS(Status) && PinnedMode != NULL);
        if (PinnedMode != NULL) {
            SetIf->pfnReleaseModeInfo(hSet, PinnedMode);
        }
        VidPnIf->pfnReleaseSourceModeSet(hVidPn, hSet);
        if (!Pinned) {
            Status = AddSourceModeSet(Dev, hVidPn, VidPnIf, Path->VidPnSourceId);
            if (!NT_SUCCESS(Status)) {
                { TRACE("ECFX", Status, __LINE__); return Status; }
            }
        }
    }

    /* target: same */
    if (Arg->EnumPivotType != D3DKMDT_EPT_VIDPNTARGET || Arg->EnumPivot.VidPnTargetId != Path->VidPnTargetId) {
        D3DKMDT_HVIDPNTARGETMODESET hSet;
        const DXGK_VIDPNTARGETMODESET_INTERFACE *SetIf;
        CONST D3DKMDT_VIDPN_TARGET_MODE *PinnedMode = NULL;

        Status = VidPnIf->pfnAcquireTargetModeSet(hVidPn, Path->VidPnTargetId, &hSet, &SetIf);
        if (!NT_SUCCESS(Status)) {
            { TRACE("ECFX", Status, __LINE__); return Status; }
        }
        Status = SetIf->pfnAcquirePinnedModeInfo(hSet, &PinnedMode);
        Pinned = (NT_SUCCESS(Status) && PinnedMode != NULL);
        if (PinnedMode != NULL) {
            SetIf->pfnReleaseModeInfo(hSet, PinnedMode);
        }
        VidPnIf->pfnReleaseTargetModeSet(hVidPn, hSet);
        if (!Pinned) {
            Status = AddTargetModeSet(Dev, hVidPn, VidPnIf, Path->VidPnTargetId);
            if (!NT_SUCCESS(Status)) {
                { TRACE("ECFX", Status, __LINE__); return Status; }
            }
        }
    }

    /* identity scaling and rotation only */
    {
        D3DKMDT_VIDPN_PRESENT_PATH Local = *Path;
        BOOLEAN Changed = FALSE;

        if (Path->ContentTransformation.Scaling == D3DKMDT_VPPS_UNPINNED && Arg->EnumPivotType != D3DKMDT_EPT_SCALING) {
            RtlZeroMemory(&Local.ContentTransformation.ScalingSupport, sizeof(Local.ContentTransformation.ScalingSupport));
            Local.ContentTransformation.ScalingSupport.Identity = 1;
            Changed = TRUE;
        }
        if (Path->ContentTransformation.Rotation == D3DKMDT_VPPR_UNPINNED && Arg->EnumPivotType != D3DKMDT_EPT_ROTATION) {
            RtlZeroMemory(&Local.ContentTransformation.RotationSupport, sizeof(Local.ContentTransformation.RotationSupport));
            Local.ContentTransformation.RotationSupport.Identity = 1;
            /* Windows 11's graphics kernel takes the path's support of a full adapter only with a rotation offset
               named too (VIDEO_DXGKRNL_FATAL_ERROR 0x1c otherwise); the build of Windows 10 Mobile knows no such
               bit there */
            if (gOsBuild >= 22000) {
                Local.ContentTransformation.RotationSupport.Offset0 = 1;
            }
            Changed = TRUE;
        }
        if (Changed) {
            Status = TopologyIf->pfnUpdatePathSupportInfo(hTopology, &Local);
            if (!NT_SUCCESS(Status)) {
                { TRACE("ECFX", Status, __LINE__); return Status; }
            }
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY Woa64EnumVidPnCofuncModality(IN_CONST_HANDLE hAdapter,
    IN_CONST_PDXGKARG_ENUMVIDPNCOFUNCMODALITY_CONST pEnumCofuncModality)
{
    PWOA64_DISPLAY Dev = (PWOA64_DISPLAY)hAdapter;
    const DXGK_VIDPN_INTERFACE *VidPnIf;
    D3DKMDT_HVIDPNTOPOLOGY hTopology;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *TopologyIf;
    CONST D3DKMDT_VIDPN_PRESENT_PATH *Path = NULL, *Next;
    NTSTATUS Status;

    TRACE_FEW("ECF0", pEnumCofuncModality->EnumPivotType, 0);
    Status = Dev->Dxgk.DxgkCbQueryVidPnInterface(pEnumCofuncModality->hConstrainingVidPn,
                                                 DXGK_VIDPN_INTERFACE_VERSION_V1, &VidPnIf);
    if (!NT_SUCCESS(Status)) {
        { TRACE("ECFX", Status, __LINE__); return Status; }
    }
    Status = VidPnIf->pfnGetTopology(pEnumCofuncModality->hConstrainingVidPn, &hTopology, &TopologyIf);
    if (!NT_SUCCESS(Status)) {
        { TRACE("ECFX", Status, __LINE__); return Status; }
    }
    Status = TopologyIf->pfnAcquireFirstPathInfo(hTopology, &Path);
    if (Status == STATUS_GRAPHICS_DATASET_IS_EMPTY) {
        TRACE("ECFE", 0, __LINE__);
        return STATUS_SUCCESS;
    }
    while (NT_SUCCESS(Status) && Path != NULL) {
        Status = EnumPath(Dev, pEnumCofuncModality, VidPnIf, hTopology, TopologyIf, Path);
        if (!NT_SUCCESS(Status)) {
            TopologyIf->pfnReleasePathInfo(hTopology, Path);
            { TRACE("ECFX", Status, __LINE__); return Status; }
        }
        Status = TopologyIf->pfnAcquireNextPathInfo(hTopology, Path, &Next);
        TopologyIf->pfnReleasePathInfo(hTopology, Path);
        Path = Next;
        if (Status == STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET) {
            TRACE_FEW("ECFM", 0, pEnumCofuncModality->EnumPivotType);
            return STATUS_SUCCESS;
        }
    }
    TRACE_FEW("ECFM", Status, pEnumCofuncModality->EnumPivotType);
    { TRACE("ECFX", Status, __LINE__); return Status; }
}

static NTSTATUS APIENTRY Woa64SetVidPnSourceVisibility(IN_CONST_HANDLE hAdapter,
    IN_CONST_PDXGKARG_SETVIDPNSOURCEVISIBILITY pSetVidPnSourceVisibility)
{
    PWOA64_DISPLAY Dev = (PWOA64_DISPLAY)hAdapter;

    if (Dev->Visible && !pSetVidPnSourceVisibility->Visible) {
        FillFramebuffer(Dev, 0xFF000000);
    }
    Dev->Visible = pSetVidPnSourceVisibility->Visible;
    TRACE("VISB", Dev->Visible, 0);
    if (Dev->Full != NULL) {
        Woa64FullVisibility(Dev, Dev->Visible);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY Woa64CommitVidPn(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_COMMITVIDPN_CONST pCommitVidPn)
{
    TRACE("CMVP", pCommitVidPn->AffectedVidPnSourceId, 0);
    if (((PWOA64_DISPLAY)hAdapter)->Full != NULL) {
        Woa64FullCommitVidPn((PWOA64_DISPLAY)hAdapter, pCommitVidPn);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY Woa64UpdateActiveVidPnPresentPath(IN_CONST_HANDLE hAdapter,
    IN_CONST_PDXGKARG_UPDATEACTIVEVIDPNPRESENTPATH_CONST pUpdateActiveVidPnPresentPath)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pUpdateActiveVidPnPresentPath);
    TRACE("UAPP", 0, 0);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY Woa64RecommendMonitorModes(IN_CONST_HANDLE hAdapter,
    IN_CONST_PDXGKARG_RECOMMENDMONITORMODES_CONST pRecommendMonitorModes)
{
    PWOA64_DISPLAY Dev = (PWOA64_DISPLAY)hAdapter;
    const DXGK_MONITORSOURCEMODESET_INTERFACE *SetIf = pRecommendMonitorModes->pMonitorSourceModeSetInterface;
    D3DKMDT_MONITOR_SOURCE_MODE *Mode;
    NTSTATUS Status;

    Status = SetIf->pfnCreateNewModeInfo(pRecommendMonitorModes->hMonitorSourceModeSet, &Mode);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    FillModeSignal(Dev, &Mode->VideoSignalInfo);
    Mode->ColorBasis = D3DKMDT_CB_SRGB;
    Mode->ColorCoeffDynamicRanges.FirstChannel = 8;
    Mode->ColorCoeffDynamicRanges.SecondChannel = 8;
    Mode->ColorCoeffDynamicRanges.ThirdChannel = 8;
    Mode->ColorCoeffDynamicRanges.FourthChannel = 8;
    Mode->Origin = D3DKMDT_MCO_DRIVER;
    Mode->Preference = D3DKMDT_MP_PREFERRED;
    Status = SetIf->pfnAddMode(pRecommendMonitorModes->hMonitorSourceModeSet, Mode);
    if (!NT_SUCCESS(Status)) {
        SetIf->pfnReleaseModeInfo(pRecommendMonitorModes->hMonitorSourceModeSet, Mode);
        /* already there from an earlier call */
        if (Status == STATUS_GRAPHICS_MODE_ALREADY_IN_MODESET) {
            Status = STATUS_SUCCESS;
        }
    }
    TRACE("RMMD", Status, 0);
    return Status;
}

static NTSTATUS APIENTRY Woa64QueryVidPnHWCapability(IN_CONST_HANDLE hAdapter,
    INOUT_PDXGKARG_QUERYVIDPNHWCAPABILITY pVidPnHWCaps)
{
    UNREFERENCED_PARAMETER(hAdapter);
    TRACE("QHWC", pVidPnHWCaps->SourceId, pVidPnHWCaps->TargetId);
    RtlZeroMemory(&pVidPnHWCaps->VidPnHWCaps, sizeof(pVidPnHWCaps->VidPnHWCaps));
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY Woa64PresentDisplayOnly(IN_CONST_HANDLE hAdapter,
    IN_CONST_PDXGKARG_PRESENT_DISPLAYONLY pPresentDisplayOnly)
{
    PWOA64_DISPLAY Dev = (PWOA64_DISPLAY)hAdapter;
    const DXGKARG_PRESENT_DISPLAYONLY *P = pPresentDisplayOnly;
    SIZE_T Size;
    PMDL Mdl;
    const UCHAR *Src;
    ULONG i;
    ULONG RowFirst = 0;

    BOOLEAN Trace = (gPresents++ < 8);

    if (Trace) {
        TRACE("PRES", ((ULONG64)P->NumMoves << 32) | P->NumDirtyRects, ((ULONG64)Dev->Visible << 32) | P->BytesPerPixel);
        TRACE("PRS1", P->pSource, ((ULONG64)(ULONG)P->Pitch << 32) | (Dev->Started ? 2 : 0) | (Dev->Fb != NULL ? 1 : 0));
        if (P->NumDirtyRects != 0) {
            const RECT *R = &P->pDirtyRect[0];
            TRACE("PRSR", ((ULONG64)(ULONG)R->left << 32) | (ULONG)R->top, ((ULONG64)(ULONG)R->right << 32) | (ULONG)R->bottom);
        }
    }
    if (!Dev->Started || !Dev->Visible || Dev->Fb == NULL) {
        if (Trace) { TRACE("PRSX", 0, __LINE__); }
        return STATUS_SUCCESS;
    }
    if (P->BytesPerPixel != FB_BPP || P->Pitch <= 0 || (ULONG)P->Pitch < Dev->DeskWidth * FB_BPP) {
        if (Trace) { TRACE("PRSX", STATUS_INVALID_PARAMETER, __LINE__); }
        return STATUS_INVALID_PARAMETER;
    }

    /* The source image belongs to the caller; lock the rows the rectangles need for the duration of the copy (the
       scaler reads whole 4-line blocks). Locking the whole desktop each present cost ~3600 pages per frame. */
    {
        LONG Lo = (LONG)Dev->DeskHeight, Hi = 0;
        for (i = 0; i < P->NumMoves; i++) {
            Lo = min(Lo, P->pMoves[i].DestRect.top);
            Hi = max(Hi, P->pMoves[i].DestRect.bottom);
        }
        for (i = 0; i < P->NumDirtyRects; i++) {
            Lo = min(Lo, P->pDirtyRect[i].top);
            Hi = max(Hi, P->pDirtyRect[i].bottom);
        }
        Lo = max(Lo, 0) / 4 * 4;
        Hi = min((Hi + 3) / 4 * 4, (LONG)Dev->DeskHeight);
        if (Hi <= Lo) {
            return STATUS_SUCCESS;
        }
        RowFirst = (ULONG)Lo;
        Size = (SIZE_T)P->Pitch * (ULONG)(Hi - Lo);
    }
    Mdl = IoAllocateMdl((PUCHAR)P->pSource + (SIZE_T)P->Pitch * RowFirst, (ULONG)Size, FALSE, FALSE, NULL);
    if (Mdl == NULL) {
        if (Trace) { TRACE("PRSX", STATUS_INSUFFICIENT_RESOURCES, __LINE__); }
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    __try {
        MmProbeAndLockPages(Mdl, KernelMode, IoReadAccess);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        NTSTATUS Code = GetExceptionCode();
        IoFreeMdl(Mdl);
        if (Trace) { TRACE("PRSX", Code, __LINE__); }
        return Code;
    }
    Src = (const UCHAR *)MmGetSystemAddressForMdlSafe(Mdl, HighPagePriority | MdlMappingNoExecute);
    if (Src != NULL) {
        Src -= (SIZE_T)P->Pitch * RowFirst;   /* row y of the source at Src + y * Pitch; only locked rows are read */
        if (Dev->Scaled && !Dev->BandsCleared) {
            /* what the firmware left above and below the picture */
            FillFramebuffer(Dev, 0xFF000000);
            Dev->BandsCleared = TRUE;
        }
        /* moved areas already hold their new content in the source image */
        for (i = 0; i < P->NumMoves; i++) {
            CopyRect(Dev, Src, P->Pitch, &P->pMoves[i].DestRect);
        }
        for (i = 0; i < P->NumDirtyRects; i++) {
            CopyRect(Dev, Src, P->Pitch, &P->pDirtyRect[i]);
        }
        KeMemoryBarrier();
        if (Trace) { TRACE("PRSK", *(const ULONG *)(Src + (SIZE_T)P->Pitch * RowFirst), *(volatile ULONG *)Dev->Fb); }
    }
    MmUnlockPages(Mdl);
    IoFreeMdl(Mdl);
    if (Trace && Src == NULL) { TRACE("PRSX", STATUS_INSUFFICIENT_RESOURCES, __LINE__); }
    return Src != NULL ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
}

static NTSTATUS Woa64StopDeviceAndReleasePostDisplayOwnership(_In_ PVOID MiniportDeviceContext,
    _In_ D3DDDI_VIDEO_PRESENT_TARGET_ID TargetId, _Out_ PDXGK_DISPLAY_INFORMATION DisplayInfo)
{
    PWOA64_DISPLAY Dev = (PWOA64_DISPLAY)MiniportDeviceContext;

    TRACE("SREL", TargetId, 0);
    RtlZeroMemory(DisplayInfo, sizeof(*DisplayInfo));
    DisplayInfo->Width = Dev->Width;
    DisplayInfo->Height = Dev->Height;
    DisplayInfo->Pitch = Dev->Pitch;
    DisplayInfo->ColorFormat = D3DDDIFMT_A8R8G8B8;
    DisplayInfo->PhysicAddress = Dev->FbPhys;
    DisplayInfo->TargetId = TargetId;
    DisplayInfo->AcpiId = 0;
    return Woa64StopDevice(MiniportDeviceContext);
}

static NTSTATUS Woa64SystemDisplayEnable(_In_ PVOID MiniportDeviceContext, _In_ D3DDDI_VIDEO_PRESENT_TARGET_ID TargetId,
    _In_ PDXGKARG_SYSTEM_DISPLAY_ENABLE_FLAGS Flags, _Out_ UINT *Width, _Out_ UINT *Height,
    _Out_ D3DDDIFORMAT *ColorFormat)
{
    PWOA64_DISPLAY Dev = (PWOA64_DISPLAY)MiniportDeviceContext;

    UNREFERENCED_PARAMETER(Flags);

    TRACE("SDEN", TargetId, Dev->Fb != NULL);
    if (Dev->Fb == NULL) {
        return STATUS_UNSUCCESSFUL;
    }
    *Width = Dev->Width;
    *Height = Dev->Height;
    *ColorFormat = D3DDDIFMT_A8R8G8B8;
    Dev->Visible = TRUE;
    return STATUS_SUCCESS;
}

static VOID Woa64SystemDisplayWrite(_In_ PVOID MiniportDeviceContext, _In_reads_bytes_(SourceHeight * SourceStride) PVOID Source,
    _In_ UINT SourceWidth, _In_ UINT SourceHeight, _In_ UINT SourceStride, _In_ UINT X, _In_ UINT Y)
{
    PWOA64_DISPLAY Dev = (PWOA64_DISPLAY)MiniportDeviceContext;
    RECT R;
    UINT y;
    const UCHAR *Src = (const UCHAR *)Source;
    INT PositionX = (INT)X, PositionY = (INT)Y;

    if (Dev->Fb == NULL) {
        return;
    }
    R.left = max(PositionX, 0);
    R.top = max(PositionY, 0);
    R.right = min(PositionX + (INT)SourceWidth, (INT)Dev->Width);
    R.bottom = min(PositionY + (INT)SourceHeight, (INT)Dev->Height);
    if (R.right <= R.left || R.bottom <= R.top) {
        return;
    }
    for (y = (UINT)R.top; y < (UINT)R.bottom; y++) {
        RtlCopyMemory(Dev->Fb + (SIZE_T)y * Dev->Pitch + (SIZE_T)R.left * FB_BPP,
                      Src + (SIZE_T)(y - PositionY) * SourceStride + (SIZE_T)(R.left - PositionX) * FB_BPP,
                      (SIZE_T)(R.right - R.left) * FB_BPP);
    }
    KeMemoryBarrier();
}

/* ---------------------------------------------------------------------------------------------------------------- */


/* one REG_DWORD of the service's Parameters key; *Value is left alone unless the value exists */
static NTSTATUS ReadParameter(PUNICODE_STRING RegistryPath, PCWSTR ValueName, PULONG Value)
{
    /* the same plain ZwOpenKey/ZwQueryValueKey path Woa64Wdt uses for its MonitorHandoff value */
    OBJECT_ATTRIBUTES Oa;
    UNICODE_STRING Name;
    HANDLE Service, Params;
    UCHAR Buffer[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    PKEY_VALUE_PARTIAL_INFORMATION Info = (PKEY_VALUE_PARTIAL_INFORMATION)Buffer;
    ULONG Length;
    NTSTATUS Status;

    InitializeObjectAttributes(&Oa, RegistryPath, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    Status = ZwOpenKey(&Service, KEY_READ, &Oa);
    if (NT_SUCCESS(Status)) {
        RtlInitUnicodeString(&Name, L"Parameters");
        InitializeObjectAttributes(&Oa, &Name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, Service, NULL);
        Status = ZwOpenKey(&Params, KEY_READ, &Oa);
        if (NT_SUCCESS(Status)) {
            RtlInitUnicodeString(&Name, ValueName);
            Status = ZwQueryValueKey(Params, &Name, KeyValuePartialInformation, Info, sizeof(Buffer), &Length);
            if (NT_SUCCESS(Status) && (Info->Type == REG_DWORD) && (Info->DataLength == sizeof(ULONG))) {
                *Value = *(PULONG)Info->Data;
            }
            ZwClose(Params);
        }
        ZwClose(Service);
    }
    return Status;
}

static BOOLEAN ReadMonitorTrace(PUNICODE_STRING RegistryPath)
{
    ULONG Value = 0;

    gDiag[2] = (ULONG)ReadParameter(RegistryPath, L"MonitorTrace", &Value);
    gDiag[3] = Value;
    return Value == 1;
}

/* the full miniport's table: the DDIs both modes share from here, the rest from Woa64Wddm.c */
static NTSTATUS InitializeFull(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    DRIVER_INITIALIZATION_DATA Init;

    RtlZeroMemory(&Init, sizeof(Init));
    Init.Version = DXGKDDI_INTERFACE_VERSION_WDDM2_2;
    Init.DxgkDdiAddDevice = Woa64AddDevice;
    Init.DxgkDdiStartDevice = Woa64StartDevice;
    Init.DxgkDdiStopDevice = Woa64StopDevice;
    Init.DxgkDdiRemoveDevice = Woa64RemoveDevice;
    Init.DxgkDdiDispatchIoRequest = Woa64DispatchIoRequest;
    Init.DxgkDdiInterruptRoutine = Woa64InterruptRoutine;
    Init.DxgkDdiDpcRoutine = Woa64DpcRoutine;
    Init.DxgkDdiQueryChildRelations = Woa64QueryChildRelations;
    Init.DxgkDdiQueryChildStatus = Woa64QueryChildStatus;
    Init.DxgkDdiQueryDeviceDescriptor = Woa64QueryDeviceDescriptor;
    Init.DxgkDdiSetPowerState = Woa64SetPowerState;
    Init.DxgkDdiResetDevice = Woa64ResetDevice;
    Init.DxgkDdiUnload = Woa64Unload;
    Init.DxgkDdiQueryInterface = Woa64QueryInterface;
    Init.DxgkDdiControlEtwLogging = Woa64ControlEtwLogging;
    Init.DxgkDdiQueryAdapterInfo = Woa64QueryAdapterInfo;
    Init.DxgkDdiSetPointerPosition = Woa64SetPointerPosition;
    Init.DxgkDdiSetPointerShape = Woa64SetPointerShape;
    Init.DxgkDdiIsSupportedVidPn = Woa64IsSupportedVidPn;
    Init.DxgkDdiRecommendFunctionalVidPn = Woa64RecommendFunctionalVidPn;
    Init.DxgkDdiEnumVidPnCofuncModality = Woa64EnumVidPnCofuncModality;
    Init.DxgkDdiSetVidPnSourceVisibility = Woa64SetVidPnSourceVisibility;
    Init.DxgkDdiCommitVidPn = Woa64CommitVidPn;
    Init.DxgkDdiUpdateActiveVidPnPresentPath = Woa64UpdateActiveVidPnPresentPath;
    Init.DxgkDdiRecommendMonitorModes = Woa64RecommendMonitorModes;
    Init.DxgkDdiQueryVidPnHWCapability = Woa64QueryVidPnHWCapability;
    Init.DxgkDdiStopDeviceAndReleasePostDisplayOwnership = Woa64StopDeviceAndReleasePostDisplayOwnership;
    Init.DxgkDdiSystemDisplayEnable = Woa64SystemDisplayEnable;
    Init.DxgkDdiSystemDisplayWrite = Woa64SystemDisplayWrite;
    Woa64FullFillInit(&Init);

    return DxgkInitialize(DriverObject, RegistryPath, &Init);
}

NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    KMDDOD_INITIALIZATION_DATA Init;
    NTSTATUS Status;
    ULONG FullWddm = 0, WddmCaps = 0;

    gTrace = ReadMonitorTrace(RegistryPath);
    TRACE("DENT", 0, 0);

    (VOID)ReadParameter(RegistryPath, L"FullWddm", &FullWddm);
    (VOID)ReadParameter(RegistryPath, L"ScaledDesktop", &gScaledDesktop);
    {
        RTL_OSVERSIONINFOW Os;

        RtlZeroMemory(&Os, sizeof(Os));
        Os.dwOSVersionInfoSize = sizeof(Os);
        if (NT_SUCCESS(RtlGetVersion(&Os))) {
            gOsBuild = Os.dwBuildNumber;
        }
    }
    if (FullWddm != 0) {
        (VOID)ReadParameter(RegistryPath, L"WddmCaps", &WddmCaps);
        gWddmCaps = (WddmCaps == 1) ? 1 : 0;
        (VOID)ReadParameter(RegistryPath, L"UmdConfig", &gUmdConfig);
        (VOID)ReadParameter(RegistryPath, L"SchedConfig", &gSchedConfig);
        TRACE("FSCH", gSchedConfig, 0);
        TRACE("FWDM", FullWddm, ((ULONG64)gUmdConfig << 32) | WddmCaps);
        gFullWddm = TRUE;
        Status = InitializeFull(DriverObject, RegistryPath);
        TRACE("FINI", Status, DXGKDDI_INTERFACE_VERSION_WDDM2_2);
        if (NT_SUCCESS(Status)) {
            return Status;
        }
        /* safety net: never leave the boot without an adapter (Basic Display is disabled in this image) */
        gFullWddm = FALSE;
    }

    RtlZeroMemory(&Init, sizeof(Init));
    Init.Version = DXGKDDI_INTERFACE_VERSION_WIN8;
    Init.DxgkDdiAddDevice = Woa64AddDevice;
    Init.DxgkDdiStartDevice = Woa64StartDevice;
    Init.DxgkDdiStopDevice = Woa64StopDevice;
    Init.DxgkDdiRemoveDevice = Woa64RemoveDevice;
    Init.DxgkDdiDispatchIoRequest = Woa64DispatchIoRequest;
    Init.DxgkDdiInterruptRoutine = Woa64InterruptRoutine;
    Init.DxgkDdiDpcRoutine = Woa64DpcRoutine;
    Init.DxgkDdiQueryChildRelations = Woa64QueryChildRelations;
    Init.DxgkDdiQueryChildStatus = Woa64QueryChildStatus;
    Init.DxgkDdiQueryDeviceDescriptor = Woa64QueryDeviceDescriptor;
    Init.DxgkDdiSetPowerState = Woa64SetPowerState;
    Init.DxgkDdiResetDevice = Woa64ResetDevice;
    Init.DxgkDdiUnload = Woa64Unload;
    Init.DxgkDdiQueryInterface = Woa64QueryInterface;
    Init.DxgkDdiControlEtwLogging = Woa64ControlEtwLogging;
    Init.DxgkDdiQueryAdapterInfo = Woa64QueryAdapterInfo;
    Init.DxgkDdiSetPointerPosition = Woa64SetPointerPosition;
    Init.DxgkDdiSetPointerShape = Woa64SetPointerShape;
    Init.DxgkDdiIsSupportedVidPn = Woa64IsSupportedVidPn;
    Init.DxgkDdiRecommendFunctionalVidPn = Woa64RecommendFunctionalVidPn;
    Init.DxgkDdiEnumVidPnCofuncModality = Woa64EnumVidPnCofuncModality;
    Init.DxgkDdiSetVidPnSourceVisibility = Woa64SetVidPnSourceVisibility;
    Init.DxgkDdiCommitVidPn = Woa64CommitVidPn;
    Init.DxgkDdiUpdateActiveVidPnPresentPath = Woa64UpdateActiveVidPnPresentPath;
    Init.DxgkDdiRecommendMonitorModes = Woa64RecommendMonitorModes;
    Init.DxgkDdiQueryVidPnHWCapability = Woa64QueryVidPnHWCapability;
    Init.DxgkDdiPresentDisplayOnly = Woa64PresentDisplayOnly;
    Init.DxgkDdiStopDeviceAndReleasePostDisplayOwnership = Woa64StopDeviceAndReleasePostDisplayOwnership;
    Init.DxgkDdiSystemDisplayEnable = Woa64SystemDisplayEnable;
    Init.DxgkDdiSystemDisplayWrite = Woa64SystemDisplayWrite;

    Status = DxgkInitializeDisplayOnlyDriver(DriverObject, RegistryPath, &Init);
    if (FullWddm != 0) {
        TRACE("FFBK", Status, 0);
    }
    TRACE("DINI", Status, 0);
    return Status;
}

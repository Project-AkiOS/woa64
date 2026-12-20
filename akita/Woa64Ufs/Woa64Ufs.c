/*++

  Woa64Ufs: a Storport miniport for the UFS host of the Google Pixel 8a (Tensor G3, Samsung/Exynos UFS IP).

  The generic UFSHCI path (storufs.sys) does not work on this host: bringing the link up and changing its power
  mode needs Samsung's PHY/UniPro programming, and every request slot needs its "nexus type" set before its
  doorbell. This driver therefore:

  - adopts the controller as the UEFI firmware leaves it (host enabled, link up in its high-speed mode, device
    initialised): it stops the firmware's request lists and installs its own, without resetting the host
  - marks each slot as carrying a SCSI command before ringing its doorbell
  - splits data buffers into PRDT entries of at most 4 KiB, the host's limit
  - runs a request on a page-aligned bounce buffer of its slot when the buffer has a piece that does not start on a
    4 KiB boundary, or a short piece that is not the last: the host moves a whole 4 KiB for such entries and overwrites
    the memory behind them (boots r11/r12: pool corruption, bugchecks 7E/C5; the EL2 monitor bounced the same requests
    for storufs)
  - completes a slot when the host clears its doorbell bit, from the interrupt and from a 10 ms timer while any
    request is outstanding: the host sometimes finishes requests without raising IS.UTRCS (seen with storufs in
    boots r6/r7), and a lost interrupt must not cost a request timeout and a host reset

  Only SCSI COMMAND UPIUs are sent; the UFS logical units 0-7 are reported as LUNs 0-7 of target 0.

  SPDX-License-Identifier: BSD-2-Clause-Patent

--*/

#include <ntddk.h>
#include <storport.h>
#include "Ufshci.h"

#define W64U_SLOTS            16                    // request slots used (the host has 32)
#define W64U_LUNS             8
#define W64U_PRDT_MAX         128                   // 128 x 4 KiB per request
#define W64U_MAX_TRANSFER     (32 * PRDT_ENTRY_MAX_BYTES)   // 128 KiB, also each slot's bounce buffer

//
// One command descriptor (UCD) per slot: command UPIU, response UPIU, PRDT
//
#define UCD_CMD_OFFSET        0x000
#define UCD_RSP_OFFSET        0x200
#define UCD_PRDT_OFFSET       0x400
#define UCD_SIZE              (UCD_PRDT_OFFSET + W64U_PRDT_MAX * sizeof (PRDT_ENTRY))

#define UTRL_SIZE             0x400                 // 32 descriptors; the list must be 1 KiB aligned
#define UTMRL_SIZE            0x400                 // up to 8 task management descriptors, 1 KiB aligned
#define UNCACHED_SIZE         (W64U_SLOTS * W64U_MAX_TRANSFER + UTRL_SIZE + UTMRL_SIZE + W64U_SLOTS * UCD_SIZE)  // bounce first: page aligned
#define W64U_CLEAR_WAIT_US    100000                // slots / task requests must settle within this
#define UFS_UTRLCNR           0x64                  // UFSHCI 3.0 completion notification (write 1 to clear)
#define W64U_POLL_US          10000

//
// Bring-up trace points for the EL2 monitor (hvc #0x415A), only when the service's Parameters\MonitorTrace is 1
// (an HVC without the monitor is undefined)
//
extern VOID Woa64UfsHvcTrace (ULONG Tag, ULONG64 A, ULONG64 B);
static BOOLEAN gTrace;
#define TAG4(a, b, c, d) ((ULONG)(a) | ((ULONG)(b) << 8) | ((ULONG)(c) << 16) | ((ULONG)(d) << 24))
#define TRACE(t, a, b) do { if (gTrace) Woa64UfsHvcTrace (TAG4 (t[0], t[1], t[2], t[3]), (ULONG64)(a), (ULONG64)(b)); } while (0)
#define TRACE_FEW(t, a, b) do { static LONG n_; if (InterlockedIncrement (&n_) <= 8) TRACE (t, a, b); } while (0)

typedef struct _W64U_EXTENSION {
    PUCHAR               Hci;                       // the mapped registers
    ULONG                Cap;
    PUTRD                Utrl;
    PHYSICAL_ADDRESS     UtrlPa;
    PUTMRD               Utmrl;
    PHYSICAL_ADDRESS     UtmrlPa;
    BOOLEAN              TmReady;
    ULONG                Fatal;                     // fatal error interrupts seen
    PUCHAR               Ucd[W64U_SLOTS];
    PHYSICAL_ADDRESS     UcdPa[W64U_SLOTS];
    PSCSI_REQUEST_BLOCK  Srb[W64U_SLOTS];
    PUCHAR               Bounce[W64U_SLOTS];
    PHYSICAL_ADDRESS     BouncePa[W64U_SLOTS];
    ULONG                Bounced;                   // slots running on their bounce buffer (reads: copy out at the end)
    ULONG                BounceCount;
    ULONG                Busy;                      // slots taken by a request (descriptor may still be in the making)
    ULONG                Issued;                    // slots whose doorbell was rung: only these can have completed
    BOOLEAN              Running;
    BOOLEAN              TimerArmed;
    ULONG                Rescued;                   // slots the timer found finished without an interrupt
} W64U_EXTENSION, *PW64U_EXTENSION;

static
ULONG
W64uRead (
    _In_ PW64U_EXTENSION Ext,
    _In_ ULONG Offset
    )
{
    return StorPortReadRegisterUlong (Ext, (PULONG)(Ext->Hci + Offset));
}

static
VOID
W64uWrite (
    _In_ PW64U_EXTENSION Ext,
    _In_ ULONG Offset,
    _In_ ULONG Value
    )
{
    StorPortWriteRegisterUlong (Ext, (PULONG)(Ext->Hci + Offset), Value);
}

static
VOID
W64uBarrier (
    VOID
    )
{
#if defined(_M_ARM64)
    __dmb (0xF /* SY */);                      // descriptors (uncached memory) before the doorbell (device)
#else
    MemoryBarrier ();
#endif
}

static
VOID
W64uPutBe32 (
    _Out_writes_bytes_(4) PUCHAR Out,
    _In_ ULONG Value
    )
{
    Out[0] = (UCHAR)(Value >> 24);
    Out[1] = (UCHAR)(Value >> 16);
    Out[2] = (UCHAR)(Value >> 8);
    Out[3] = (UCHAR)Value;
}

static
ULONG
W64uGetBe32 (
    _In_reads_bytes_(4) const UCHAR *In
    )
{
    return ((ULONG)In[0] << 24) | ((ULONG)In[1] << 16) | ((ULONG)In[2] << 8) | In[3];
}

//
// The controller as the firmware left it: stop its lists, install ours, enable the completion interrupt
//
static
BOOLEAN
W64uStartController (
    _In_ PW64U_EXTENSION Ext
    )
{
    ULONG  Hcs = W64uRead (Ext, UFS_HCS);

    if (((W64uRead (Ext, UFS_HCE) & 1) == 0) || ((Hcs & (HCS_DP | HCS_UTRLRDY)) != (HCS_DP | HCS_UTRLRDY))) {
        StorPortDebugPrint (0, "Woa64Ufs: host not left enabled by the firmware (HCE %x, HCS %x)\n",
                            W64uRead (Ext, UFS_HCE), Hcs);
        TRACE ("UNOH", W64uRead (Ext, UFS_HCE), Hcs);
        return FALSE;
    }

    W64uWrite (Ext, UFS_IE, 0);
    W64uWrite (Ext, UFS_UTRLRSR, 0);
    W64uWrite (Ext, UFS_UTMRLRSR, 0);
    W64uWrite (Ext, UFS_IS, 0xFFFFFFFF);
    W64uWrite (Ext, UFS_UTRIACR, 0);                // no interrupt aggregation
    W64uWrite (Ext, UFS_UTRLBA, Ext->UtrlPa.LowPart);
    W64uWrite (Ext, UFS_UTRLBAU, (ULONG)Ext->UtrlPa.HighPart);
    W64uWrite (Ext, UFS_UTRLRSR, 1);
    Ext->TmReady = FALSE;
    if (Hcs & HCS_UTMRLRDY) {
        W64uWrite (Ext, UFS_UTMRLBA, Ext->UtmrlPa.LowPart);
        W64uWrite (Ext, UFS_UTMRLBAU, (ULONG)Ext->UtmrlPa.HighPart);
        W64uWrite (Ext, UFS_UTMRLRSR, 1);
        Ext->TmReady = TRUE;
    }
    W64uWrite (Ext, UFS_IE, IS_UTRCS | IS_ERRORS);
    Ext->Busy    = 0;
    Ext->Issued  = 0;
    Ext->Running = TRUE;
    StorPortDebugPrint (0, "Woa64Ufs: started (CAP %x, VER %x, HCS %x)\n", Ext->Cap, W64uRead (Ext, UFS_VER), Hcs);
    TRACE ("USTA", Ext->Cap, ((ULONG64)W64uRead (Ext, UFS_VER) << 32) | Hcs);
    return TRUE;
}

static
VOID
W64uComplete (
    _In_ PW64U_EXTENSION Ext,
    _In_ ULONG Slot
    )
{
    PSCSI_REQUEST_BLOCK  Srb = Ext->Srb[Slot];
    PUPIU_RESPONSE       Rsp = (PUPIU_RESPONSE)(Ext->Ucd[Slot] + UCD_RSP_OFFSET);
    ULONG                Ocs = Ext->Utrl[Slot].Ocs & 0xFF;
    ULONG                Residual;
    ULONG                SenseLength;
    BOOLEAN              Bounced = (Ext->Bounced & (1u << Slot)) != 0;

    Ext->Bounced &= ~(1u << Slot);
    Ext->Srb[Slot] = NULL;
    Ext->Busy &= ~(1u << Slot);
    if (Srb == NULL) {
        return;
    }

    // as Linux: the SCSI status decides; the device sets Response to "target failure" alongside CHECK CONDITION
    // (seen in boot r11: OCS 0, RESPONSE UPIU, response 1), so that byte is only traced
    if ((Rsp->Response != 0) || (Rsp->Status != SCSISTAT_GOOD)) {
        TRACE_FEW ("URSP", ((ULONG64)Srb->Cdb[0] << 32) | ((ULONG64)Rsp->Response << 8) | Rsp->Status,
                   ((ULONG64)Srb->Cdb[1] << 56) | ((ULONG64)Srb->Cdb[2] << 48) | ((ULONG64)Srb->Cdb[3] << 40) |
                   ((ULONG64)Srb->Cdb[7] << 32) | ((ULONG64)Srb->Cdb[8] << 24) |
                   ((ULONG64)(Rsp->SenseData[2] & 0xF) << 16) | ((ULONG64)Rsp->SenseData[12] << 8) | Rsp->SenseData[13]);
    }

    if ((Ocs != OCS_SUCCESS) || (Rsp->TransactionType != UPIU_TYPE_RESPONSE)) {
        StorPortDebugPrint (0, "Woa64Ufs: slot %u failed (OCS %x, UPIU %x, response %x)\n", Slot, Ocs,
                            Rsp->TransactionType, Rsp->Response);
        Srb->SrbStatus = SRB_STATUS_ERROR;
        TRACE_FEW ("UFAI", Slot, ((ULONG64)Ocs << 16) | ((ULONG64)Rsp->TransactionType << 8) | Rsp->Response);
    } else if (Rsp->Status == SCSISTAT_GOOD) {
        Srb->SrbStatus = SRB_STATUS_SUCCESS;
        Residual = W64uGetBe32 (Rsp->ResidualTransferCount);
        if ((Residual != 0) && (Residual <= Srb->DataTransferLength)) {
            Srb->DataTransferLength -= Residual;
            Srb->SrbStatus = SRB_STATUS_DATA_OVERRUN;   // an underrun, as Storport reports it
        }

        if (Bounced && (Srb->SrbFlags & SRB_FLAGS_DATA_IN)) {
            RtlCopyMemory (Srb->DataBuffer, Ext->Bounce[Slot], Srb->DataTransferLength);
        }

        // the caching page tells Windows whether the device has a write cache (WCE): only then does disk.sys send
        // SYNCHRONIZE CACHE for a flush and FUA for write-through
        if (((Srb->Cdb[0] == SCSIOP_MODE_SENSE10) || (Srb->Cdb[0] == SCSIOP_MODE_SENSE)) && (Srb->DataBuffer != NULL) &&
            (Srb->DataTransferLength >= 16)) {
            PUCHAR  D = (PUCHAR)Srb->DataBuffer;

            TRACE_FEW ("UMSN", ((ULONG64)Srb->Cdb[0] << 56) | ((ULONG64)Srb->Cdb[1] << 48) | ((ULONG64)Srb->Cdb[2] << 40) |
                               ((ULONG64)Srb->Lun << 32) | Srb->DataTransferLength,
                       ((ULONG64)D[0] << 56) | ((ULONG64)D[1] << 48) | ((ULONG64)D[2] << 40) | ((ULONG64)D[3] << 32) |
                       ((ULONG64)D[6] << 24) | ((ULONG64)D[7] << 16) | ((ULONG64)D[8] << 8) | D[10]);
        }
    } else {
        Srb->ScsiStatus = Rsp->Status;
        Srb->SrbStatus  = SRB_STATUS_ERROR;
        SenseLength = ((ULONG)Rsp->SenseDataLength[0] << 8) | Rsp->SenseDataLength[1];
        if ((Rsp->Status == SCSISTAT_CHECK_CONDITION) && (SenseLength != 0) && (Srb->SenseInfoBuffer != NULL) &&
            (Srb->SenseInfoBufferLength != 0)) {
            if (SenseLength > sizeof (Rsp->SenseData)) {
                SenseLength = sizeof (Rsp->SenseData);
            }

            if (SenseLength > Srb->SenseInfoBufferLength) {
                SenseLength = Srb->SenseInfoBufferLength;
            }

            StorPortCopyMemory (Srb->SenseInfoBuffer, Rsp->SenseData, SenseLength);
            Srb->SenseInfoBufferLength = (UCHAR)SenseLength;
            Srb->SrbStatus |= SRB_STATUS_AUTOSENSE_VALID;
        }
    }

    StorPortNotification (RequestComplete, Ext, Srb);
}

//
// Slots whose doorbell bit the host cleared have completed (caller holds the interrupt lock or is the ISR)
//
static
ULONG
W64uCollect (
    _In_ PW64U_EXTENSION Ext
    )
{
    ULONG  Done = Ext->Issued & ~W64uRead (Ext, UFS_UTRLDBR);   // not Busy: a slot being filled has no doorbell yet
    ULONG  Slot;                                                 // (boot r13: such slots completed empty, OCS 0 / F)

    if (Done != 0) {
        Ext->Issued &= ~Done;
        W64uWrite (Ext, UFS_UTRLCNR, Done);
        for (Slot = 0; Slot < W64U_SLOTS; Slot++) {
            if (Done & (1u << Slot)) {
                W64uComplete (Ext, Slot);
            }
        }
    }

    return Done;
}

static
VOID
W64uTimer (
    _In_ PVOID DeviceExtension
    )
{
    PW64U_EXTENSION   Ext = (PW64U_EXTENSION)DeviceExtension;
    STOR_LOCK_HANDLE  Lock;
    ULONG             Done;
    BOOLEAN           Again;

    StorPortAcquireSpinLock (Ext, InterruptLock, NULL, &Lock);
    Done = W64uCollect (Ext);
    if (Done != 0) {
        Ext->Rescued++;
        TRACE_FEW ("URES", Done, ((ULONG64)Ext->Rescued << 32) | W64uRead (Ext, UFS_IS));
    }

    Again = (Ext->Busy != 0) && Ext->Running;
    Ext->TimerArmed = Again;
    StorPortReleaseSpinLock (Ext, &Lock);
    if (Again) {
        StorPortNotification (RequestTimerCall, Ext, W64uTimer, W64U_POLL_US);
    }
}

static
BOOLEAN
W64uExecuteScsi (
    _In_ PW64U_EXTENSION Ext,
    _In_ PSCSI_REQUEST_BLOCK Srb
    )
{
    PSTOR_SCATTER_GATHER_LIST  Sgl = NULL;
    PUPIU_COMMAND              Cmd;
    PPRDT_ENTRY                Prdt;
    PUTRD                      Utrd;
    ULONG                      Slot;
    ULONG                      Entries = 0;
    ULONG                      Index;
    ULONG                      Direction = UTRD_DD_NONE;
    UCHAR                      Flags = 0;
    BOOLEAN                    Bounce = FALSE;
    STOR_LOCK_HANDLE           Lock;

    if ((Srb->PathId != 0) || (Srb->TargetId != 0) || (Srb->Lun >= W64U_LUNS)) {
        Srb->SrbStatus = SRB_STATUS_NO_DEVICE;
        StorPortNotification (RequestComplete, Ext, Srb);
        return TRUE;
    }

    if ((Srb->CdbLength > 16) || (Srb->DataTransferLength > W64U_MAX_TRANSFER)) {
        Srb->SrbStatus = SRB_STATUS_INVALID_REQUEST;
        StorPortNotification (RequestComplete, Ext, Srb);
        return TRUE;
    }

    StorPortAcquireSpinLock (Ext, InterruptLock, NULL, &Lock);
    for (Slot = 0; Slot < W64U_SLOTS; Slot++) {
        if ((Ext->Busy & (1u << Slot)) == 0) {
            break;
        }
    }

    if (!Ext->Running || (Slot == W64U_SLOTS)) {
        StorPortReleaseSpinLock (Ext, &Lock);
        if (Slot == W64U_SLOTS) {
            TRACE_FEW ("UBSY", Ext->Busy, Ext->Issued);
            StorPortBusy (Ext, 1);                  // hold the queue until one request completes
        }
        Srb->SrbStatus = SRB_STATUS_BUSY;
        StorPortNotification (RequestComplete, Ext, Srb);
        return TRUE;
    }

    Ext->Busy |= 1u << Slot;
    Ext->Srb[Slot] = Srb;
    StorPortReleaseSpinLock (Ext, &Lock);

    // the command UPIU
    RtlZeroMemory (Ext->Ucd[Slot], UCD_PRDT_OFFSET);
    if (Srb->DataTransferLength != 0) {
        if (Srb->SrbFlags & SRB_FLAGS_DATA_IN) {
            Direction = UTRD_DD_READ;
            Flags     = UPIU_FLAG_READ;
        } else if (Srb->SrbFlags & SRB_FLAGS_DATA_OUT) {
            Direction = UTRD_DD_WRITE;
            Flags     = UPIU_FLAG_WRITE;
        }
    }

    Cmd = (PUPIU_COMMAND)(Ext->Ucd[Slot] + UCD_CMD_OFFSET);
    Cmd->TransactionType = UPIU_TYPE_COMMAND;
    Cmd->Flags           = Flags;
    Cmd->Lun             = Srb->Lun;
    Cmd->TaskTag         = (UCHAR)Slot;
    W64uPutBe32 (Cmd->ExpectedDataTransferLength, (Direction == UTRD_DD_NONE) ? 0 : Srb->DataTransferLength);
    StorPortCopyMemory (Cmd->Cdb, Srb->Cdb, Srb->CdbLength);
    {
        // diagnostics: device-level flushes (SYNCHRONIZE CACHE 10/16) and FUA writes (WRITE 10/12/16, CDB byte 1 bit 3)
        static LONG  Syncs, Fuas;
        LONG         N = 0;

        if ((Srb->Cdb[0] == SCSIOP_SYNCHRONIZE_CACHE) || (Srb->Cdb[0] == SCSIOP_SYNCHRONIZE_CACHE16)) {
            N = InterlockedIncrement (&Syncs);
        } else if (((Srb->Cdb[0] == SCSIOP_WRITE) || (Srb->Cdb[0] == SCSIOP_WRITE12) || (Srb->Cdb[0] == SCSIOP_WRITE16)) &&
                   (Srb->Cdb[1] & 0x08)) {
            N = InterlockedIncrement (&Fuas);
        }

        if ((N != 0) && ((N & (N - 1)) == 0)) {
            TRACE ("UFLU", ((ULONG64)Syncs << 32) | (ULONG)Fuas, ((ULONG64)Srb->Cdb[0] << 8) | Srb->Lun);
        }
    }

    // the PRDT: each scatter/gather element cut at 4 KiB boundaries; a table the host would mishandle (a piece not
    // starting on a 4 KiB boundary, or a short piece before the last) is replaced by the slot's bounce buffer
    if (Direction != UTRD_DD_NONE) {
        Sgl  = StorPortGetScatterGatherList (Ext, Srb);
        Prdt = (PPRDT_ENTRY)(Ext->Ucd[Slot] + UCD_PRDT_OFFSET);
        for (Index = 0; (Sgl != NULL) && (Index < Sgl->NumberOfElements); Index++) {
            if ((Sgl->List[Index].PhysicalAddress.LowPart & (PRDT_ENTRY_MAX_BYTES - 1)) ||
                ((Sgl->List[Index].Length & (PRDT_ENTRY_MAX_BYTES - 1)) && (Index != Sgl->NumberOfElements - 1))) {
                Bounce = TRUE;
            }
        }

        if (Bounce && (Srb->DataBuffer != NULL)) {
            ULONG  Off;

            if (Direction == UTRD_DD_WRITE) {
                RtlCopyMemory (Ext->Bounce[Slot], Srb->DataBuffer, Srb->DataTransferLength);
            }

            for (Off = 0; Off < Srb->DataTransferLength; Off += PRDT_ENTRY_MAX_BYTES) {
                ULONG64  Address = (ULONG64)Ext->BouncePa[Slot].QuadPart + Off;
                ULONG    Piece   = Srb->DataTransferLength - Off;

                if (Piece > PRDT_ENTRY_MAX_BYTES) {
                    Piece = PRDT_ENTRY_MAX_BYTES;
                }

                Prdt[Entries].Dba      = (ULONG)Address;
                Prdt[Entries].DbaU     = (ULONG)(Address >> 32);
                Prdt[Entries].Reserved = 0;
                Prdt[Entries].Dbc      = Piece - 1;
                Entries++;
            }

            Ext->BounceCount++;
            TRACE_FEW ("UBNC", ((ULONG64)Srb->Cdb[0] << 32) | Srb->DataTransferLength,
                       Sgl->List[0].PhysicalAddress.QuadPart);
        } else if (Bounce) {
            Sgl = NULL;                             // no system address of the buffer: fail the request
        }

        for (Index = 0; !Bounce && (Sgl != NULL) && (Index < Sgl->NumberOfElements); Index++) {
            ULONG64  Address = (ULONG64)Sgl->List[Index].PhysicalAddress.QuadPart;
            ULONG    Left    = Sgl->List[Index].Length;

            while (Left != 0) {
                // at most 4 KiB, and never across a 4 KiB boundary
                ULONG  Piece = PRDT_ENTRY_MAX_BYTES - (ULONG)(Address & (PRDT_ENTRY_MAX_BYTES - 1));

                if (Piece > Left) {
                    Piece = Left;
                }

                if (Entries == W64U_PRDT_MAX) {
                    Sgl = NULL;
                    break;
                }

                Prdt[Entries].Dba      = (ULONG)Address;
                Prdt[Entries].DbaU     = (ULONG)(Address >> 32);
                Prdt[Entries].Reserved = 0;
                Prdt[Entries].Dbc      = Piece - 1;
                Entries++;
                Address += Piece;
                Left    -= Piece;
            }
        }

        if (Sgl == NULL) {
            StorPortAcquireSpinLock (Ext, InterruptLock, NULL, &Lock);
            Ext->Busy &= ~(1u << Slot);
            Ext->Srb[Slot] = NULL;
            StorPortReleaseSpinLock (Ext, &Lock);
            Srb->SrbStatus = SRB_STATUS_INVALID_REQUEST;
            StorPortNotification (RequestComplete, Ext, Srb);
            return TRUE;
        }
    }

    // the transfer request descriptor
    Utrd = &Ext->Utrl[Slot];
    Utrd->Dw0        = UTRD_CT_UFS | Direction | UTRD_INTERRUPT;
    Utrd->Dunl       = 0;
    Utrd->Ocs        = OCS_INVALID;
    Utrd->Dunu       = 0;
    Utrd->UcdBa      = Ext->UcdPa[Slot].LowPart;
    Utrd->UcdBaU     = (ULONG)Ext->UcdPa[Slot].HighPart;
    Utrd->RespLength = (USHORT)((UCD_PRDT_OFFSET - UCD_RSP_OFFSET) / 4);   // 512 bytes, as Linux: less fails (OCS 4)
    Utrd->RespOffset = (USHORT)(UCD_RSP_OFFSET / 4);
    Utrd->PrdtLength = (USHORT)Entries;
    Utrd->PrdtOffset = (USHORT)(UCD_PRDT_OFFSET / 4);

    // the slot carries a SCSI command (Samsung's nexus type), then the doorbell
    StorPortAcquireSpinLock (Ext, InterruptLock, NULL, &Lock);
    if (Bounce) {
        Ext->Bounced |= 1u << Slot;
    }

    W64uWrite (Ext, VS_UTRL_NEXUS_TYPE, W64uRead (Ext, VS_UTRL_NEXUS_TYPE) | (1u << Slot));
    W64uBarrier ();
    Ext->Issued |= 1u << Slot;
    W64uWrite (Ext, UFS_UTRLDBR, 1u << Slot);
    if (!Ext->TimerArmed) {
        Ext->TimerArmed = TRUE;
        StorPortReleaseSpinLock (Ext, &Lock);
        StorPortNotification (RequestTimerCall, Ext, W64uTimer, W64U_POLL_US);
    } else {
        StorPortReleaseSpinLock (Ext, &Lock);
    }

    return TRUE;
}

//
// Recovery (caller holds the interrupt lock; error paths only, so busy-waiting is acceptable)
//

// a task management function on slot 0 of the task list, synchronously; TRUE when the device did it
static
BOOLEAN
W64uTaskManagement (
    _In_ PW64U_EXTENSION Ext,
    _In_ UCHAR Function,
    _In_ UCHAR Lun,
    _In_ UCHAR Tag
    )
{
    PUTMRD  Tm = &Ext->Utmrl[0];
    ULONG   Waited;
    ULONG   Nexus;
    ULONG   Service;
    BOOLEAN Ok;

    if (!Ext->TmReady) {
        return FALSE;
    }

    RtlZeroMemory (Tm, sizeof (*Tm));
    Tm->Dw0                     = UTRD_INTERRUPT;
    Tm->Ocs                     = OCS_INVALID;
    Tm->Request.TransactionType = UPIU_TYPE_TM_REQUEST;
    Tm->Request.Lun             = Lun;
    Tm->Request.TaskTag         = 0x80;              // above every transfer slot's tag
    Tm->Request.Function        = Function;
    W64uPutBe32 (Tm->Request.Param1, Lun);
    W64uPutBe32 (Tm->Request.Param2, Tag);

    // Samsung: a TM slot that names one task (ABORT/QUERY TASK) is marked, LU-wide functions are not (Linux
    // ufs-exynos exynos_ufs_specify_nexus_t_tm_req)
    Nexus = W64uRead (Ext, VS_UTMRL_NEXUS_TYPE);
    W64uWrite (Ext, VS_UTMRL_NEXUS_TYPE, (Function == TM_ABORT_TASK) ? (Nexus | 1u) : (Nexus & ~1u));
    W64uBarrier ();
    W64uWrite (Ext, UFS_UTMRLDBR, 1u);
    for (Waited = 0; (W64uRead (Ext, UFS_UTMRLDBR) & 1u) && (Waited < W64U_CLEAR_WAIT_US); Waited += 100) {
        StorPortStallExecution (100);
    }

    if (W64uRead (Ext, UFS_UTMRLDBR) & 1u) {
        W64uWrite (Ext, UFS_UTMRLCLR, ~1u);          // a 0 bit clears that slot
        TRACE_FEW ("UTMT", ((ULONG64)Function << 8) | Lun, Tag);
        return FALSE;
    }

    W64uWrite (Ext, UFS_IS, IS_UTMRCS);
    Service = W64uGetBe32 (Tm->Response.Param1);
    Ok = ((Tm->Ocs & 0xFF) == OCS_SUCCESS) && (Tm->Response.Response == 0) &&
         ((Service == TM_SERVICE_COMPLETE) || (Service == TM_SERVICE_SUCCEEDED));
    TRACE_FEW ("UTMR", ((ULONG64)Function << 40) | ((ULONG64)Lun << 32) | Tag,
               ((ULONG64)(Tm->Ocs & 0xFF) << 40) | ((ULONG64)Tm->Response.Response << 32) | Service);
    return Ok;
}

// clear the given slots on the host and wait until their doorbell bits drop; returns the slots still set
static
ULONG
W64uClearSlots (
    _In_ PW64U_EXTENSION Ext,
    _In_ ULONG Slots
    )
{
    ULONG  Waited;

    if (Slots == 0) {
        return 0;
    }

    W64uWrite (Ext, UFS_UTRLCLR, ~Slots);           // a 0 bit clears that slot
    for (Waited = 0; (W64uRead (Ext, UFS_UTRLDBR) & Slots) && (Waited < W64U_CLEAR_WAIT_US); Waited += 100) {
        StorPortStallExecution (100);
    }

    return W64uRead (Ext, UFS_UTRLDBR) & Slots;
}

// end the requests of these slots with Status (they are cleared on the host already)
static
VOID
W64uFailSlots (
    _In_ PW64U_EXTENSION Ext,
    _In_ ULONG Slots,
    _In_ UCHAR Status
    )
{
    ULONG  Slot;

    for (Slot = 0; Slot < W64U_SLOTS; Slot++) {
        PSCSI_REQUEST_BLOCK  Srb = Ext->Srb[Slot];

        if ((Slots & (1u << Slot)) == 0) {
            continue;
        }

        Ext->Srb[Slot] = NULL;
        Ext->Busy    &= ~(1u << Slot);
        Ext->Issued  &= ~(1u << Slot);
        Ext->Bounced &= ~(1u << Slot);
        if (Srb != NULL) {
            Srb->SrbStatus = Status;
            StorPortNotification (RequestComplete, Ext, Srb);
        }
    }
}

// the slots holding requests for one LUN (Lun == 0xFF: all)
static
ULONG
W64uLunSlots (
    _In_ PW64U_EXTENSION Ext,
    _In_ UCHAR Lun
    )
{
    ULONG  Slot, Slots = 0;

    for (Slot = 0; Slot < W64U_SLOTS; Slot++) {
        if ((Ext->Srb[Slot] != NULL) && ((Lun == 0xFF) || (Ext->Srb[Slot]->Lun == Lun))) {
            Slots |= 1u << Slot;
        }
    }

    return Slots;
}

// reset LUN (0xFF: every LUN with requests) on the device, then clear and fail its requests on the host
static
VOID
W64uResetLuns (
    _In_ PW64U_EXTENSION Ext,
    _In_ UCHAR Lun,
    _In_ UCHAR Status
    )
{
    ULONG  Slots;
    ULONG  Left;
    UCHAR  L;

    W64uCollect (Ext);                              // what has finished completes normally
    Slots = W64uLunSlots (Ext, Lun);
    for (L = 0; L < W64U_LUNS; L++) {
        if (((Lun == 0xFF) && (W64uLunSlots (Ext, L) != 0)) || (Lun == L)) {
            W64uTaskManagement (Ext, TM_LOGICAL_UNIT_RESET, L, 0);   // the device drops the LU's task set
        }
    }

    Left = W64uClearSlots (Ext, Slots & Ext->Issued);
    TRACE_FEW ("URST", ((ULONG64)Lun << 32) | Slots, Left);
    W64uFailSlots (Ext, Slots, Status);
    Ext->Busy   |= Left;                            // a doorbell that would not clear: the slot stays out of use
    Ext->Issued |= Left;                            // until the host does finish it (W64uComplete, no request)
}

//
// Storport callbacks
//
static
ULONG
W64uFindAdapter (
    _In_ PVOID DeviceExtension,
    _In_ PVOID HwContext,
    _In_ PVOID BusInformation,
    _In_ PCHAR ArgumentString,
    _Inout_ PPORT_CONFIGURATION_INFORMATION ConfigInfo,
    _In_ PBOOLEAN Reserved3
    )
{
    PW64U_EXTENSION  Ext = (PW64U_EXTENSION)DeviceExtension;
    PACCESS_RANGE    Range = &(*ConfigInfo->AccessRanges)[0];
    PUCHAR           Uncached;
    PHYSICAL_ADDRESS Pa;
    ULONG            Length;
    ULONG            Slot;

    UNREFERENCED_PARAMETER (HwContext);
    UNREFERENCED_PARAMETER (BusInformation);
    UNREFERENCED_PARAMETER (ArgumentString);
    UNREFERENCED_PARAMETER (Reserved3);

    TRACE ("UFND", ConfigInfo->NumberOfAccessRanges, ((ULONG64)Range->RangeStart.LowPart << 32) | Range->RangeLength);
    if ((ConfigInfo->NumberOfAccessRanges < 1) || (Range->RangeLength < 0x2000)) {
        return SP_RETURN_NOT_FOUND;                 // the vendor HCI block (+0x1100) must be in the range too
    }

    Ext->Hci = (PUCHAR)StorPortGetDeviceBase (Ext, ConfigInfo->AdapterInterfaceType, ConfigInfo->SystemIoBusNumber,
                                              Range->RangeStart, Range->RangeLength, FALSE);
    if (Ext->Hci == NULL) {
        TRACE ("UNOM", 0, 0);
        return SP_RETURN_ERROR;
    }

    Ext->Cap = W64uRead (Ext, UFS_CAP);

    ConfigInfo->MaximumTransferLength       = W64U_MAX_TRANSFER;
    ConfigInfo->NumberOfPhysicalBreaks      = W64U_MAX_TRANSFER / PAGE_SIZE;
    ConfigInfo->AlignmentMask               = 0x3;
    ConfigInfo->ScatterGather               = TRUE;
    ConfigInfo->Master                      = TRUE;
    ConfigInfo->CachesData                  = FALSE;
    ConfigInfo->NumberOfBuses               = 1;
    ConfigInfo->MaximumNumberOfTargets      = 1;
    ConfigInfo->MaximumNumberOfLogicalUnits = W64U_LUNS;
    ConfigInfo->InitiatorBusId[0]           = 1;
    ConfigInfo->SynchronizationModel        = StorSynchronizeFullDuplex;
    ConfigInfo->MaxNumberOfIO               = W64U_SLOTS;          // Storport queues the rest itself
    ConfigInfo->MaxIOsPerLun                = W64U_SLOTS;
    ConfigInfo->InitialLunQueueDepth        = W64U_SLOTS;
    ConfigInfo->MapBuffers                  = STOR_MAP_ALL_BUFFERS_INCLUDING_READ_WRITE;   // for bounce copies
    ConfigInfo->Dma64BitAddresses           = (Ext->Cap & CAP_64AS) ? SCSI_DMA64_MINIPORT_SUPPORTED : 0;

    // the request list and one command descriptor per slot, in uncached memory
    Uncached = (PUCHAR)StorPortGetUncachedExtension (Ext, ConfigInfo, UNCACHED_SIZE);
    if (Uncached == NULL) {
        TRACE ("UNOU", 0, 0);
        return SP_RETURN_ERROR;
    }

    RtlZeroMemory (Uncached, UNCACHED_SIZE);
    for (Slot = 0; Slot < W64U_SLOTS; Slot++) {
        Ext->Bounce[Slot]   = Uncached + Slot * W64U_MAX_TRANSFER;
        Ext->BouncePa[Slot] = StorPortGetPhysicalAddress (Ext, NULL, Ext->Bounce[Slot], &Length);
    }

    Uncached   += W64U_SLOTS * W64U_MAX_TRANSFER;
    Ext->Utrl   = (PUTRD)Uncached;
    Ext->UtrlPa = StorPortGetPhysicalAddress (Ext, NULL, Uncached, &Length);
    Ext->Utmrl   = (PUTMRD)(Uncached + UTRL_SIZE);
    Ext->UtmrlPa = StorPortGetPhysicalAddress (Ext, NULL, Ext->Utmrl, &Length);
    for (Slot = 0; Slot < W64U_SLOTS; Slot++) {
        Ext->Ucd[Slot]   = Uncached + UTRL_SIZE + UTMRL_SIZE + Slot * UCD_SIZE;
        Pa               = StorPortGetPhysicalAddress (Ext, NULL, Ext->Ucd[Slot], &Length);
        Ext->UcdPa[Slot] = Pa;
    }

    return SP_RETURN_FOUND;
}

static
BOOLEAN
W64uInitialize (
    _In_ PVOID DeviceExtension
    )
{
    return W64uStartController ((PW64U_EXTENSION)DeviceExtension);
}

static
BOOLEAN
W64uStartIo (
    _In_ PVOID DeviceExtension,
    _In_ PSCSI_REQUEST_BLOCK Srb
    )
{
    PW64U_EXTENSION  Ext = (PW64U_EXTENSION)DeviceExtension;

    switch (Srb->Function) {
    case SRB_FUNCTION_EXECUTE_SCSI:
        return W64uExecuteScsi (Ext, Srb);

    case SRB_FUNCTION_RESET_BUS:
    case SRB_FUNCTION_RESET_DEVICE:
    case SRB_FUNCTION_RESET_LOGICAL_UNIT: {
        STOR_LOCK_HANDLE  Lock;

        StorPortAcquireSpinLock (Ext, InterruptLock, NULL, &Lock);
        W64uResetLuns (Ext, (Srb->Function == SRB_FUNCTION_RESET_LOGICAL_UNIT) ? Srb->Lun : 0xFF, SRB_STATUS_BUS_RESET);
        StorPortReleaseSpinLock (Ext, &Lock);
        Srb->SrbStatus = SRB_STATUS_SUCCESS;
        break;
    }

    case SRB_FUNCTION_ABORT_COMMAND: {
        STOR_LOCK_HANDLE     Lock;
        PSCSI_REQUEST_BLOCK  Victim = Srb->NextSrb;
        ULONG                Slot;

        Srb->SrbStatus = SRB_STATUS_ABORT_FAILED;
        StorPortAcquireSpinLock (Ext, InterruptLock, NULL, &Lock);
        W64uCollect (Ext);
        for (Slot = 0; Slot < W64U_SLOTS; Slot++) {
            if ((Victim != NULL) && (Ext->Srb[Slot] == Victim)) {
                if (W64uTaskManagement (Ext, TM_ABORT_TASK, Victim->Lun, (UCHAR)Slot) &&
                    (W64uClearSlots (Ext, (1u << Slot) & Ext->Issued) == 0)) {
                    W64uFailSlots (Ext, 1u << Slot, SRB_STATUS_ABORTED);
                    Srb->SrbStatus = SRB_STATUS_SUCCESS;
                }
                break;
            }
        }
        StorPortReleaseSpinLock (Ext, &Lock);
        break;
    }

    case SRB_FUNCTION_FLUSH:                         // the adapter caches nothing (CachesData FALSE)
    case SRB_FUNCTION_SHUTDOWN:                      // disk.sys sends SYNCHRONIZE CACHE to the LUs itself
        Srb->SrbStatus = SRB_STATUS_SUCCESS;
        break;

    default:
        Srb->SrbStatus = SRB_STATUS_INVALID_REQUEST;
        break;
    }

    StorPortNotification (RequestComplete, Ext, Srb);
    return TRUE;
}

static
BOOLEAN
W64uInterrupt (
    _In_ PVOID DeviceExtension
    )
{
    PW64U_EXTENSION  Ext = (PW64U_EXTENSION)DeviceExtension;
    ULONG            Is  = W64uRead (Ext, UFS_IS);

    if (Is == 0) {
        return FALSE;
    }

    W64uWrite (Ext, UFS_IS, Is);
    if (Is & (IS_DFES | IS_HCFES | IS_SBFES | IS_UTPES)) {
        Ext->Fatal++;                               // the requests time out; Storport then resets (W64uResetBus)
        TRACE_FEW ("UFAT", Is, Ext->Fatal);
    }

    if (Is & IS_ERRORS) {
        TRACE_FEW ("UERR", Is, W64uRead (Ext, UFS_UECPA));
        StorPortDebugPrint (0, "Woa64Ufs: error interrupt (IS %x, UECPA %x, UECDL %x, UECN %x, UECT %x)\n", Is,
                            W64uRead (Ext, UFS_UECPA), W64uRead (Ext, UFS_UECDL), W64uRead (Ext, UFS_UECN),
                            W64uRead (Ext, UFS_UECT));
    }

    W64uCollect (Ext);
    return TRUE;
}

static
BOOLEAN
W64uResetBus (
    _In_ PVOID DeviceExtension,
    _In_ ULONG PathId
    )
{
    PW64U_EXTENSION   Ext = (PW64U_EXTENSION)DeviceExtension;
    STOR_LOCK_HANDLE  Lock;

    // Storport's request timeout: reset the LUs that have requests on the device, so nothing they still hold can
    // finish after Windows retried it, clear their slots on the host and wait for that, then fail them for a retry
    StorPortAcquireSpinLock (Ext, InterruptLock, NULL, &Lock);
    W64uResetLuns (Ext, 0xFF, SRB_STATUS_BUS_RESET);
    StorPortReleaseSpinLock (Ext, &Lock);
    StorPortCompleteRequest (Ext, (UCHAR)PathId, SP_UNTAGGED, SP_UNTAGGED, SRB_STATUS_BUS_RESET);
    return TRUE;
}

static
SCSI_ADAPTER_CONTROL_STATUS
W64uAdapterControl (
    _In_ PVOID DeviceExtension,
    _In_ SCSI_ADAPTER_CONTROL_TYPE ControlType,
    _In_ PVOID Parameters
    )
{
    PW64U_EXTENSION                  Ext = (PW64U_EXTENSION)DeviceExtension;
    PSCSI_SUPPORTED_CONTROL_TYPE_LIST List;

    switch (ControlType) {
    case ScsiQuerySupportedControlTypes:
        List = (PSCSI_SUPPORTED_CONTROL_TYPE_LIST)Parameters;
        if (List->MaxControlType > ScsiQuerySupportedControlTypes) {
            List->SupportedTypeList[ScsiQuerySupportedControlTypes] = TRUE;
        }

        if (List->MaxControlType > ScsiStopAdapter) {
            List->SupportedTypeList[ScsiStopAdapter] = TRUE;
        }

        if (List->MaxControlType > ScsiRestartAdapter) {
            List->SupportedTypeList[ScsiRestartAdapter] = TRUE;
        }

        return ScsiAdapterControlSuccess;

    case ScsiStopAdapter:
        W64uWrite (Ext, UFS_IE, 0);
        Ext->Running = FALSE;
        return ScsiAdapterControlSuccess;

    case ScsiRestartAdapter:
        return W64uStartController (Ext) ? ScsiAdapterControlSuccess : ScsiAdapterControlUnsuccessful;

    default:
        return ScsiAdapterControlUnsuccessful;
    }
}

static
BOOLEAN
W64uReadMonitorTrace (
    _In_ PUNICODE_STRING RegistryPath
    )
{
    OBJECT_ATTRIBUTES               Oa;
    UNICODE_STRING                  Name;
    HANDLE                          Service, Params;
    UCHAR                           Buffer[sizeof (KEY_VALUE_PARTIAL_INFORMATION) + sizeof (ULONG)];
    PKEY_VALUE_PARTIAL_INFORMATION  Info = (PKEY_VALUE_PARTIAL_INFORMATION)Buffer;
    ULONG                           Length, Value = 0;

    InitializeObjectAttributes (&Oa, RegistryPath, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (NT_SUCCESS (ZwOpenKey (&Service, KEY_READ, &Oa))) {
        RtlInitUnicodeString (&Name, L"Parameters");
        InitializeObjectAttributes (&Oa, &Name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, Service, NULL);
        if (NT_SUCCESS (ZwOpenKey (&Params, KEY_READ, &Oa))) {
            RtlInitUnicodeString (&Name, L"MonitorTrace");
            if (NT_SUCCESS (ZwQueryValueKey (Params, &Name, KeyValuePartialInformation, Info, sizeof (Buffer), &Length)) &&
                (Info->Type == REG_DWORD) && (Info->DataLength == sizeof (ULONG))) {
                Value = *(PULONG)Info->Data;
            }

            ZwClose (Params);
        }

        ZwClose (Service);
    }

    return Value == 1;
}

ULONG
DriverEntry (
    _In_ PVOID DriverObject,
    _In_ PVOID RegistryPath
    )
{
    HW_INITIALIZATION_DATA  Init;

    //
    // The copy of this driver the crash dump stack loads is entered at high IRQL with no driver object: no registry there.
    //
    if (DriverObject != NULL) {
        gTrace = W64uReadMonitorTrace ((PUNICODE_STRING)RegistryPath);
    }

    TRACE ("UENT", 0, 0);
    RtlZeroMemory (&Init, sizeof (Init));
    Init.HwInitializationDataSize = sizeof (HW_INITIALIZATION_DATA);
    Init.AdapterInterfaceType     = ACPIBus;               // an ACPI device (DSDT UFS0), as storufs registers
#pragma warning(suppress: 4152)            // the field is a PVOID (physical or virtual miniport)
    Init.HwFindAdapter            = W64uFindAdapter;
    Init.HwInitialize             = W64uInitialize;
    Init.HwStartIo                = W64uStartIo;
    Init.HwInterrupt              = W64uInterrupt;
    Init.HwResetBus               = W64uResetBus;
    Init.HwAdapterControl         = W64uAdapterControl;
    Init.DeviceExtensionSize      = sizeof (W64U_EXTENSION);
    Init.NumberOfAccessRanges     = 1;
    Init.MapBuffers               = STOR_MAP_ALL_BUFFERS_INCLUDING_READ_WRITE;
    Init.NeedPhysicalAddresses    = TRUE;
    Init.TaggedQueuing            = TRUE;
    Init.AutoRequestSense         = TRUE;
    Init.MultipleRequestPerLu     = TRUE;

    {
        ULONG  Status = StorPortInitialize (DriverObject, RegistryPath, &Init, NULL);

        TRACE ("UINI", Status, 0);
        return Status;
    }
}

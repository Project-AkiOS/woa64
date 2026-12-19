/*
 * Woa64Thermal: the Pixel 8a's (akita) SoC temperatures, watched, and an orderly power-off for a phone getting too hot.
 *
 * Windows has nothing else that would: no thermal zone, no throttling (the processors run at the clocks Google's
 * bootloader left, 1328/1065/1164 MHz, until the DVFS part below scales them). A port of AkIOS' hakios.akita_thermal.c, which works on
 * this phone:
 *
 *   - the sensors: zuma's TMU blocks (BIG 0, MID 1, LITTLE 2, G3D 3, ISP 4, TPU 5, AUR 6), read by ACPM, Google's power
 *     firmware on the APM core, and asked over its IPC: channel 9, a request's word 1 = 0x02 | id << 16 (read the
 *     temperature); the answer's word 1 = type, result (0: good), id, whole degrees in the top byte. Nothing is
 *     written to the firmware: no threshold set, nothing throttled.
 *   - every 2 s all seven are read; the hottest, each sensor's last value and the counts are kept in the diagnostics
 *     block, and the monitor gets a trace when the hottest first crosses a multiple of 5 from 60 C upwards.
 *   - the stop: the hottest at or above 100 C three readings in a row (Google slows the big cores at 90 and calls 115
 *     "hot") -> Windows is shut down and powered off the orderly way (NtShutdownSystem(ShutdownPowerOff): services,
 *     hives and volumes flushed), as Woa64Wdt restarts it.
 *
 * ACPM's IPC (hakios.akita_acpm.c, as Woa64Touch has it): a request of four words into the channel's queue in the APM's
 * SRAM (0x15700000), the mailbox's doorbell (0x15110000, INTGR1), the answer of the same sequence number polled for in
 * the other queue. Woa64Touch owns those two ranges as ACPI resources (it switches the touch chip's supplies through
 * ACPM's PMIC channel, 2); this driver maps them by their fixed addresses instead of claiming them a second time, and
 * uses the TMU channel, 9, and the PMIC channel, 2, which Woa64Touch uses too: requests on channel 2 are serialized
 * between the two drivers by a named event (PmicLock).
 *   - the board: the sub-PMIC's eight thermistors and Android's skin estimate from them (LookBoard), every 2 s; the
 *     stops (three readings in a row, as AkIOS): the skin at or above 55 C (Android shuts down at its severity 6, 55 C),
 *     soc_therm at or above 58 C (its critical trip in the device tree). The first board reading and each new skin
 *     band (5 C from 40) are traced: TBRD (thermistors in whole degrees, one byte each), TSKN.
 *   - the CPU clocks: a governor on ACPM channel 0 (DVFS, see below), capped when the SoC is hot and by Android's skin
 *     controllers (Woa64ThermalCtl.h: the phone's thermal HAL policy on VIRTUAL-SKIN, from 37 C of skin).
 *   - the charge current: Android's CHARGE controller on VIRTUAL-SKIN-CHARGE (the larger of 0.209 modem + 0.368 rffe +
 *     0.261 soc + 0.146 charger + 300 and 0.606 quiet + 0.429 rffe + 10, millidegrees): its limit (less current from
 *     34 C, charging stopped from 47 C) goes to Woa64Battery every 2 s on the callback object \Callback\Woa64Charge,
 *     which applies the stricter of it and the battery's own (JEITA) limits. No message for 30 s: Woa64Battery goes on
 *     with its own limits alone.
 *   - at a stop: charging off and every cluster at its lowest clock at once, then the orderly power-off; should that not
 *     have finished 60 s later, PSCI SYSTEM_OFF (the EL2 monitor drops PS_HOLD).
 *   - Parameters\TestShiftC (testing only, 0-30): added to the skin and the charge skin, to see the controllers and the
 *     stops work on a cool phone. Not set in production.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <ntddk.h>
#include <wdf.h>
#include "Woa64ThermalCtl.h"

#define ACPM_MBOX_PHYS      0x15110000ULL
#define ACPM_MBOX_SIZE      0x1000
#define ACPM_SRAM_PHYS      0x15700000ULL
#define ACPM_SRAM_SIZE      0x58000
#define ACPM_INITDATA       0xa000
#define MBOX_INTGR1         0x40
#define SHMEM_CHANS         0x08
#define SHMEM_NUM_CHANS     0x18
#define CHAN_RX_REAR        0x10
#define CHAN_RX_FRONT       0x14
#define CHAN_RX_BASE        0x18
#define CHAN_TX_REAR        0x28
#define CHAN_TX_FRONT       0x2c
#define CHAN_TX_BASE        0x30
#define CHAN_QLEN           0x34
#define CHAN_MLEN           0x38
#define CHAN_SIZE           0x48
#define SEQNUM_SHIFT        16
#define SEQNUM_MASK         (0x3fu << SEQNUM_SHIFT)
#define ACPM_POLL_US        100000

#define TMU_CHANNEL         9
#define TMU_READ_TEMP       0x02
#define NSENSORS            7
#define POLL_MS             2000
#define STOP_C              100
#define STOP_READS          3
#define PMIC_CHANNEL        2
#define SUBPMIC_BUS         1
#define METER_TYPE          0x0a
#define METER_CTRL3         0x0a
#define METER_CTRL5         0x0c
#define METER_NTC0          0xd4
#define NNTC                8
#define SKIN_STOP_MC        55000
#define SOC_THERM_STOP_MC   58000
#define DVFS_CHANNEL        0
#define DVFS_PERIOD_MS      100
#define NCLUSTERS           3
#define MAXCPUS             16
#define POWEROFF_FALLBACK_S 60
#define WOA64_CHARGE_MSG    0x47524843UL    /* "CHRG": Argument2 = limit mA (bits 0-15; 0xffff off) | charge skin mC << 32 */
#define WOA64_STOP_MSG      0x504f5453UL    /* "STOP": from Woa64Battery (its battery at 68 C); Argument2 its temperature */
#define RTC_TYPE            2               /* the main PMIC's RTC block (bus 0) */
#define RTC_SMPL            0x02            /* bit 0 SMPL_EN */
#define RTC_WTSR            0x03            /* bit 0 WTSR_EN, bit 4 COLDRST_EN */

/*
 * Bring-up tracing: with Parameters\MonitorTrace = 1 steps are reported to the EL2 monitor (HVC #0x415A). Never set
 * it without that monitor: HVC is undefined at EL1 when nothing runs at EL2. gTraceLeft caps this driver's share of the
 * monitor's per-boot trace budget.
 */
extern void Woa64ThermalHvcTrace(ULONG Tag, ULONG64 A, ULONG64 B);
extern void Woa64ThermalSystemOff(void);     /* PSCI SYSTEM_OFF (smc); the monitor drops PS_HOLD. Never returns. */
static BOOLEAN gTrace;
static LONG gTraceLeft = 110;
static LONG gTestShiftMc;                    /* Parameters\TestShiftC, millidegrees (testing only) */
#define TAG4(s) ((ULONG)(s)[0] | ((ULONG)(s)[1] << 8) | ((ULONG)(s)[2] << 16) | ((ULONG)(s)[3] << 24))
#define TRACE(t, a, b) do { if (gTrace && InterlockedDecrement(&gTraceLeft) >= 0) \
                                Woa64ThermalHvcTrace(TAG4(t), (ULONG64)(a), (ULONG64)(b)); } while (0)

/*
 * Diagnostics block, always kept: the monitor finds it in the loaded image by its magic "W64DIAG1" and prints it at its
 * planned reset. Words: reads, hottest now (degrees), hottest since boot, BIG..LITTLE (bytes 0-2) | G3D..AUR (3-6)
 * last values, failed reads, last failure (status << 32 | answer word 1), controllers: hot readings in a row (bits
 * 0-7), skin severity (8-11), charge skin severity (12-15), states LITTLE / MID / BIG / GPU / fcc (a byte each from
 * bit 16), stop decided (bit 56), charge skin in whole degrees (bits 57-63, 0-127).
 */
static volatile ULONG64 gDiag[8] = { 0x3147414944343657ULL, 0, 0, 0, 0, 0, 0, 0 };
static volatile ULONG64 gBoard[4] = { 0, 0, 0, 0x4452414f42343657ULL };     /* thermistors, skin | charge skin mC, reads */

typedef enum { Woa64ShutdownNoReboot, Woa64ShutdownReboot, Woa64ShutdownPowerOff } WOA64_SHUTDOWN_ACTION;
typedef NTSTATUS (NTAPI *NT_SHUTDOWN_SYSTEM)(WOA64_SHUTDOWN_ACTION Action);

typedef struct _DEVICE_CONTEXT {
    volatile UCHAR *Mbox, *Sram;
    WDFTIMER        Timer;
    ULONG           Seqnum;
    ULONG           HotInARow, Band;
    ULONG           SkinInARow, SocInARow, SkinBand;
    LONG            SocTherm;
    WDFTIMER        DvfsTimer;
    FAST_MUTEX      AcpmLock;          /* one ACPM request at a time in this driver (two timers) */
    LONG            HottestC, SkinMc;  /* for the DVFS caps */
    LONG            ChargeMc;          /* VIRTUAL-SKIN-CHARGE */
    BOOLEAN         Stopping, NtcOk, NtcTried;
    BOOLEAN         DvfsFloored;       /* at a stop: every cluster set to its lowest step */
    FAST_MUTEX      CtlLock;           /* the controllers' state (Woa64ThermalCtl.h): both timers */
    PCALLBACK_OBJECT ChargeCb;         /* \Callback\Woa64Charge */
    PVOID           StopCbReg;         /* Woa64Battery's STOP, on the same object */
    PCALLBACK_OBJECT BoostCb;          /* \Callback\Woa64Boost */
    PVOID           BoostCbReg;
    volatile LONG   StopOnce;
    ULONG           CdvTraces;
} DEVICE_CONTEXT, *PDEVICE_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEVICE_CONTEXT, GetContext)

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD ThermDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE ThermPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE ThermReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY ThermD0Entry;
EVT_WDF_DEVICE_D0_EXIT ThermD0Exit;
EVT_WDF_TIMER ThermTick;
EVT_WDF_TIMER DvfsTick;
KSTART_ROUTINE ThermPowerOffThread;

static ULONG SramRd(PDEVICE_CONTEXT Ctx, ULONG Off)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(Ctx->Sram + Off));
}

static VOID SramWr(PDEVICE_CONTEXT Ctx, ULONG Off, ULONG V)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->Sram + Off), V);
}

/* the offsets the shared memory holds are offsets into the SRAM: checked before they are used */
static BOOLEAN InSram(ULONG Offset, ULONG Size)
{
    return Offset < ACPM_SRAM_SIZE && Size <= ACPM_SRAM_SIZE - Offset;
}

/* a request of four words into the channel's queue, the doorbell, the answer of the same sequence number polled for */
static NTSTATUS AcpmXferLocked(PDEVICE_CONTEXT Ctx, ULONG Channel, ULONG Cmd[4])
{
    ULONG Head = ACPM_INITDATA, N, Ch, Qlen, Mlen, TxBase, RxBase, Front, Next, Rear, RFront, Mine, Waited, i;

    N = SramRd(Ctx, Head + SHMEM_NUM_CHANS);
    if (Channel >= N || N > 64 || !InSram(SramRd(Ctx, Head + SHMEM_CHANS) + Channel * CHAN_SIZE, CHAN_SIZE)) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Ch = SramRd(Ctx, Head + SHMEM_CHANS) + Channel * CHAN_SIZE;
    Qlen = SramRd(Ctx, Ch + CHAN_QLEN);
    Mlen = SramRd(Ctx, Ch + CHAN_MLEN);
    if (Qlen == 0 || Qlen > 1024 || Mlen < 16 || Mlen > 256 || !InSram(SramRd(Ctx, Ch + CHAN_RX_BASE), Qlen * Mlen) ||
        !InSram(SramRd(Ctx, Ch + CHAN_TX_BASE), Qlen * Mlen) || !InSram(SramRd(Ctx, Ch + CHAN_RX_FRONT), 4) ||
        !InSram(SramRd(Ctx, Ch + CHAN_RX_REAR), 4) || !InSram(SramRd(Ctx, Ch + CHAN_TX_FRONT), 4) ||
        !InSram(SramRd(Ctx, Ch + CHAN_TX_REAR), 4)) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    TxBase = SramRd(Ctx, Ch + CHAN_RX_BASE);        /* the APM's rx is our tx */
    RxBase = SramRd(Ctx, Ch + CHAN_TX_BASE);

    /* answers nobody read (an earlier request that timed out): marked read */
    SramWr(Ctx, SramRd(Ctx, Ch + CHAN_TX_REAR), SramRd(Ctx, SramRd(Ctx, Ch + CHAN_TX_FRONT)));

    Ctx->Seqnum = Ctx->Seqnum % 63 + 1;
    Mine = Ctx->Seqnum;
    Cmd[0] = (Cmd[0] & ~SEQNUM_MASK) | (Mine << SEQNUM_SHIFT);
    Front = SramRd(Ctx, SramRd(Ctx, Ch + CHAN_RX_FRONT)) % Qlen;
    Next = (Front + 1) % Qlen;
    for (Waited = 0; SramRd(Ctx, SramRd(Ctx, Ch + CHAN_RX_REAR)) == Next; Waited += 20) {
        if (Waited > ACPM_POLL_US) {
            return STATUS_DEVICE_BUSY;
        }
        KeStallExecutionProcessor(20);
    }
    for (i = 0; i < 4; i++) {
        SramWr(Ctx, TxBase + Mlen * Front + 4 * i, Cmd[i]);
    }
    __dsb(_ARM64_BARRIER_SY);
    SramWr(Ctx, SramRd(Ctx, Ch + CHAN_RX_FRONT), Next);
    __dsb(_ARM64_BARRIER_SY);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->Mbox + MBOX_INTGR1), 1u << Channel);

    for (Waited = 0;; Waited += 20) {
        Rear = SramRd(Ctx, SramRd(Ctx, Ch + CHAN_TX_REAR)) % Qlen;
        RFront = SramRd(Ctx, SramRd(Ctx, Ch + CHAN_TX_FRONT)) % Qlen;
        while (Rear != RFront) {
            ULONG M = RxBase + Mlen * Rear;

            Rear = (Rear + 1) % Qlen;
            if (((SramRd(Ctx, M) & SEQNUM_MASK) >> SEQNUM_SHIFT) == Mine) {
                for (i = 0; i < 4; i++) {
                    Cmd[i] = SramRd(Ctx, M + 4 * i);
                }
                SramWr(Ctx, SramRd(Ctx, Ch + CHAN_TX_REAR), Rear);
                return STATUS_SUCCESS;
            }
        }
        SramWr(Ctx, SramRd(Ctx, Ch + CHAN_TX_REAR), Rear);
        if (Waited > ACPM_POLL_US) {
            return STATUS_IO_TIMEOUT;
        }
        KeStallExecutionProcessor(20);
    }
}

/* the thermal and DVFS timers share the sequence numbers: one request at a time */
static NTSTATUS AcpmXfer(PDEVICE_CONTEXT Ctx, ULONG Channel, ULONG Cmd[4])
{
    NTSTATUS Status;

    ExAcquireFastMutex(&Ctx->AcpmLock);
    Status = AcpmXferLocked(Ctx, Channel, Cmd);
    ExReleaseFastMutex(&Ctx->AcpmLock);
    return Status;
}

/*
 * ACPM's PMIC channel (2) is used by Woa64Touch (the touch chip's supplies) and Woa64Thermal (the board's
 * thermistors): one request at a time on its queues, between the two drivers, by a named synchronization event in
 * \KernelObjects (there from the kernel's start; \BaseNamedObjects comes later). Created by whichever driver gets
 * there first; if it cannot be, requests go unlocked (traced once).
 */
static PKEVENT gPmicLock;
static HANDLE gPmicLockHandle;
static LONG gPmicTimeouts;

static BOOLEAN PmicLock(VOID)
{
    LARGE_INTEGER Timeout;

    if (gPmicLock == NULL) {
        UNICODE_STRING Name;

        RtlInitUnicodeString(&Name, L"\\KernelObjects\\Woa64AcpmPmic");
        gPmicLock = IoCreateSynchronizationEvent(&Name, &gPmicLockHandle);
        if (gPmicLock == NULL) {
            return TRUE;                /* no lock: the request goes alone */
        }
    }
    Timeout.QuadPart = -5000000;        /* 500 ms: the other driver's request takes at most 100 ms */
    if (KeWaitForSingleObject(gPmicLock, Executive, KernelMode, FALSE, &Timeout) != STATUS_SUCCESS) {
        gPmicTimeouts++;    /* the other driver lost its unlock (it has no owner): go on; this request's unlock
                               puts the lock back, instead of every later request failing */
    }
    return TRUE;
}

static VOID PmicUnlock(VOID)
{
    if (gPmicLock != NULL) {
        KeSetEvent(gPmicLock, IO_NO_INCREMENT, FALSE);
    }
}

/*
 * The board's thermistors: eight NTCs on the sub-PMIC S2MPG15's meter, read through ACPM's PMIC channel (bus 1, the
 * meter's block 0x0a, LPF_DATA_NTCn at 0xd4 + 2n: 12 bits, the second byte's low 4 above the first), mapped by Google's
 * table (s2mpg15_spmic_thermal.c). 0 modem, 1 quiet, 2 rffe, 3 usb_conn, 4 soc, 5 charger, 6 display, 7 gnss_tcxo.
 */
static const struct { LONG Raw, Mc; } gNtcMap[] = {
    { 0xF8D, -26428 }, { 0xF6A, -21922 }, { 0xF29, -15958 }, { 0xEE4, -11060 }, { 0xE9D, -6890 }, { 0xE3F, -2264 },
    { 0xDBF, 2961 }, { 0xD33, 7818 }, { 0xC97, 12525 }, { 0xBF5, 16945 }, { 0xB3A, 21623 }, { 0xA42, 27431 },
    { 0x7F1, 40631 }, { 0x734, 44960 }, { 0x66B, 49757 }, { 0x5A3, 54854 }, { 0x4EE, 59898 }, { 0x446, 65076 },
    { 0x43A, 65779 }, { 0x430, 65856 }, { 0x3C3, 69654 }, { 0x3BD, 69873 }, { 0x33B, 74910 }, { 0x2BB, 80691 },
    { 0x259, 85844 }, { 0x206, 90915 }, { 0x1CE, 94873 }, { 0x191, 99720 }, { 0x160, 104216 }, { 0x12E, 109531 },
    { 0xF9, 116445 }, { 0xD7, 121600 }, { 0x9F, 131839 },
};
#define NMAP (sizeof(gNtcMap) / sizeof(gNtcMap[0]))

/* one meter register of the sub-PMIC, read (Write FALSE) or written */
static BOOLEAN MeterAccess(PDEVICE_CONTEXT Ctx, BOOLEAN Write, ULONG Reg, UCHAR *Value)
{
    ULONG Cmd[4];
    NTSTATUS Status;

    Cmd[0] = (SUBPMIC_BUS << 12) | (METER_TYPE << 8) | (Reg & 0xff);
    Cmd[1] = (Write ? 1u : 0u) | ((ULONG)*Value << 8) | (0xffu << 16);
    Cmd[2] = 0;
    Cmd[3] = 0;
    if (!PmicLock()) {
        return FALSE;
    }
    Status = AcpmXfer(Ctx, PMIC_CHANNEL, Cmd);
    PmicUnlock();
    if (!NT_SUCCESS(Status) || (Cmd[1] >> 24) != 0) {
        gDiag[6] = ((ULONG64)(ULONG)Status << 32) | Cmd[1];
        return FALSE;
    }
    if (!Write) {
        *Value = (UCHAR)(Cmd[1] >> 8);
    }
    return TRUE;
}

static LONG NtcToMc(LONG Raw)
{
    ULONG i;

    if (Raw >= gNtcMap[0].Raw) {
        return gNtcMap[0].Mc;
    }
    for (i = 1; i < NMAP; i++) {
        if (Raw >= gNtcMap[i].Raw) {
            return gNtcMap[i].Mc + (gNtcMap[i - 1].Mc - gNtcMap[i].Mc) * (Raw - gNtcMap[i].Raw) /
                   (gNtcMap[i - 1].Raw - gNtcMap[i].Raw);
        }
    }
    return gNtcMap[NMAP - 1].Mc;
}

/* the meter's NTC channels on, as Google's driver does it (CTRL3 0, CTRL5 0x4f, CTRL3 0xff); FALSE: no answer */
static BOOLEAN NtcStart(PDEVICE_CONTEXT Ctx)
{
    UCHAR V = 0, Zero = 0, Ctrl5 = 0x4f, All = 0xff;
    LARGE_INTEGER D;

    if (!MeterAccess(Ctx, FALSE, METER_CTRL3, &V)) {
        return FALSE;
    }
    if (V != 0xff) {
        D.QuadPart = -10000;
        if (!MeterAccess(Ctx, TRUE, METER_CTRL3, &Zero)) {
            return FALSE;
        }
        KeDelayExecutionThread(KernelMode, FALSE, &D);
        if (!MeterAccess(Ctx, TRUE, METER_CTRL5, &Ctrl5)) {
            return FALSE;
        }
        KeDelayExecutionThread(KernelMode, FALSE, &D);
        if (!MeterAccess(Ctx, TRUE, METER_CTRL3, &All)) {
            return FALSE;
        }
    }
    TRACE("TNTC", V, 0);
    return TRUE;
}

/*
 * Every thermistor, then Android's VIRTUAL-SKIN (the phone's thermal_info_config.json; millidegrees, weights in
 * thousandths): the largest of 0.05 quiet + 0.7 soc + 0.25 gnss_tcxo - 220, 0.626 modem + 0.203 rffe + 0.052 soc, and
 * 0.15 quiet + 0.55 rffe + 0.15 usb_conn + 0.15 charger - 1000. FALSE until every channel gave a plausible value.
 */
static BOOLEAN LookBoard(PDEVICE_CONTEXT Ctx, PLONG Skin, PLONG Charge)
{
    LONG Mc[NNTC], S1, S2, S3, C1, C2;
    ULONG64 Packed = 0;
    ULONG i;

    for (i = 0; i < NNTC; i++) {
        UCHAR Lo = 0, Hi = 0;
        LONG Raw;

        if (!MeterAccess(Ctx, FALSE, METER_NTC0 + 2 * i, &Lo) || !MeterAccess(Ctx, FALSE, METER_NTC0 + 2 * i + 1, &Hi)) {
            return FALSE;
        }
        Raw = Lo | ((Hi & 0x0f) << 8);
        if (Raw == 0) {
            return FALSE;               /* not converted yet */
        }
        Mc[i] = NtcToMc(Raw);
        if (Mc[i] < -20000 || Mc[i] > 125000) {
            return FALSE;               /* an open or shorted thermistor: not a temperature */
        }
        Packed |= (ULONG64)(UCHAR)(Mc[i] / 1000) << (8 * i);
    }
    S1 = (50 * Mc[1] + 700 * Mc[4] + 250 * Mc[7]) / 1000 - 220;
    S2 = (626 * Mc[0] + 203 * Mc[2] + 52 * Mc[4]) / 1000;
    S3 = (150 * Mc[1] + 550 * Mc[2] + 150 * Mc[3] + 150 * Mc[5]) / 1000 - 1000;
    *Skin = max(S1, max(S2, S3));
    C1 = (209 * Mc[0] + 368 * Mc[2] + 261 * Mc[4] + 146 * Mc[5]) / 1000 + 300;     /* VIRTUAL-SKIN-CHARGE */
    C2 = (606 * Mc[1] + 429 * Mc[2]) / 1000 + 10;
    *Charge = max(C1, C2);
    Ctx->SocTherm = Mc[4];
    gBoard[0] = Packed;
    gBoard[1] = (ULONG64)(ULONG)*Skin | ((ULONG64)(ULONG)*Charge << 32);
    gBoard[2]++;
    return TRUE;
}

/* one sensor in whole degrees, or FALSE */
static BOOLEAN ReadSensor(PDEVICE_CONTEXT Ctx, ULONG Id, PLONG Celsius)
{
    ULONG Cmd[4];
    NTSTATUS Status;

    Cmd[0] = 0;
    Cmd[1] = TMU_READ_TEMP | (Id << 16);
    Cmd[2] = 0;
    Cmd[3] = 0;
    Status = AcpmXfer(Ctx, TMU_CHANNEL, Cmd);
    if (!NT_SUCCESS(Status) || (Cmd[1] & 0xff) != TMU_READ_TEMP || ((Cmd[1] >> 8) & 0xff) != 0 ||
        ((Cmd[1] >> 16) & 0xff) != Id) {
        gDiag[5]++;
        gDiag[6] = ((ULONG64)(ULONG)Status << 32) | Cmd[1];
        return FALSE;
    }
    *Celsius = (LONG)(Cmd[1] >> 24);
    return *Celsius > 0 && *Celsius < 160;
}

/* the orderly power-off, at PASSIVE_LEVEL in a system thread (PreviousMode KernelMode: no privilege check) */
VOID ThermPowerOffThread(PVOID Context)
{
    UNICODE_STRING Name;
    NT_SHUTDOWN_SYSTEM Shutdown;

    UNREFERENCED_PARAMETER(Context);
    RtlInitUnicodeString(&Name, L"NtShutdownSystem");
    Shutdown = (NT_SHUTDOWN_SYSTEM)MmGetSystemRoutineAddress(&Name);
    if (Shutdown != NULL) {
        Shutdown(Woa64ShutdownPowerOff);            /* returns only if it failed */
    }
    TRACE("TOFF", 0xdead, Shutdown != NULL);        /* (a second caller's may fail: the fallback timer is armed) */
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/*
 * Before a power-off: the PMIC's restart features off, as Google's PMIC RTC driver does in its shutdown hook and AkIOS
 * does before its power-off -- SMPL (sudden momentary power loss restart, RTC 0x02 bit 0) and WTSR with its cold reset
 * (RTC 0x03 bits 0 and 4). Left on, as the bootloader leaves them, the PMIC takes the power-off for a fault and starts
 * the phone again (seen with AkIOS on this phone: Shut Down came back up). ACPM's PMIC channel, update requests.
 * Only on this driver's own stops: a restart, and the watchdogs' resets, keep them.
 */
static VOID RtcBeforePowerOff(PDEVICE_CONTEXT Ctx)
{
    static const ULONG Reg[2] = { RTC_SMPL, RTC_WTSR }, Mask[2] = { 0x01, 0x11 };
    ULONG i, Res = 0;

    for (i = 0; i < 2; i++) {
        ULONG Cmd[4];
        NTSTATUS Status;

        Cmd[0] = (RTC_TYPE << 8) | Reg[i];
        Cmd[1] = 2u | (0u << 8) | (Mask[i] << 16);              /* update: value 0 under the mask */
        Cmd[2] = 0;
        Cmd[3] = 0;
        if (!PmicLock()) {
            continue;
        }
        Status = AcpmXfer(Ctx, PMIC_CHANNEL, Cmd);
        PmicUnlock();
        Res |= (NT_SUCCESS(Status) && (Cmd[1] >> 24) == 0 ? 1u : 0u) << i;
    }
    TRACE("TRTC", Res, 0);
}

/* the charge limit to Woa64Battery (0 none, W64T_CHARGE_OFF stopped, else mA) */
static VOID ChargePublish(PDEVICE_CONTEXT Ctx, ULONG LimitMa)
{
    if (Ctx->ChargeCb != NULL) {
        ExNotifyCallback(Ctx->ChargeCb, (PVOID)(ULONG_PTR)WOA64_CHARGE_MSG,
                         (PVOID)(ULONG_PTR)(((ULONG64)(ULONG)Ctx->ChargeMc << 32) | (LimitMa & 0xffff)));
    }
}

static KTIMER gOffTimer;
static KDPC gOffDpc;

static VOID OffFallbackDpc(PKDPC Dpc, PVOID Context, PVOID A1, PVOID A2)
{
    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(A1);
    UNREFERENCED_PARAMETER(A2);
    TRACE("TOFF", 0xfa11bac0, 0);
    Woa64ThermalSystemOff();
}

/*
 * A stop: charging off now (Woa64Battery), the clocks to their lowest (the next DVFS look), the fallback armed, then
 * Windows shut down and powered off the orderly way in a system thread.
 */
static VOID ThermStop(PDEVICE_CONTEXT Ctx)
{
    HANDLE Thread;
    OBJECT_ATTRIBUTES Oa;
    LARGE_INTEGER Due;

    if (InterlockedExchange(&Ctx->StopOnce, 1) != 0) {
        return;
    }
    Ctx->Stopping = TRUE;
    gDiag[7] |= 1ULL << 56;
    ChargePublish(Ctx, W64T_CHARGE_OFF);
    if (gTestShiftMc == 0) {
        RtcBeforePowerOff(Ctx);
    } else {
        TRACE("TRTC", 0x7e57, 0);                   /* test shift set: the PMIC's restart left on, a reset keeps the log */
    }
    KeInitializeDpc(&gOffDpc, OffFallbackDpc, NULL);
    KeInitializeTimer(&gOffTimer);
    Due.QuadPart = -(LONGLONG)POWEROFF_FALLBACK_S * 10000000LL;
    KeSetTimer(&gOffTimer, Due, &gOffDpc);
    InitializeObjectAttributes(&Oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    if (NT_SUCCESS(PsCreateSystemThread(&Thread, THREAD_ALL_ACCESS, &Oa, NULL, NULL, ThermPowerOffThread, NULL))) {
        ZwClose(Thread);
    }
}

/* Woa64Battery's stop (its battery at 68 C): the same way off, with the PMIC prepared (passive level: its tick) */
static volatile LONG gSelfMsgs;             /* every message seen on the object (own included): the delivery works */

static VOID StopMsg(PVOID CallbackContext, PVOID Argument1, PVOID Argument2)
{
    if (InterlockedIncrement(&gSelfMsgs) == 1) {
        TRACE("TSLF", (ULONG64)(ULONG_PTR)Argument1, (ULONG64)(ULONG_PTR)Argument2);
    }
    if ((ULONG)(ULONG_PTR)Argument1 == WOA64_STOP_MSG && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        TRACE("TBST", (ULONG64)(ULONG_PTR)Argument2, 0);
        ThermStop((PDEVICE_CONTEXT)CallbackContext);
    }
}

/* the controllers' state into gDiag[7] */
static VOID CtlDiag(PDEVICE_CONTEXT Ctx)
{
    LONG Cd = Ctx->ChargeMc / 1000;

    gDiag[7] = (ULONG64)(Ctx->HotInARow & 0xff) | ((ULONG64)(W64tMaxSeverity(0) & 0xf) << 8) |
               ((ULONG64)(W64tMaxSeverity(1) & 0xf) << 12) | ((ULONG64)(UCHAR)gW64tState[W64T_CD_LITTLE] << 16) |
               ((ULONG64)(UCHAR)gW64tState[W64T_CD_MID] << 24) | ((ULONG64)(UCHAR)gW64tState[W64T_CD_BIG] << 32) |
               ((ULONG64)(UCHAR)gW64tState[W64T_CD_GPU] << 40) | ((ULONG64)(UCHAR)gW64tState[W64T_CD_FCC] << 48) |
               (Ctx->Stopping ? 1ULL << 56 : 0) | ((ULONG64)(Cd < 0 ? 0 : Cd > 127 ? 127 : Cd) << 57);
}

/*
 * Android's controllers, one look (every 2 s, with a fresh board reading): severities, the PIDs when due, the states
 * the DVFS governor caps by and the charge limit for Woa64Battery. Traces: TSEV (a severity changed: skin << 32 |
 * charge skin, mC; skin severity << 8 | charge severity), TCDV (a state changed: L/M/B/GPU/fcc a byte each; the
 * charge limit), budget-limited.
 */
static VOID CtlLook(PDEVICE_CONTEXT Ctx)
{
    int R;

    ExAcquireFastMutex(&Ctx->CtlLock);
    R = W64tStep(Ctx->SkinMc, Ctx->ChargeMc, KeQueryInterruptTime() / 10000ULL);
    ExReleaseFastMutex(&Ctx->CtlLock);
    if (R & W64T_STEP_LEVEL) {
        TRACE("TSEV", ((ULONG64)(ULONG)Ctx->SkinMc << 32) | (ULONG)Ctx->ChargeMc,
              (W64tMaxSeverity(0) << 8) | W64tMaxSeverity(1));
    }
    if ((R & W64T_STEP_CHANGED) && Ctx->CdvTraces < 40) {
        Ctx->CdvTraces++;
        TRACE("TCDV", (ULONG64)(UCHAR)gW64tState[0] | ((ULONG64)(UCHAR)gW64tState[1] << 8) |
              ((ULONG64)(UCHAR)gW64tState[2] << 16) | ((ULONG64)(UCHAR)gW64tState[3] << 24) |
              ((ULONG64)(UCHAR)gW64tState[4] << 32), W64tChargeLimitMa());
    }
    CtlDiag(Ctx);
    ChargePublish(Ctx, W64tChargeLimitMa());
}

VOID ThermTick(WDFTIMER Timer)
{
    PDEVICE_CONTEXT Ctx = GetContext(WdfTimerGetParentObject(Timer));
    LONG Hottest = -273, T;
    ULONG i, Which = 0;
    ULONG64 Packed = 0;

    for (i = 0; i < NSENSORS; i++) {
        if (ReadSensor(Ctx, i, &T)) {
            Packed |= (ULONG64)(UCHAR)T << (8 * i);
            if (T > Hottest) {
                Hottest = T;
                Which = i;
            }
        }
    }
    if (Hottest > -273) {
        gDiag[1]++;
        gDiag[2] = (ULONG64)Hottest;
        if ((ULONG64)Hottest > gDiag[3] || gDiag[1] == 1) {
            gDiag[3] = (ULONG64)Hottest;
        }
        gDiag[4] = Packed;
        Ctx->HottestC = Hottest;
        if (gDiag[1] == 1) {
            TRACE("TFST", Packed, Hottest);                         /* the first reading */
        }
        if (Hottest >= 60 && (ULONG)Hottest / 5 > Ctx->Band) {
            Ctx->Band = (ULONG)Hottest / 5;
            TRACE("THOT", ((ULONG64)Which << 32) | (ULONG)Hottest, Packed);
        }
        Ctx->HotInARow = Hottest >= STOP_C ? Ctx->HotInARow + 1 : 0;
        gDiag[7] = (gDiag[7] & ~0xffULL) | (Ctx->HotInARow & 0xff);
        if (Ctx->HotInARow >= STOP_READS && !Ctx->Stopping) {
            TRACE("TSTP", ((ULONG64)Which << 32) | (ULONG)Hottest, Packed);
            ThermStop(Ctx);
        }
    }
    if (!Ctx->NtcTried) {
        Ctx->NtcTried = TRUE;
        Ctx->NtcOk = NtcStart(Ctx);
        if (!Ctx->NtcOk) {
            TRACE("TNTX", gDiag[6], 0);
        }
    } else if (Ctx->NtcOk && !Ctx->Stopping) {
        LONG Skin, Charge;

        if (LookBoard(Ctx, &Skin, &Charge)) {
            Skin += gTestShiftMc;
            Charge += gTestShiftMc;
            Ctx->SkinMc = Skin;
            Ctx->ChargeMc = Charge;
            if (gBoard[2] == 1) {
                TRACE("TBRD", gBoard[0], ((ULONG64)(ULONG)Charge << 32) | (ULONG)Skin);
            }
            if (Skin >= 40000 && (ULONG)(Skin / 5000) > Ctx->SkinBand) {
                Ctx->SkinBand = (ULONG)(Skin / 5000);
                TRACE("TSKN", Skin, gBoard[0]);
            }
            Ctx->SkinInARow = Skin >= SKIN_STOP_MC ? Ctx->SkinInARow + 1 : 0;
            Ctx->SocInARow = Ctx->SocTherm >= SOC_THERM_STOP_MC ? Ctx->SocInARow + 1 : 0;
            if (Ctx->SkinInARow >= STOP_READS || Ctx->SocInARow >= STOP_READS) {
                TRACE("TSTB", ((ULONG64)(ULONG)Skin << 32) | (ULONG)Ctx->SocTherm, gBoard[0]);
                ThermStop(Ctx);
            } else {
                CtlLook(Ctx);
            }
        }
    }
    if (!Ctx->Stopping) {
        WdfTimerStart(Timer, WDF_REL_TIMEOUT_IN_MS(POLL_MS));
    }
}

/*
 * CPU clocks (DVFS), a port of AkIOS' hakios.akita_dvfs.c (its cluster governor and hot caps; Android's skin PID
 * controllers are reduced to three skin levels). ACPM channel 0 (Android's cal_if): word 0 the domain (2 LITTLE cpus
 * 0-3, 3 MID 4-7, 4 BIG 8), word 1 kHz, word 2 0 = set / 1 = read; the answer has the clock in word 1. Nobody else on
 * Windows uses channel 0. Every 100 ms: each processor's busy share over the last 500 ms (SystemProcessorPerformance-
 * Information), the busiest of a cluster's taken, and the lowest step at or above 1.25 times that share of the
 * cluster's top -- upwards at once, downwards after three looks in a row that want less. Caps: SoC hottest >= 75 C:
 * BIG no higher than its middle step; >= 85 C: every cluster; >= 92 C: every cluster at its lowest; lifted 5 C lower.
 * And Android's skin controllers' state per cluster (Woa64ThermalCtl.h: state n = n steps under the top), whichever
 * is lower; each look feeds the controllers what the cluster used (its step's power at its average busy share). At a
 * stop every cluster goes to its lowest step and the governor ends. While the screen moves (Woa64Display's messages on
 * \Callback\Woa64Boost: the compositor shows one picture after the other) no cluster goes below Parameters\BoostShare
 * percent of its top (default 80, 0: no such floor): drawing comes in bursts that a 500 ms average does not see (r184:
 * 400 to 900 MHz while scrolling). The caps stay above the floor. The same messages raise the memory's clock (MIF, ACPM
 * domain 0), which nobody else on Windows sets and the bootloader leaves at its least, 421 MHz (r188; drawing a
 * 1440 x 3200 picture is bound by it): Parameters\BoostMifMhz (default 1716, 0: MIF left alone) while the screen moves,
 * at once; back to the least only after MIF_DOWN_MS without a message (AkIOS: bursts of memory clock switches are to be
 * avoided), and at once when the SoC is hot (level 2 and up). TMIF: MHz set, switches. Processors are matched to clusters by their MPIDR
 * (Aff1 = core 0-8), not by Windows' numbering. Traces: TCPU (core of each processor, a nibble each; count), TDVS
 * (clocks as the bootloader left them), TDVM (the memory's and the GPU's clocks, read only), TDVF (every 20 s: MHz L<<32|M<<16|B; changes<<32|level<<24 (bit 27: the floor is on)|busiest shares),
 * TDVX (given up: reads or sets failing).
 */
#define WOA64_SYSREG(op0, op1, crn, crm, op2) \
    ((((op0) & 1) << 14) | (((op1) & 7) << 11) | (((crn) & 15) << 7) | (((crm) & 15) << 3) | ((op2) & 7))
#define WOA64_MPIDR_EL1 WOA64_SYSREG(3, 0, 0, 0, 5)

typedef struct _WOA64_PROC_PERF {
    LARGE_INTEGER IdleTime, KernelTime, UserTime, DpcTime, InterruptTime;
    ULONG InterruptCount;
} WOA64_PROC_PERF;
NTSYSAPI NTSTATUS NTAPI ZwQuerySystemInformation(ULONG Class, PVOID Info, ULONG Length, PULONG ReturnLength);
#define WOA64_PROC_PERF_CLASS 8

typedef struct _CLUSTER {
    ULONG Domain;
    const USHORT *Steps;            /* MHz, lowest first: Android's CL0/CL1/CL2 DVFS states */
    ULONG NSteps, Now, LowerWanted;
    LONG Share;
} CLUSTER;

static const USHORT gLittleSteps[] = { 324, 610, 820, 955, 1098, 1197, 1328, 1425, 1548, 1704 };
static const USHORT gMidSteps[] = { 402, 578, 697, 712, 910, 1065, 1221, 1328, 1418, 1572, 1836, 1945, 2130, 2245,
                                    2367 };
static const USHORT gBigSteps[] = { 500, 880, 1164, 1298, 1557, 1745, 1885, 2049, 2147, 2294, 2363, 2556, 2687,
                                    2850, 2914 };
#define NSTEPS(a) (sizeof(a) / sizeof((a)[0]))
static CLUSTER gClusters[NCLUSTERS] = {
    { 2, gLittleSteps, NSTEPS(gLittleSteps), 0, 0, 0 },
    { 3, gMidSteps, NSTEPS(gMidSteps), 0, 0, 0 },
    { 4, gBigSteps, NSTEPS(gBigSteps), 0, 0, 0 },
};
static UCHAR gCpuCluster[MAXCPUS];
static ULONG gNCpus, gLooks, gFailsInARow, gChanges, gDvfsTraces;
/* the last LOAD_WINDOW looks: each processor's busy time and the clock, 100 ns units */
#define LOAD_WINDOW 5
static LONG64 gBusyRing[LOAD_WINDOW][MAXCPUS];
static ULONG64 gWallRing[LOAD_WINDOW];
static ULONG gRingAt, gRingFill;
static LONG gHotLevel;
static BOOLEAN gDvfsStarted, gDvfsOff;
#define WOA64_BOOST_MSG     0x54534f4f42343657ULL       /* Woa64Boost's first argument; the second: for how many ms */
#define BOOST_MAX_MS        1000
static ULONG gBoostShare = 80;                          /* Parameters\BoostShare */
static volatile LONG64 gBoostUntil;                     /* KeQueryInterruptTime's clock */
static volatile LONG gBoosts;
#define MIF_DOMAIN          0
#define MIF_LEAST_MHZ       421
#define MIF_TOP_MHZ         3744
#define MIF_DOWN_MS         2000
static ULONG gBoostMifMhz = 1716;                       /* Parameters\BoostMifMhz */
static ULONG gMifNow, gMifSwitches, gMifFails;          /* MHz as last set (0: never touched) */
static LONG64 gMifLowerSince;                           /* since when the least has been wanted (0: not) */
static WOA64_PROC_PERF gPerf[MAXCPUS];
static ULONG64 gRawA, gRawB;     /* bring-up: cpu 0 and 8 raw deltas (TDVR) */
/* MHz packed (as TDVF), changes, failures, last level, looks, magic */
static volatile ULONG64 gDvfs[6] = { 0, 0, 0, 0, 0, 0x3153465644343657ULL };

static BOOLEAN DvfsSet(PDEVICE_CONTEXT Ctx, CLUSTER *C, ULONG Mhz)
{
    ULONG Cmd[4] = { 0, 0, 0, 0 };

    Cmd[0] = C->Domain;
    Cmd[1] = Mhz * 1000;

    return NT_SUCCESS(AcpmXfer(Ctx, DVFS_CHANNEL, Cmd));
}

static ULONG DvfsGet(PDEVICE_CONTEXT Ctx, CLUSTER *C)
{
    ULONG Cmd[4] = { 0, 0, 1, 0 };

    Cmd[0] = C->Domain;

    return NT_SUCCESS(AcpmXfer(Ctx, DVFS_CHANNEL, Cmd)) ? Cmd[1] / 1000 : 0;
}

/* Bring-up, reads only: the clocks nobody on Windows sets, as ACPM reports them. TDVM: MIF (memory, domain 0) << 32 |
   INT (1); G3D (8) << 32 | G3DL2 (7); MHz, 0 = no answer */
static VOID DvfsOthers(PDEVICE_CONTEXT Ctx)
{
    CLUSTER D[4] = { { 0 }, { 1 }, { 8 }, { 7 } };
    ULONG V[4], i;

    for (i = 0; i < 4; i++) {
        V[i] = DvfsGet(Ctx, &D[i]);
    }
    TRACE("TDVM", ((ULONG64)V[0] << 32) | V[1], ((ULONG64)V[2] << 32) | V[3]);
}

/* the level for a temperature: the highest threshold reached, kept while within Hyst of the one it is at */
static LONG DvfsLevel(LONG T, LONG Now, const LONG *Up, LONG Hyst)
{
    LONG L = 0, i;

    for (i = 0; i < 3; i++) {
        if (T >= Up[i]) {
            L = i + 1;
        }
    }
    while (L < Now && T >= Up[L] - Hyst) {
        L++;
    }
    return L;
}

static ULONG64 DvfsPacked(VOID)
{
    return ((ULONG64)gClusters[0].Steps[gClusters[0].Now] << 32) |
           ((ULONG64)gClusters[1].Steps[gClusters[1].Now] << 16) | gClusters[2].Steps[gClusters[2].Now];
}

/*
 * each processor's busy share over the last LOAD_WINDOW looks (500 ms), percent (-1: not known yet); the busiest per
 * cluster. Busy = kernel + user - idle time; against the clock (KeQueryInterruptTime), not against the processor's own
 * total: Windows books these times in whole clock ticks (15.6 ms) and a sleeping processor's idle time in one piece
 * when it wakes, so over one 100 ms look a core read 0 % idle and the next 230 % (r61), and the busiest of four such
 * readings was nearly always 100 %.
 */
static BOOLEAN DvfsLoad(LONG Share[NCLUSTERS], LONG Avg[NCLUSTERS])
{
    ULONG i, Len = 0, Old = gRingAt, Sum[NCLUSTERS] = { 0, 0, 0 }, N[NCLUSTERS] = { 0, 0, 0 };
    ULONG64 Wall = KeQueryInterruptTime(), DW = Wall - gWallRing[gRingAt];

    for (i = 0; i < NCLUSTERS; i++) {
        Share[i] = -1;
        Avg[i] = -1;
    }
    if (!NT_SUCCESS(ZwQuerySystemInformation(WOA64_PROC_PERF_CLASS, gPerf, gNCpus * sizeof(gPerf[0]), &Len))) {
        return FALSE;
    }
    for (i = 0; i < gNCpus && (i + 1) * sizeof(gPerf[0]) <= Len; i++) {
        LONG64 Busy = gPerf[i].KernelTime.QuadPart + gPerf[i].UserTime.QuadPart - gPerf[i].IdleTime.QuadPart;
        LONG64 DB = Busy - gBusyRing[Old][i];
        LONG S;

        gBusyRing[Old][i] = Busy;
        if (i == 0) {
            gRawA = ((ULONG64)(ULONG)DB << 32) | (ULONG)DW;
        } else if (i == 8) {
            gRawB = ((ULONG64)(ULONG)DB << 32) | (ULONG)gPerf[8].IdleTime.QuadPart;
        }
        if (gRingFill < LOAD_WINDOW || DW == 0) {
            continue;
        }
        S = DB <= 0 ? 0 : (ULONG64)DB >= DW ? 100 : (LONG)(100 * (ULONG64)DB / DW);
        if (S > Share[gCpuCluster[i]]) {
            Share[gCpuCluster[i]] = S;
        }
        Sum[gCpuCluster[i]] += (ULONG)S;
        N[gCpuCluster[i]]++;
    }
    for (i = 0; i < NCLUSTERS; i++) {
        if (N[i] != 0) {
            Avg[i] = (LONG)(Sum[i] / N[i]);
        }
    }
    gWallRing[Old] = Wall;
    gRingAt = (gRingAt + 1) % LOAD_WINDOW;
    if (gRingFill < LOAD_WINDOW) {
        gRingFill++;
    }
    return TRUE;
}

/* the highest step allowed: the SoC's hot level and the skin controllers' state, the lower */
static ULONG DvfsCap(const CLUSTER *C, ULONG Index, LONG Level)
{
    ULONG Cap = C->NSteps - 1;
    LONG State = gW64tState[Index];

    if (Level >= 3) {
        Cap = 0;
    } else if (Level == 2 || (Level == 1 && C->Domain == 4)) {
        Cap = (C->NSteps - 1) / 2;
    }
    if (State > 0) {
        ULONG Ctl = (ULONG)State >= C->NSteps - 1 ? 0 : C->NSteps - 1 - (ULONG)State;

        Cap = Ctl < Cap ? Ctl : Cap;
    }
    return Cap;
}

static BOOLEAN DvfsBoosted(VOID)
{
    return gBoostShare != 0 && (LONG64)KeQueryInterruptTime() < gBoostUntil;
}

/* Woa64Display: the screen is moving (DISPATCH_LEVEL at most). The first message of a movement brings the next look
   forward; the others only keep the floor */
static VOID BoostMsg(PVOID Context, PVOID Arg1, PVOID Arg2)
{
    PDEVICE_CONTEXT Ctx = (PDEVICE_CONTEXT)Context;
    ULONG Ms = (ULONG)(ULONG_PTR)Arg2;
    BOOLEAN Was = DvfsBoosted();

    if ((ULONG64)(ULONG_PTR)Arg1 != WOA64_BOOST_MSG || gBoostShare == 0 || Ms == 0) {
        return;
    }
    Ms = Ms > BOOST_MAX_MS ? BOOST_MAX_MS : Ms;
    InterlockedExchange64(&gBoostUntil, (LONG64)KeQueryInterruptTime() + (LONG64)Ms * 10000);
    if (!Was && gDvfsStarted && !gDvfsOff && !Ctx->Stopping) {
        LONG N = InterlockedIncrement(&gBoosts);

        if (N <= 3) {
            TRACE("TBST", N, Ms);
        }
        WdfTimerStart(Ctx->DvfsTimer, 0);
    }
}

/* the memory's clock: up at once while the screen moves, down after MIF_DOWN_MS, down at once when hot */
static VOID DvfsMif(PDEVICE_CONTEXT Ctx, LONG Level)
{
    LONG64 Now = (LONG64)KeQueryInterruptTime();
    ULONG Want = (DvfsBoosted() && Level < 2) ? gBoostMifMhz : MIF_LEAST_MHZ, Cmd[4] = { MIF_DOMAIN, 0, 0, 0 };

    if (gBoostMifMhz == 0 || gMifFails >= 5 || (gMifNow == 0 && Want == MIF_LEAST_MHZ)) {
        return;                     /* off, given up, or never raised: as the bootloader left it */
    }
    if (Want >= gMifNow || Level >= 2) {
        gMifLowerSince = 0;
    } else {
        if (gMifLowerSince == 0) {
            gMifLowerSince = Now;
        }
        if (Now - gMifLowerSince < (LONG64)MIF_DOWN_MS * 10000) {
            return;
        }
    }
    if (Want == gMifNow) {
        return;
    }
    Cmd[1] = Want * 1000;
    if (NT_SUCCESS(AcpmXfer(Ctx, DVFS_CHANNEL, Cmd))) {
        gMifNow = Want;
        gMifLowerSince = 0;
        if (++gMifSwitches <= 8 || gMifSwitches % 50 == 0) {
            TRACE("TMIF", Want, gMifSwitches);
        }
    } else if (++gMifFails >= 5) {
        TRACE("TMIX", Want, gMifFails);
    }
}

static VOID DvfsGovern(PDEVICE_CONTEXT Ctx, CLUSTER *C, LONG Share, ULONG Cap)
{
    ULONG Want = 0, Target;

    if (Share < 0) {
        return;
    }
    C->Share = Share;
    Target = (ULONG)C->Steps[C->NSteps - 1] * (ULONG)Share * 125 / 10000;
    if (DvfsBoosted() && Target < (ULONG)C->Steps[C->NSteps - 1] * gBoostShare / 100) {
        Target = (ULONG)C->Steps[C->NSteps - 1] * gBoostShare / 100;
    }
    while (Want < C->NSteps - 1 && C->Steps[Want] < Target) {
        Want++;
    }
    Want = Want > Cap ? Cap : Want;
    if (Want < C->Now && ++C->LowerWanted < 3 && C->Now <= Cap) {
        return;                     /* down only after three looks in a row (unless a cap demands it) */
    }
    C->LowerWanted = 0;
    if (Want == C->Now) {
        return;
    }
    if (DvfsSet(Ctx, C, C->Steps[Want])) {
        C->Now = Want;
        gChanges++;
        gFailsInARow = 0;
    } else {
        gDvfs[2]++;
        if (++gFailsInARow >= 10) {
            gDvfsOff = TRUE;
            TRACE("TDVX", 2, gDvfs[2]);
        }
    }
}

/* the first look: processors matched to clusters, the clocks as the bootloader left them, the first counts */
static VOID DvfsStart(PDEVICE_CONTEXT Ctx)
{
    ULONG i, N = KeQueryActiveProcessorCountEx(ALL_PROCESSOR_GROUPS), Read = 0;
    ULONG64 Cores = 0;
    LONG Share[NCLUSTERS], Avg[NCLUSTERS];

    gDvfsStarted = TRUE;
    gNCpus = N > MAXCPUS ? MAXCPUS : N;
    for (i = 0; i < gNCpus; i++) {
        KAFFINITY Old = KeSetSystemAffinityThreadEx((KAFFINITY)1 << i);
        ULONG Core = (ULONG)((ULONG64)_ReadStatusReg(WOA64_MPIDR_EL1) >> 8) & 0xff;

        KeRevertToUserAffinityThreadEx(Old);
        gCpuCluster[i] = (UCHAR)(Core < 4 ? 0 : Core < 8 ? 1 : 2);
        Cores |= (ULONG64)(Core & 0xf) << (4 * i);
    }
    TRACE("TCPU", Cores, gNCpus);
    for (i = 0; i < NCLUSTERS; i++) {
        CLUSTER *C = &gClusters[i];
        ULONG Was = DvfsGet(Ctx, C);

        if (Was != 0) {
            Read++;
        }
        for (C->Now = 0; C->Now < C->NSteps - 1 && C->Steps[C->Now] < Was; C->Now++) {
        }
    }
    TRACE("TDVS", DvfsPacked(), Read);
    if (Read != NCLUSTERS) {
        gDvfsOff = TRUE;            /* the firmware does not answer as expected: the clocks left alone */
        TRACE("TDVX", 1, Read);
        return;
    }
    gDvfs[0] = DvfsPacked();
    (VOID)DvfsLoad(Share, Avg);     /* the first counts */
}

/*
 * Bring-up: who keeps the processors busy. Two snapshots of SystemProcessInformation (looks 1200 and 1500, 30 s
 * apart); the three processes and the three threads with the most CPU time in between are traced: TTOP (image name's
 * first 8 characters, pid << 32 | ms), TTHR (start address, process id << 48 | thread id << 24 | ms).
 */
#define TOP_MAXT 2048
typedef struct { ULONG64 Key; LONG64 Time; } TOP_ENTRY;
static TOP_ENTRY *gTopProc, *gTopThr;
static ULONG gTopNProc, gTopNThr;
static ULONG64 gWhoKey[3];

static VOID DvfsTopScan(BOOLEAN Second)
{
    ULONG Len = 0, Size = 1024 * 1024, Off = 0;
    UCHAR *Buf;
    ULONG64 BestP[3] = { 0 }, BestPKey[3] = { 0 }, BestT[3] = { 0 }, BestTKey[3] = { 0 }, BestTAddr[3] = { 0 };
    ULONG64 BestPName[3] = { 0 };
    ULONG NP = 0, NT = 0, i, k;

    if (gTopProc == NULL) {
        gTopProc = (TOP_ENTRY *)ExAllocatePool2 (POOL_FLAG_NON_PAGED, sizeof(TOP_ENTRY) * 512, 'pT4W');
        gTopThr = (TOP_ENTRY *)ExAllocatePool2 (POOL_FLAG_NON_PAGED, sizeof(TOP_ENTRY) * TOP_MAXT, 'tT4W');
        if (gTopProc == NULL || gTopThr == NULL) {
            return;
        }
    }
    Buf = (UCHAR *)ExAllocatePool2 (POOL_FLAG_PAGED, Size, 'bT4W');
    if (Buf == NULL) {
        return;
    }
    if (!NT_SUCCESS(ZwQuerySystemInformation(5, Buf, Size, &Len))) {
        ExFreePoolWithTag(Buf, 'bT4W');
        TRACE("TTOX", Len, 0);
        return;
    }
    for (;;) {
        UCHAR *P = Buf + Off;
        ULONG Next = *(ULONG *)P, Threads = *(ULONG *)(P + 4);
        LONG64 PTime = *(LONG64 *)(P + 0x28) + *(LONG64 *)(P + 0x30);
        ULONG64 Pid = *(ULONG64 *)(P + 0x50), Name = 0, Delta = 0;
        USHORT NLen = *(USHORT *)(P + 0x38);
        WCHAR *NBuf = *(WCHAR **)(P + 0x40);

        for (i = 0; i < 8 && i < NLen / 2u && NBuf != NULL; i++) {
            Name |= (ULONG64)(UCHAR)NBuf[i] << (8 * i);
        }
        if (Pid == 0) {
            Name = 0x656c6449;          /* "Idle" */
        }
        if (!Second) {
            if (NP < 512) {
                gTopProc[NP].Key = Pid;
                gTopProc[NP++].Time = PTime;
            }
        } else if (Pid != 0) {
            for (k = 0; k < gTopNProc; k++) {
                if (gTopProc[k].Key == Pid) {
                    Delta = (ULONG64)(PTime - gTopProc[k].Time);
                    break;
                }
            }
            for (k = 0; k < 3; k++) {
                if (Delta > BestP[k]) {
                    ULONG m;
                    for (m = 2; m > k; m--) {
                        BestP[m] = BestP[m - 1]; BestPKey[m] = BestPKey[m - 1]; BestPName[m] = BestPName[m - 1];
                    }
                    BestP[k] = Delta; BestPKey[k] = Pid; BestPName[k] = Name;
                    break;
                }
            }
        }
        for (i = 0; i < Threads && (ULONG64)(P - Buf) + 0x100 + 0x50 * (i + 1) <= Len; i++) {
            UCHAR *T = P + 0x100 + 0x50 * i;
            LONG64 TTime = *(LONG64 *)T + *(LONG64 *)(T + 8);
            ULONG64 Tid = *(ULONG64 *)(T + 0x30), Key = (Pid << 32) | (Tid & 0xffffffff), TD = 0;

            if (!Second) {
                if (NT < TOP_MAXT) {
                    gTopThr[NT].Key = Key;
                    gTopThr[NT++].Time = TTime;
                }
                continue;
            }
            if (Pid == 0) {
                continue;
            }
            for (k = 0; k < gTopNThr; k++) {
                if (gTopThr[k].Key == Key) {
                    TD = (ULONG64)(TTime - gTopThr[k].Time);
                    break;
                }
            }
            for (k = 0; k < 3; k++) {
                if (TD > BestT[k]) {
                    ULONG m;
                    for (m = 2; m > k; m--) {
                        BestT[m] = BestT[m - 1]; BestTKey[m] = BestTKey[m - 1]; BestTAddr[m] = BestTAddr[m - 1];
                    }
                    BestT[k] = TD; BestTKey[k] = Key; BestTAddr[k] = *(ULONG64 *)(T + 0x20);
                    break;
                }
            }
        }
        if (Next == 0 || Off + Next >= Len) {
            break;
        }
        Off += Next;
    }
    ExFreePoolWithTag(Buf, 'bT4W');
    if (!Second) {
        gTopNProc = NP;
        gTopNThr = NT;
        return;
    }
    for (k = 0; k < 3; k++) {
        TRACE("TTOP", BestPName[k], (BestPKey[k] << 32) | (BestP[k] / 10000));
    }
    for (k = 0; k < 3; k++) {
        gWhoKey[k] = BestTKey[k];
    }
    for (k = 0; k < 3; k++) {
        TRACE("TTHR", BestTAddr[k], ((BestTKey[k] >> 32) << 48) | ((BestTKey[k] & 0xffffff) << 24) | (BestT[k] / 10000));
    }
}

/*
 * Bring-up: where the busiest threads run. For each of the three threads TTHR named: its user-mode context
 * (PsGetContextThread), then the pc, lr and up to four frame-chain return addresses resolved against the process'
 * loaded modules (PEB loader list, attached to the process): TWHO (module name's first 8 characters, thread id << 32 |
 * offset in the module; an address in no module: name 0, the address).
 */
NTKERNELAPI NTSTATUS PsGetContextThread(PETHREAD Thread, PCONTEXT Context, KPROCESSOR_MODE Mode);
NTKERNELAPI PVOID PsGetProcessPeb(PEPROCESS Process);
NTKERNELAPI PEPROCESS IoThreadToProcess(PETHREAD Thread);
NTKERNELAPI NTSTATUS PsLookupThreadByThreadId(HANDLE ThreadId, PETHREAD *Thread);
typedef struct { ULONG64 Opaque[8]; } WOA64_APC_STATE;     /* KAPC_STATE (0x30 bytes; ntifs.h) */
NTKERNELAPI VOID KeStackAttachProcess(PEPROCESS Process, WOA64_APC_STATE *ApcState);
NTKERNELAPI VOID KeUnstackDetachProcess(WOA64_APC_STATE *ApcState);

static VOID DvfsWhoAddr(ULONG64 Peb, ULONG64 Addr, ULONG64 Tid)
{
    ULONG64 Name = 0, Off = Addr;

    __try {
        ULONG64 Ldr, Head, E;
        ULONG n = 0;

        ProbeForRead((PVOID)(Peb + 0x18), 8, 1);
        Ldr = *(ULONG64 *)(Peb + 0x18);
        ProbeForRead((PVOID)(Ldr + 0x10), 16, 1);
        Head = Ldr + 0x10;
        for (E = *(ULONG64 *)Head; E != Head && n < 400; E = *(ULONG64 *)E, n++) {
            ULONG64 Base, Size;

            ProbeForRead((PVOID)E, 0x68, 1);
            Base = *(ULONG64 *)(E + 0x30);
            Size = *(ULONG *)(E + 0x40);
            if (Addr >= Base && Addr < Base + Size) {
                USHORT Len = *(USHORT *)(E + 0x58);
                WCHAR *Buf = *(WCHAR **)(E + 0x60);
                ULONG i;

                ProbeForRead(Buf, 16, 1);
                for (i = 0; i < 8 && i < Len / 2u; i++) {
                    Name |= (ULONG64)(UCHAR)Buf[i] << (8 * i);
                }
                Off = Addr - Base;
                break;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Name = 0x3f3f3f;
    }
    TRACE("TWHO", Name, (Tid << 32) | (Off & 0xffffffff));
}

static VOID DvfsWho(VOID)
{
    ULONG k, f;

    for (k = 0; k < 3; k++) {
        PETHREAD Thread;
        PEPROCESS Process;
        CONTEXT *C;
        WOA64_APC_STATE Apc;
        ULONG64 Peb, Fp, Tid = gWhoKey[k] & 0xffffffff;

        if (gWhoKey[k] == 0 || !NT_SUCCESS(PsLookupThreadByThreadId((HANDLE)(ULONG_PTR)Tid, &Thread))) {
            continue;
        }
        C = (CONTEXT *)ExAllocatePool2 (POOL_FLAG_NON_PAGED, sizeof(CONTEXT), 'cT4W');
        if (C != NULL) {
            RtlZeroMemory(C, sizeof(*C));
            C->ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
            NTSTATUS St = PsGetContextThread(Thread, C, KernelMode);

            if (NT_SUCCESS(St)) {
                Process = IoThreadToProcess(Thread);
                Peb = (ULONG64)PsGetProcessPeb(Process);
                KeStackAttachProcess(Process, &Apc);
                DvfsWhoAddr(Peb, C->Pc, Tid);
                DvfsWhoAddr(Peb, C->Lr, Tid);
                Fp = C->Fp;
                for (f = 0; f < 4 && Fp != 0 && (Fp & 7) == 0; f++) {
                    ULONG64 Ret = 0, Next = 0;

                    __try {
                        ProbeForRead((PVOID)Fp, 16, 8);
                        Next = *(ULONG64 *)Fp;
                        Ret = *(ULONG64 *)(Fp + 8);
                    } __except (EXCEPTION_EXECUTE_HANDLER) {
                        break;
                    }
                    DvfsWhoAddr(Peb, Ret, Tid);
                    if (Next <= Fp) {
                        break;
                    }
                    Fp = Next;
                }
                KeUnstackDetachProcess(&Apc);
            } else {
                TRACE("TWHX", Tid, (ULONG)St);
            }
            ExFreePoolWithTag(C, 'cT4W');
        }
        ObDereferenceObject(Thread);
    }
}

static VOID DvfsLook(PDEVICE_CONTEXT Ctx)
{
    static const LONG HotUp[3] = { 75, 85, 92 };
    LONG Share[NCLUSTERS], Avg[NCLUSTERS], Level;
    ULONG i;

    gHotLevel = DvfsLevel(Ctx->HottestC, gHotLevel, HotUp, 5);
    Level = gHotLevel;
    if (!DvfsLoad(Share, Avg)) {
        gDvfs[2]++;
        if (++gFailsInARow >= 10) {
            gDvfsOff = TRUE;
            TRACE("TDVX", 3, gDvfs[2]);
        }
        return;
    }
    for (i = 0; i < NCLUSTERS && !gDvfsOff; i++) {
        DvfsGovern(Ctx, &gClusters[i], Share[i], DvfsCap(&gClusters[i], i, Level));
    }
    if (!gDvfsOff) {
        DvfsMif(Ctx, Level);
    }
    ExAcquireFastMutex(&Ctx->CtlLock);
    for (i = 0; i < NCLUSTERS; i++) {
        if (Avg[i] >= 0) {
            W64tPowerLook((int)i, (int)(gClusters[i].NSteps - 1 - gClusters[i].Now), Avg[i]);
        }
    }
    W64tLookDone();
    ExReleaseFastMutex(&Ctx->CtlLock);
    gLooks++;
    gDvfs[0] = DvfsPacked();
    gDvfs[1] = gChanges;
    gDvfs[3] = (ULONG64)Level;
    gDvfs[4] = gLooks;
    if (gLooks == 1200 || gLooks == 1500) {
        DvfsTopScan(gLooks == 1500);
    }
    if (gLooks == 1501) {
        DvfsWho();
    }
    if (gLooks == 5 || gLooks == 300 || gLooks == 600 || gLooks == 900 || gLooks == 1500) {
        DvfsOthers(Ctx);
    }
    if (gLooks == 50 || gLooks == 1500) {
        TRACE("TDVR", gRawA, gRawB);   /* cpu 0 busy<<32 | clock, cpu 8 busy<<32 | idle total; 100 ns, 500 ms */
    }
    if ((gLooks == 10 || gLooks % 200 == 0) && gDvfsTraces < 13) {
        gDvfsTraces++;
        TRACE("TDVF", gDvfs[0], ((ULONG64)gChanges << 32) | ((ULONG64)(UCHAR)(Level | (DvfsBoosted() ? 8 : 0) |
              (W64tMaxSeverity(0) << 4)) << 24) |
              ((ULONG64)(UCHAR)gClusters[0].Share << 16) | ((ULONG64)(UCHAR)gClusters[1].Share << 8) |
              (UCHAR)gClusters[2].Share);
    }
}

VOID DvfsTick(WDFTIMER Timer)
{
    PDEVICE_CONTEXT Ctx = GetContext(WdfTimerGetParentObject(Timer));

    if (Ctx->Stopping) {
        if (!Ctx->DvfsFloored && gDvfsStarted && !gDvfsOff) {
            ULONG i;

            Ctx->DvfsFloored = TRUE;
            for (i = 0; i < NCLUSTERS; i++) {
                if (DvfsSet(Ctx, &gClusters[i], gClusters[i].Steps[0])) {
                    gClusters[i].Now = 0;
                }
            }
            if (gMifNow > MIF_LEAST_MHZ) {
                ULONG Cmd[4] = { MIF_DOMAIN, MIF_LEAST_MHZ * 1000, 0, 0 };

                (VOID)AcpmXfer(Ctx, DVFS_CHANNEL, Cmd);
                gMifNow = MIF_LEAST_MHZ;
            }
            gDvfs[0] = DvfsPacked();
            TRACE("TDVZ", gDvfs[0], 0);
        }
        return;                     /* not re-armed: the clocks stay at their lowest */
    }
    if (!gDvfsStarted) {
        DvfsStart(Ctx);
    } else if (!gDvfsOff) {
        DvfsLook(Ctx);
    }
    if (!gDvfsOff) {
        WdfTimerStart(Timer, WDF_REL_TIMEOUT_IN_MS(DVFS_PERIOD_MS));
    }
}

NTSTATUS ThermPrepareHardware(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated)
{
    PDEVICE_CONTEXT Ctx = GetContext(Device);
    PHYSICAL_ADDRESS Pa;

    UNREFERENCED_PARAMETER(Raw);
    UNREFERENCED_PARAMETER(Translated);
    Pa.QuadPart = ACPM_MBOX_PHYS;
    Ctx->Mbox = (volatile UCHAR *)MmMapIoSpace(Pa, ACPM_MBOX_SIZE, MmNonCached);
    Pa.QuadPart = ACPM_SRAM_PHYS;
    Ctx->Sram = (volatile UCHAR *)MmMapIoSpace(Pa, ACPM_SRAM_SIZE, MmNonCached);
    TRACE("TMAP", Ctx->Mbox != NULL, Ctx->Sram != NULL);
    if (Ctx->Mbox == NULL || Ctx->Sram == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    TRACE("TCHN", SramRd(Ctx, ACPM_INITDATA + SHMEM_NUM_CHANS), SramRd(Ctx, ACPM_INITDATA + SHMEM_CHANS));
    if (Ctx->ChargeCb == NULL) {
        UNICODE_STRING Name;
        OBJECT_ATTRIBUTES Oa;
        NTSTATUS Status;

        /* permanent, or the name goes with ExCreateCallback's handle and Woa64Battery opens an object of its own (r85) */
        RtlInitUnicodeString(&Name, L"\\Callback\\Woa64Charge");
        InitializeObjectAttributes(&Oa, &Name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE | OBJ_PERMANENT, NULL, NULL);
        Status = ExCreateCallback(&Ctx->ChargeCb, &Oa, TRUE, TRUE);
        if (!NT_SUCCESS(Status)) {
            Ctx->ChargeCb = NULL;
        } else {
            Ctx->StopCbReg = ExRegisterCallback(Ctx->ChargeCb, StopMsg, Ctx);
        }
        TRACE("TCBK", ((ULONG64)(ULONG)Status << 32) | (ULONG)gTestShiftMc, (ULONG_PTR)Ctx->ChargeCb);
    }
    if (Ctx->BoostCb == NULL) {
        UNICODE_STRING Name;
        OBJECT_ATTRIBUTES Oa;
        NTSTATUS Status;

        /* (permanent for the same reason; whichever driver comes first makes it) */
        RtlInitUnicodeString(&Name, L"\\Callback\\Woa64Boost");
        InitializeObjectAttributes(&Oa, &Name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE | OBJ_PERMANENT, NULL, NULL);
        Status = ExCreateCallback(&Ctx->BoostCb, &Oa, TRUE, TRUE);
        if (!NT_SUCCESS(Status)) {
            Ctx->BoostCb = NULL;
        } else {
            Ctx->BoostCbReg = ExRegisterCallback(Ctx->BoostCb, BoostMsg, Ctx);
        }
        TRACE("TBCB", ((ULONG64)(ULONG)Status << 32) | gBoostShare, (ULONG_PTR)Ctx->BoostCbReg);
    }
    return STATUS_SUCCESS;
}

NTSTATUS ThermReleaseHardware(WDFDEVICE Device, WDFCMRESLIST Translated)
{
    PDEVICE_CONTEXT Ctx = GetContext(Device);

    UNREFERENCED_PARAMETER(Translated);
    if (Ctx->StopCbReg != NULL) {
        ExUnregisterCallback(Ctx->StopCbReg);
        Ctx->StopCbReg = NULL;
    }
    if (Ctx->BoostCbReg != NULL) {
        ExUnregisterCallback(Ctx->BoostCbReg);
        Ctx->BoostCbReg = NULL;
    }
    if (Ctx->BoostCb != NULL) {
        ObDereferenceObject(Ctx->BoostCb);
        Ctx->BoostCb = NULL;
    }
    if (Ctx->ChargeCb != NULL) {
        ObDereferenceObject(Ctx->ChargeCb);
        Ctx->ChargeCb = NULL;
    }
    if (Ctx->Mbox != NULL) {
        MmUnmapIoSpace((PVOID)Ctx->Mbox, ACPM_MBOX_SIZE);
        Ctx->Mbox = NULL;
    }
    if (Ctx->Sram != NULL) {
        MmUnmapIoSpace((PVOID)Ctx->Sram, ACPM_SRAM_SIZE);
        Ctx->Sram = NULL;
    }
    return STATUS_SUCCESS;
}

NTSTATUS ThermD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Previous)
{
    UNREFERENCED_PARAMETER(Previous);
    WdfTimerStart(GetContext(Device)->Timer, WDF_REL_TIMEOUT_IN_MS(POLL_MS));
    WdfTimerStart(GetContext(Device)->DvfsTimer, WDF_REL_TIMEOUT_IN_MS(POLL_MS + 500));
    return STATUS_SUCCESS;
}

NTSTATUS ThermD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Target)
{
    UNREFERENCED_PARAMETER(Target);
    WdfTimerStop(GetContext(Device)->DvfsTimer, TRUE);
    WdfTimerStop(GetContext(Device)->Timer, TRUE);
    return STATUS_SUCCESS;
}

NTSTATUS ThermDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT Init)
{
    WDF_PNPPOWER_EVENT_CALLBACKS Pnp;
    WDF_OBJECT_ATTRIBUTES Attributes;
    WDF_TIMER_CONFIG TimerConfig;
    WDFDEVICE Device;
    PDEVICE_CONTEXT Ctx;
    NTSTATUS Status;

    UNREFERENCED_PARAMETER(Driver);
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&Pnp);
    Pnp.EvtDevicePrepareHardware = ThermPrepareHardware;
    Pnp.EvtDeviceReleaseHardware = ThermReleaseHardware;
    Pnp.EvtDeviceD0Entry = ThermD0Entry;
    Pnp.EvtDeviceD0Exit = ThermD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &Pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attributes, DEVICE_CONTEXT);
    Status = WdfDeviceCreate(&Init, &Attributes, &Device);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Ctx = GetContext(Device);
    ExInitializeFastMutex(&Ctx->AcpmLock);
    ExInitializeFastMutex(&Ctx->CtlLock);

    /* one-shot, re-armed by each tick; passive level (ACPM's polling stalls for up to 100 ms) */
    WDF_TIMER_CONFIG_INIT(&TimerConfig, ThermTick);
    TimerConfig.TolerableDelay = 200;
    WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
    Attributes.ParentObject = Device;
    Attributes.ExecutionLevel = WdfExecutionLevelPassive;
    Status = WdfTimerCreate(&TimerConfig, &Attributes, &Ctx->Timer);
    if (NT_SUCCESS(Status)) {
        WDF_TIMER_CONFIG_INIT(&TimerConfig, DvfsTick);
        TimerConfig.TolerableDelay = 20;
        Status = WdfTimerCreate(&TimerConfig, &Attributes, &Ctx->DvfsTimer);
    }
    TRACE("TADD", Status, 0);
    return Status;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG Config;
    WDFDRIVER Driver;
    WDFKEY Key;
    ULONG Value = 0;
    NTSTATUS Status;
    DECLARE_CONST_UNICODE_STRING(Name, L"MonitorTrace");
    DECLARE_CONST_UNICODE_STRING(Shift, L"TestShiftC");
    DECLARE_CONST_UNICODE_STRING(Boost, L"BoostShare");
    DECLARE_CONST_UNICODE_STRING(BoostMif, L"BoostMifMhz");

    WDF_DRIVER_CONFIG_INIT(&Config, ThermDeviceAdd);
    Status = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &Config, &Driver);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(Driver, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &Key))) {
        if (NT_SUCCESS(WdfRegistryQueryULong(Key, &Name, &Value))) {
            gTrace = Value == 1;
        }
        Value = 0;
        if (NT_SUCCESS(WdfRegistryQueryULong(Key, &Shift, &Value)) && Value <= 30) {
            gTestShiftMc = (LONG)Value * 1000;      /* only ever hotter than real: never hides heat */
        }
        if (NT_SUCCESS(WdfRegistryQueryULong(Key, &Boost, &Value)) && Value <= 100) {
            gBoostShare = Value;
        }
        Value = 0;
        if (NT_SUCCESS(WdfRegistryQueryULong(Key, &BoostMif, &Value)) &&
            (Value == 0 || (Value >= MIF_LEAST_MHZ && Value <= MIF_TOP_MHZ))) {
            gBoostMifMhz = Value;
        }
        WdfRegistryClose(Key);
    }
    TRACE("TDRV", 0, 0);
    return STATUS_SUCCESS;
}

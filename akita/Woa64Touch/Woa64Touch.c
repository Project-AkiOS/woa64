/*
 * Woa64Touch: the Pixel 8a's (akita) touch screen -- a Goodix GT9895 (Goodix's Berlin family) on the SPI controller at
 * 0x111D0000 (USI2 of zuma's HSI0 block) -- as a HID touch screen for Windows (KMDF, Virtual HID Framework).
 *
 * A port of AkIOS' hakios.akita_touch.c and hakios.akita_acpm.c, which work on this phone:
 *   - the chip's supplies through Google's power firmware (ACPM, PMIC channel 2): S2MPG14 LDO4M (AVDD, 3.0 V) and
 *     LDO25M (DVDD, 1.8 V), the reset pin (gpp21-2) low around it, then high; when both are on already (a cold boot:
 *     the bootloader, or a forced reset out of Windows) the reset pin is made an output and pulsed;
 *   - USI2's clock (CMU_HSI0: mux to the 24.576 MHz crystal, divider 1, gates held on), the USI block in SPI mode, the
 *     controller (Samsung s3c64xx: polled, 8-bit, mode 0, chip select by hand);
 *   - the Goodix protocol: the chip's description (where its touch report is, how long a finger's record is), the
 *     report read when the interrupt line (gpn0-0, low while a report waits) is low, or every 80 ms anyway.
 * The chip keeps its firmware in its own flash: nothing is loaded. No interrupt is used: a thread looks at the line.
 *
 * ACPI\AKWP0004's memory resources, in this order: the SPI controller, CMU_HSI0 (from its muxes, 0x11001000),
 * sysreg_hsi0 (0x11021000), the gpn0 pin bank (0x15060000), the gpp21 pin bank's controller (0x10C40000), ACPM's
 * mailbox (0x15110000) and ACPM's SRAM (0x15700000).
 *
 * Windows gets a touch screen digitizer of five contacts. Woa64Display shows Windows' 1440 x 3200 desktop reduced to
 * the whole 1080 x 2400 panel, so a touch's panel position maps straight onto the desktop (until r51 the picture was
 * 1080 x 1920 between bands of 240 lines, PICTURE_TOP/PICTURE_HEIGHT below).
 * The digitizer's physical size (6.40 x 14.20 cm) must match Woa64Display's EDID: with r50's taller desktop it
 * still said 11.30 cm and Windows accepted every report but routed none to the screen.
 * Parameters\Flip: 1 mirrors left-right, 2 top-bottom.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <ntddk.h>
#include <wdf.h>
#include <vhf.h>
NTSYSAPI NTSTATUS NTAPI ZwWaitForSingleObject(HANDLE Handle, BOOLEAN Alertable, PLARGE_INTEGER Timeout);

/* ---- bring-up tracing ---------------------------------------------------------------------------------------------- */

/*
 * With Parameters\MonitorTrace = 1 each step is reported to the EL2 monitor (HVC #0x415A). Never set it without that
 * monitor: HVC is undefined at EL1 when nothing runs at EL2.
 */
extern void Woa64TouchHvcTrace(ULONG Tag, ULONG64 A, ULONG64 B);
static BOOLEAN gTrace;
static ULONG gFlip;
#define TAG4(s) ((ULONG)(s)[0] | ((ULONG)(s)[1] << 8) | ((ULONG)(s)[2] << 16) | ((ULONG)(s)[3] << 24))
#define TRACE(t, a, b) do { if (gTrace) Woa64TouchHvcTrace(TAG4(t), (ULONG64)(a), (ULONG64)(b)); } while (0)

/* ---- the hardware -------------------------------------------------------------------------------------------------- */

enum { R_SPI, R_CMU, R_SYSREG, R_PIN_INT, R_PIN_RESET, R_MBOX, R_SRAM, R_COUNT };
static const SIZE_T gRegionSize[R_COUNT] = { 0x100, 0x2000, 0x1000, 0x1000, 0x1000, 0x1000, 0x58000 };

#define CMU_MUX_USI2            0x01c
#define CMU_DIV_USI2            0x81c
#define CMU_GATE_RSTNSYNC_USI2  0x10bc
#define CMU_GATE_IPCLK_USI2     0x10fc
#define CMU_GATE_PCLK_USI2      0x1100
#define CMU_GATE_USI2           0x1120
#define CMU_GATE_ON             0x00300000      /* MANUAL and CG_VAL: held on */
#define SYSREG_USI2_MODE        0x01c
#define USI_MODE_SPI            0x2
#define PIN_RESET_CON           0x40            /* gpp21 */
#define PIN_RESET_DAT           0x44
#define PIN_RESET_BIT           2

/* s3c64xx SPI */
#define CH_CFG                  0x00
#define MODE_CFG                0x08
#define CS_REG                  0x0c
#define INT_EN                  0x10
#define STATUS                  0x14
#define TX_DATA                 0x18
#define RX_DATA                 0x1c
#define PACKET_CNT              0x20
#define PENDING_CLR             0x24
#define SWAP_CFG                0x28
#define USI_CON                 0xc4
#define USI_OPTION              0xc8
#define CH_TXCH_ON              (1u << 0)
#define CH_RXCH_ON              (1u << 1)
#define CH_SW_RST               (1u << 5)
#define CS_INACTIVE             (1u << 0)
#define PACKET_CNT_EN           (1u << 16)
#define USI_CON_RESET           (1u << 0)
#define USI_OPTION_CLKREQ_ON    (1u << 1)
#define USI_OPTION_CLKSTOP_ON   (1u << 2)
#define RX_LVL(s)               (((s) >> 15) & 0x7f)
#define FIFO_INFLIGHT           32

/* ACPM */
#define ACPM_INITDATA           0xa000
#define MBOX_INTGR1             0x40
#define SHMEM_CHANS             0x08
#define SHMEM_NUM_CHANS         0x18
#define CHAN_RX_REAR            0x10
#define CHAN_RX_FRONT           0x14
#define CHAN_RX_BASE            0x18
#define CHAN_TX_REAR            0x28
#define CHAN_TX_FRONT           0x2c
#define CHAN_TX_BASE            0x30
#define CHAN_QLEN               0x34
#define CHAN_MLEN               0x38
#define CHAN_SIZE               0x48
#define SEQNUM_SHIFT            16
#define SEQNUM_MASK             (0x3fu << SEQNUM_SHIFT)
#define ACPM_POLL_US            100000
#define PMIC_CHANNEL            2
#define PMIC_MAIN               0
#define PMIC_REGULATORS         1
#define S2MPG14_L4M_CTRL        0x2e
#define S2MPG14_L25M_CTRL       0x43
#define LDO_ON                  0x80
#define L4M_3V0                 0x30

/* Goodix Berlin */
#define GOODIX_FW_VERSION       0x10014
#define GOODIX_IC_INFO          0x10070
#define GOODIX_MAX_READ         1024
#define GOODIX_MAX_TOUCHES      10
#define GOODIX_HEADER           8
#define GOODIX_STATUS_TOUCH     0x80
#define GOODIX_STATUS_REQUEST   0x40
#define GOODIX_REQUEST_RESET    3

/* the HID side */
#define HID_CONTACTS            5
#define HID_LOGICAL_MAX         32767
#define PANEL_HEIGHT            2400            /* the panel's lines, and the picture's place on it (Woa64Display) */
#define PICTURE_TOP             0
#define PICTURE_HEIGHT          2400

typedef struct _DEVICE_CONTEXT {
    volatile UCHAR *Reg[R_COUNT];
    VHFHANDLE       Vhf;
    PKTHREAD        Thread;
    KEVENT          Stop;
    BOOLEAN         TimerResolutionSet;
    ULONG           Seqnum;
    ULONG           TouchAddress, PointLength, CommandAddress, MaxX, MaxY;
    UCHAR           Tx[8 + GOODIX_MAX_READ], Rx[8 + GOODIX_MAX_READ];
    UCHAR           Info[GOODIX_MAX_READ];
    UCHAR           Report[GOODIX_HEADER + 32 * GOODIX_MAX_TOUCHES + 2];
    struct { BOOLEAN Down, Seen; USHORT X, Y; } Contact[GOODIX_MAX_TOUCHES];
    UCHAR           HidReport[1 + 6 * HID_CONTACTS + 2 + 1];    /* id, contacts, scan time, count */
    ULONG           Polls, Reports, Bad;
    ULONG           ReadFails, BadRun;      /* in a row: the chip's health */
    ULONG64         LastTouch;              /* when the last valid touch report came (us) */
    ULONG64         ScanStart;
    KSPIN_LOCK      HidLock;                /* the queue below and Ready */
    BOOLEAN         Ready;                  /* hidclass has a read posted (EvtVhfReadyForNextReadReport) */
    ULONG           QHead, QCount;
    UCHAR           Queue[32][1 + 6 * HID_CONTACTS + 2 + 1];
    ULONG           Reads, Submitted, Queued, Dropped;
    UCHAR           LiftSource;             /* why the next contact-up happens (TUP's second value) */
} DEVICE_CONTEXT, *PDEVICE_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEVICE_CONTEXT, GetContext)

static ULONG Rd(PDEVICE_CONTEXT Ctx, int R, ULONG Off)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(Ctx->Reg[R] + Off));
}

static VOID Wr(PDEVICE_CONTEXT Ctx, int R, ULONG Off, ULONG V)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->Reg[R] + Off), V);
}

static VOID SleepMs(ULONG Ms)
{
    LARGE_INTEGER T;

    T.QuadPart = -(LONGLONG)Ms * 10000;
    KeDelayExecutionThread(KernelMode, FALSE, &T);
}

static ULONG64 MicrosNow(VOID)
{
    LARGE_INTEGER F, C = KeQueryPerformanceCounter(&F);

    return (ULONG64)C.QuadPart * 1000000 / (ULONG64)F.QuadPart;
}

/* ---- ACPM: the PMIC through Google's power firmware ------------------------------------------------------------------ */

static BOOLEAN InSram(ULONG Offset, ULONG Size)
{
    return Offset < gRegionSize[R_SRAM] && Size <= gRegionSize[R_SRAM] - Offset;
}

static ULONG SramRd(PDEVICE_CONTEXT Ctx, ULONG Off) { return Rd(Ctx, R_SRAM, Off); }
static VOID SramWr(PDEVICE_CONTEXT Ctx, ULONG Off, ULONG V) { Wr(Ctx, R_SRAM, Off, V); }

/* a request of four words into the channel's queue, the doorbell, the answer of the same sequence number polled for */
static NTSTATUS AcpmXfer(PDEVICE_CONTEXT Ctx, ULONG Channel, ULONG Cmd[4])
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
    Wr(Ctx, R_MBOX, MBOX_INTGR1, 1u << Channel);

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

/* a PMIC register: word 0 bus (15:12), block (11:8), register (7:0); word 1 function (0 read, 1 write), value, mask */
static NTSTATUS PmicXfer(PDEVICE_CONTEXT Ctx, BOOLEAN Write, ULONG Reg, UCHAR *Value)
{
    ULONG Cmd[4] = { 0, 0, 0, 0 };
    NTSTATUS Status;

    Cmd[0] = (PMIC_MAIN << 12) | (PMIC_REGULATORS << 8) | (Reg & 0xff);
    Cmd[1] = (Write ? 1u : 0u) | ((ULONG)*Value << 8) | (0xffu << 16);
    if (!PmicLock()) {
        return STATUS_DEVICE_BUSY;
    }
    Status = AcpmXfer(Ctx, PMIC_CHANNEL, Cmd);
    PmicUnlock();
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    if ((Cmd[1] >> 24) != 0) {
        return STATUS_IO_DEVICE_ERROR;
    }
    if (!Write) {
        *Value = (UCHAR)(Cmd[1] >> 8);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS PmicUpdate(PDEVICE_CONTEXT Ctx, ULONG Reg, UCHAR Mask, UCHAR Value)
{
    UCHAR Now = 0, Want;
    NTSTATUS Status = PmicXfer(Ctx, FALSE, Reg, &Now);

    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Want = (UCHAR)((Now & ~Mask) | (Value & Mask));
    return Want == Now ? STATUS_SUCCESS : PmicXfer(Ctx, TRUE, Reg, &Want);
}

/*
 * The reset pin as an output (CON 1), driven low first so making it an output cannot glitch the chip out of reset.
 * Android leaves it an output; after a cold boot (the bootloader alone) it is still an input, the line undriven and the
 * chip silent. Returns whether it was not an output yet.
 */
static BOOLEAN ResetPinOutput(PDEVICE_CONTEXT Ctx)
{
    ULONG Con = Rd(Ctx, R_PIN_RESET, PIN_RESET_CON);

    if (((Con >> (4 * PIN_RESET_BIT)) & 0xf) == 1) {
        return FALSE;
    }
    Wr(Ctx, R_PIN_RESET, PIN_RESET_DAT, Rd(Ctx, R_PIN_RESET, PIN_RESET_DAT) & ~(1u << PIN_RESET_BIT));
    Wr(Ctx, R_PIN_RESET, PIN_RESET_CON, (Con & ~(0xfu << (4 * PIN_RESET_BIT))) | (1u << (4 * PIN_RESET_BIT)));
    return TRUE;
}

static VOID TouchPower(PDEVICE_CONTEXT Ctx)
{
    UCHAR Avdd = 0, Dvdd = 0;
    NTSTATUS Status;

    if (!NT_SUCCESS(PmicXfer(Ctx, FALSE, S2MPG14_L4M_CTRL, &Avdd)) ||
        !NT_SUCCESS(PmicXfer(Ctx, FALSE, S2MPG14_L25M_CTRL, &Dvdd))) {
        TRACE("TPWX", 0, 0);            /* the PMIC could not be read: the chip's power left as it is */
        if (ResetPinOutput(Ctx)) {      /* still: an undriven reset line keeps the chip silent */
            SleepMs(2);
            Wr(Ctx, R_PIN_RESET, PIN_RESET_DAT, Rd(Ctx, R_PIN_RESET, PIN_RESET_DAT) | (1u << PIN_RESET_BIT));
            SleepMs(100);
        }
        return;
    }
    if (Avdd & Dvdd & LDO_ON) {
        /* powered already (the bootloader after a cold boot, a warm restart): the same full cycle as from off, so
         * every start is alike (a cold boot only pulsed reset and touch worked; warm from Android it powered on
         * from off): reset low, both supplies off, 50 ms */
        (void)ResetPinOutput(Ctx);
        Wr(Ctx, R_PIN_RESET, PIN_RESET_DAT, Rd(Ctx, R_PIN_RESET, PIN_RESET_DAT) & ~(1u << PIN_RESET_BIT));
        (void)PmicUpdate(Ctx, S2MPG14_L25M_CTRL, LDO_ON, 0);
        (void)PmicUpdate(Ctx, S2MPG14_L4M_CTRL, LDO_ON, 0);
        SleepMs(50);
        TRACE("TPWO", Avdd, Dvdd);
    }
    if (!ResetPinOutput(Ctx)) {
        Wr(Ctx, R_PIN_RESET, PIN_RESET_DAT, Rd(Ctx, R_PIN_RESET, PIN_RESET_DAT) & ~(1u << PIN_RESET_BIT));
    }
    Status = PmicUpdate(Ctx, S2MPG14_L4M_CTRL, 0x3f, L4M_3V0);
    if (NT_SUCCESS(Status)) {
        Status = PmicUpdate(Ctx, S2MPG14_L4M_CTRL, LDO_ON, LDO_ON);
    }
    if (NT_SUCCESS(Status)) {
        Status = PmicUpdate(Ctx, S2MPG14_L25M_CTRL, LDO_ON, LDO_ON);
    }
    SleepMs(5);
    Wr(Ctx, R_PIN_RESET, PIN_RESET_DAT, Rd(Ctx, R_PIN_RESET, PIN_RESET_DAT) | (1u << PIN_RESET_BIT));
    TRACE("TPWR", Status, ((ULONG64)Avdd << 8) | Dvdd);
    SleepMs(200);                       /* the chip's own start */
}

static VOID TouchReset(PDEVICE_CONTEXT Ctx)
{
    (void)ResetPinOutput(Ctx);
    Wr(Ctx, R_PIN_RESET, PIN_RESET_DAT, Rd(Ctx, R_PIN_RESET, PIN_RESET_DAT) & ~(1u << PIN_RESET_BIT));
    SleepMs(2);
    Wr(Ctx, R_PIN_RESET, PIN_RESET_DAT, Rd(Ctx, R_PIN_RESET, PIN_RESET_DAT) | (1u << PIN_RESET_BIT));
    SleepMs(100);
}

/* ---- the SPI controller ---------------------------------------------------------------------------------------------- */

static VOID SpiClockOn(PDEVICE_CONTEXT Ctx)
{
    Wr(Ctx, R_CMU, CMU_GATE_PCLK_USI2, CMU_GATE_ON);
    Wr(Ctx, R_CMU, CMU_GATE_RSTNSYNC_USI2, CMU_GATE_ON);
    Wr(Ctx, R_CMU, CMU_GATE_USI2, CMU_GATE_ON);
    Wr(Ctx, R_CMU, CMU_MUX_USI2, 1);
    Wr(Ctx, R_CMU, CMU_DIV_USI2, 0);
    Wr(Ctx, R_CMU, CMU_GATE_IPCLK_USI2, CMU_GATE_ON);
}

static BOOLEAN SpiInit(PDEVICE_CONTEXT Ctx)
{
    ULONG V;

    Wr(Ctx, R_SYSREG, SYSREG_USI2_MODE, USI_MODE_SPI);
    Wr(Ctx, R_SPI, USI_CON, Rd(Ctx, R_SPI, USI_CON) & ~USI_CON_RESET);
    KeStallExecutionProcessor(10);
    V = Rd(Ctx, R_SPI, USI_OPTION);
    Wr(Ctx, R_SPI, USI_OPTION, (V & ~USI_OPTION_CLKSTOP_ON) | USI_OPTION_CLKREQ_ON);

    Wr(Ctx, R_SPI, CH_CFG, CH_SW_RST);
    KeStallExecutionProcessor(10);
    Wr(Ctx, R_SPI, CH_CFG, 0);
    Wr(Ctx, R_SPI, MODE_CFG, 0);
    Wr(Ctx, R_SPI, CS_REG, CS_INACTIVE);
    Wr(Ctx, R_SPI, INT_EN, 0);
    Wr(Ctx, R_SPI, SWAP_CFG, 0);
    Wr(Ctx, R_SPI, PENDING_CLR, 0x1f);
    Wr(Ctx, R_SPI, PENDING_CLR, 0);

    /* the controller keeps what is written only with its bus clock running */
    Wr(Ctx, R_SPI, MODE_CFG, 0x55u << 5);
    V = Rd(Ctx, R_SPI, MODE_CFG);
    Wr(Ctx, R_SPI, MODE_CFG, 0);
    return V == 0x55u << 5;
}

static BOOLEAN SpiTransfer(PDEVICE_CONTEXT Ctx, const UCHAR *Tx, UCHAR *Rx, ULONG Length)
{
    ULONG Sent = 0, Got = 0, N;
    ULONG64 Start = MicrosNow();
    BOOLEAN Ok = TRUE;

    Wr(Ctx, R_SPI, CH_CFG, CH_SW_RST);
    Wr(Ctx, R_SPI, CH_CFG, 0);
    Wr(Ctx, R_SPI, PACKET_CNT, (Length & 0xffff) | PACKET_CNT_EN);
    Wr(Ctx, R_SPI, CH_CFG, CH_TXCH_ON | CH_RXCH_ON);
    Wr(Ctx, R_SPI, CS_REG, 0);
    while (Got < Length) {
        while (Sent < Length && Sent - Got < FIFO_INFLIGHT) {
            Wr(Ctx, R_SPI, TX_DATA, Tx != NULL ? Tx[Sent] : 0);
            Sent++;
        }
        for (N = RX_LVL(Rd(Ctx, R_SPI, STATUS)); N > 0 && Got < Length; N--) {
            UCHAR B = (UCHAR)Rd(Ctx, R_SPI, RX_DATA);

            if (Rx != NULL) {
                Rx[Got] = B;
            }
            Got++;
        }
        if (MicrosNow() - Start > 20000) {
            Ok = FALSE;
            break;
        }
    }
    Wr(Ctx, R_SPI, CS_REG, CS_INACTIVE);
    Wr(Ctx, R_SPI, CH_CFG, 0);
    Wr(Ctx, R_SPI, PACKET_CNT, 0);
    return Ok;
}

/* ---- the Goodix Berlin protocol -------------------------------------------------------------------------------------- */

static BOOLEAN GoodixRead(PDEVICE_CONTEXT Ctx, ULONG Address, UCHAR *Data, ULONG Length)
{
    if (Length > GOODIX_MAX_READ) {
        return FALSE;
    }
    Ctx->Tx[0] = 0xf1;
    Ctx->Tx[1] = (UCHAR)(Address >> 24);
    Ctx->Tx[2] = (UCHAR)(Address >> 16);
    Ctx->Tx[3] = (UCHAR)(Address >> 8);
    Ctx->Tx[4] = (UCHAR)Address;
    Ctx->Tx[5] = Ctx->Tx[6] = Ctx->Tx[7] = 0xff;
    RtlZeroMemory(Ctx->Tx + 8, Length);
    if (!SpiTransfer(Ctx, Ctx->Tx, Ctx->Rx, 8 + Length)) {
        return FALSE;
    }
    RtlCopyMemory(Data, Ctx->Rx + 8, Length);
    return TRUE;
}

static BOOLEAN GoodixWrite(PDEVICE_CONTEXT Ctx, ULONG Address, const UCHAR *Data, ULONG Length)
{
    if (Length > GOODIX_MAX_READ) {
        return FALSE;
    }
    Ctx->Tx[0] = 0xf0;
    Ctx->Tx[1] = (UCHAR)(Address >> 24);
    Ctx->Tx[2] = (UCHAR)(Address >> 16);
    Ctx->Tx[3] = (UCHAR)(Address >> 8);
    Ctx->Tx[4] = (UCHAR)Address;
    RtlCopyMemory(Ctx->Tx + 5, Data, Length);
    return SpiTransfer(Ctx, Ctx->Tx, NULL, 5 + Length);
}

/* the chip's blocks end in the 16-bit sum of their bytes; all zeros or all ones is no answer at all */
static BOOLEAN ChecksumOk(const UCHAR *Data, ULONG Length)
{
    ULONG Sum = 0, i;
    BOOLEAN Blank = TRUE;

    if (Length < 3) {
        return FALSE;
    }
    for (i = 0; i < Length - 2; i++) {
        Sum += Data[i];
        Blank = Blank && (Data[i] == 0 || Data[i] == 0xff);
    }
    return !Blank && (USHORT)Sum == (USHORT)(Data[Length - 2] | (Data[Length - 1] << 8));
}

static USHORT Le16(const UCHAR *P) { return (USHORT)(P[0] | (P[1] << 8)); }
static ULONG Le32(const UCHAR *P) { return P[0] | (P[1] << 8) | (P[2] << 16) | ((ULONG)P[3] << 24); }

static BOOLEAN GoodixProbe(PDEVICE_CONTEXT Ctx)
{
    UCHAR Version[28];
    ULONG Length, Offset;
    int i;

    if (!GoodixRead(Ctx, GOODIX_FW_VERSION, Version, sizeof(Version))) {
        TRACE("TPRX", 0, 0);            /* the SPI transfer did not complete */
        return FALSE;
    }
    if (!ChecksumOk(Version, sizeof(Version))) {
        TRACE("TPRV", Le32(Version), Le32(Version + 24));
        return FALSE;
    }
    TRACE("TCHP", Le32(Version), Le32(Version + 18));   /* "BERL", firmware version */
    if (!GoodixRead(Ctx, GOODIX_IC_INFO, Ctx->Info, 2)) {
        return FALSE;
    }
    Length = Le16(Ctx->Info);
    if (Length < 40 || Length >= GOODIX_MAX_READ || !GoodixRead(Ctx, GOODIX_IC_INFO, Ctx->Info, Length) ||
        !ChecksumOk(Ctx->Info, Length)) {
        TRACE("TPRI", Length, 0);
        return FALSE;
    }
    /* the length, the version (16 bytes), the features (10), four counts, then five lists of 16-bit numbers */
    Offset = 2 + 16 + 10 + 4;
    for (i = 0; i < 5; i++) {
        if (Offset >= Length) {
            return FALSE;
        }
        Offset += 1 + 2u * Ctx->Info[Offset];
    }
    /* then the "misc" part (122 bytes: touch_data_addr at 44, point_struct_len at 50), then the "other" (size at 16) */
    if (Offset + 122 + 20 + 2 > Length) {
        TRACE("TPRS", Length, Offset);
        return FALSE;
    }
    Ctx->CommandAddress = Le32(Ctx->Info + Offset);
    Ctx->TouchAddress = Le32(Ctx->Info + Offset + 44);
    Ctx->PointLength = Le16(Ctx->Info + Offset + 50);
    if (Ctx->PointLength < 8 || Ctx->PointLength > 32) {
        Ctx->PointLength = 8;
    }
    if (Le16(Ctx->Info + Offset + 122 + 16) && Le16(Ctx->Info + Offset + 122 + 18)) {
        Ctx->MaxX = Le16(Ctx->Info + Offset + 122 + 16);
        Ctx->MaxY = Le16(Ctx->Info + Offset + 122 + 18);
    }
    TRACE("TINF", ((ULONG64)Ctx->TouchAddress << 32) | Ctx->PointLength, ((ULONG64)Ctx->MaxX << 32) | Ctx->MaxY);
    return Ctx->TouchAddress != 0;
}

static BOOLEAN GoodixCommand(PDEVICE_CONTEXT Ctx, UCHAR Command, const UCHAR *Data, ULONG N)
{
    UCHAR M[16] = { 0 }, Back[2] = { 0, 0 };
    ULONG Sum = 0, i;
    int Tries;

    if (Ctx->CommandAddress == 0 || N > 8) {
        return FALSE;
    }
    M[2] = (UCHAR)(4 + N);
    M[3] = Command;
    RtlCopyMemory(M + 4, Data, N);
    for (i = 2; i < 4 + N; i++) {
        Sum += M[i];
    }
    M[4 + N] = (UCHAR)Sum;
    M[5 + N] = (UCHAR)(Sum >> 8);
    if (!GoodixWrite(Ctx, Ctx->CommandAddress, M, 6 + N)) {
        return FALSE;
    }
    for (Tries = 0; Tries < 20; Tries++) {
        SleepMs(2);
        if (GoodixRead(Ctx, Ctx->CommandAddress, Back, sizeof(Back)) && Back[1] == 0x80) {
            return TRUE;
        }
    }
    return FALSE;
}

/* ---- HID ------------------------------------------------------------------------------------------------------------- */

#define FINGER \
    0x05, 0x0D,             /* Usage Page (Digitizer) */                    \
    0x09, 0x22,             /* Usage (Finger) */                            \
    0xA1, 0x02,             /* Collection (Logical) */                      \
    0x09, 0x42,             /*   Usage (Tip Switch) */                      \
    0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02,             \
    0x09, 0x47,             /*   Usage (Confidence): not a palm */          \
    0x95, 0x01, 0x81, 0x02,                                                 \
    0x95, 0x06, 0x81, 0x03, /*   padding */                                 \
    0x09, 0x51,             /*   Usage (Contact Identifier) */              \
    0x25, 0x0F, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02,                         \
    0x05, 0x01,             /*   Usage Page (Generic Desktop) */            \
    0x26, 0xFF, 0x7F,       /*   Logical Maximum (32767) */                 \
    0x75, 0x10,                                                             \
    0x55, 0x0E,             /*   Unit Exponent (-2) */                      \
    0x65, 0x11,             /*   Unit (cm) */                               \
    0x35, 0x00,                                                             \
    0x46, 0x80, 0x02,       /*   Physical Maximum (6.40 cm) */              \
    0x09, 0x30, 0x81, 0x02, /*   Usage (X) */                               \
    0x46, 0x8C, 0x05,       /*   Physical Maximum (14.20 cm) */             \
    0x09, 0x31, 0x81, 0x02, /*   Usage (Y) */                               \
    0xC0

static const UCHAR gReportDescriptor[] = {
    0x05, 0x0D,             /* Usage Page (Digitizer) */
    0x09, 0x04,             /* Usage (Touch Screen) */
    0xA1, 0x01,             /* Collection (Application) */
    0x85, 0x01,             /*   Report ID (1) */
    FINGER, FINGER, FINGER, FINGER, FINGER,
    0x05, 0x0D,             /*   Usage Page (Digitizer) */
    0x55, 0x0C,             /*   Unit Exponent (-4) */
    0x66, 0x01, 0x10,       /*   Unit (seconds): 100 us steps */
    0x35, 0x00, 0x47, 0xFF, 0xFF, 0x00, 0x00,
    0x15, 0x00, 0x27, 0xFF, 0xFF, 0x00, 0x00,
    0x75, 0x10, 0x95, 0x01,
    0x09, 0x56,             /*   Usage (Scan Time) */
    0x81, 0x02,
    0x55, 0x00, 0x65, 0x00, 0x35, 0x00, 0x45, 0x00,
    0x09, 0x54,             /*   Usage (Contact Count) */
    0x15, 0x00, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02,
    0x85, 0x02,             /*   Report ID (2) */
    0x09, 0x55,             /*   Usage (Contact Count Maximum) */
    0x25, 0x0A, 0xB1, 0x02, /*   Feature */
    0xC0
};

static LONG gFeatureTraces;

static VOID HidGetFeature(PVOID Context, VHFOPERATIONHANDLE Op, PVOID Unused, PHID_XFER_PACKET Packet)
{
    PDEVICE_CONTEXT Ctx = (PDEVICE_CONTEXT)Context;
    NTSTATUS Status = STATUS_INVALID_PARAMETER;

    UNREFERENCED_PARAMETER(Unused);
    /* win32k reads report 2 when it opens the touch collection: this trace says whether the input stack attached */
    if (InterlockedIncrement(&gFeatureTraces) <= 8) {
        TRACE("TFEA", Packet->reportId, Packet->reportBufferLen);
    }
    if (Packet->reportId == 2 && Packet->reportBufferLen >= 2) {
        Packet->reportBuffer[0] = 2;
        Packet->reportBuffer[1] = HID_CONTACTS;
        Status = STATUS_SUCCESS;
    }
    VhfAsyncOperationComplete(Op, Status);
    UNREFERENCED_PARAMETER(Ctx);
}

static LONG gPostTraces;                /* THID/TPOS traces so far (the first touches of a boot) */
static LONG gRefusedTraces;            /* THRF: reports VHF refused */
static LONG gEdgeTraces;                /* TDWN/TUP: every contact down and up, the whole boot */

/* queued reports to Windows, oldest first, one per read hidclass has posted; only the touch thread calls this, and
 * the lock is not held while VhfReadReportSubmit runs (it may call HidReadyForNext) */
static VOID HidDrain(PDEVICE_CONTEXT Ctx)
{
    HID_XFER_PACKET Packet;
    UCHAR Report[sizeof(Ctx->HidReport)];
    KIRQL Irql;

    for (;;) {
        NTSTATUS St;

        KeAcquireSpinLock(&Ctx->HidLock, &Irql);
        if (!Ctx->Ready || Ctx->QCount == 0 || Ctx->Vhf == NULL) {
            KeReleaseSpinLock(&Ctx->HidLock, Irql);
            return;
        }
        Ctx->Ready = FALSE;
        RtlCopyMemory(Report, Ctx->Queue[Ctx->QHead], sizeof(Report));
        Ctx->QHead = (Ctx->QHead + 1) % RTL_NUMBER_OF(Ctx->Queue);
        Ctx->QCount--;
        Ctx->Submitted++;
        KeReleaseSpinLock(&Ctx->HidLock, Irql);
        Packet.reportBuffer = Report;
        Packet.reportBufferLen = sizeof(Report);
        Packet.reportId = 1;
        St = VhfReadReportSubmit(Ctx->Vhf, &Packet);
        if (!NT_SUCCESS(St) && InterlockedIncrement(&gRefusedTraces) <= 8) {
            TRACE("THRF", (ULONG)St, 0);
        }
    }
}

static VOID HidPost(PDEVICE_CONTEXT Ctx)
{
    ULONG id, n = 0, Pass;
    UCHAR *R = Ctx->HidReport, Sent[HID_CONTACTS];

    RtlZeroMemory(R, sizeof(Ctx->HidReport));
    R[0] = 1;
    /* contacts Windows was told are down first (moved or lifted), then new ones while there is room: a sixth finger
     * waits, rather than pushing a reported one out of the report without its lift (a stuck contact) */
    for (Pass = 0; Pass < 2; Pass++)
    for (id = 0; id < GOODIX_MAX_TOUCHES && n < HID_CONTACTS; id++) {
        UCHAR *F;

        if (Pass == 0 ? !Ctx->Contact[id].Down : (Ctx->Contact[id].Down || !Ctx->Contact[id].Seen)) {
            continue;
        }
        Sent[n] = (UCHAR)id;
        F = R + 1 + 6 * n++;
        F[0] = (Ctx->Contact[id].Seen ? 1 : 0) | 2;     /* tip (a contact lifted is reported once, tip up), confidence */
        F[1] = (UCHAR)id;
        F[2] = (UCHAR)Ctx->Contact[id].X;
        F[3] = (UCHAR)(Ctx->Contact[id].X >> 8);
        F[4] = (UCHAR)Ctx->Contact[id].Y;
        F[5] = (UCHAR)(Ctx->Contact[id].Y >> 8);
    }
    {
        ULONG Scan = (ULONG)((MicrosNow() - Ctx->ScanStart) / 100);     /* 100 us units, wrapping at 16 bits */

        R[1 + 6 * HID_CONTACTS] = (UCHAR)Scan;
        R[2 + 6 * HID_CONTACTS] = (UCHAR)(Scan >> 8);
    }
    R[3 + 6 * HID_CONTACTS] = (UCHAR)n;
    if (n == 0 || Ctx->Vhf == NULL) {
        return;
    }
    for (id = 0; id < n; id++) {
        BOOLEAN Was = Ctx->Contact[Sent[id]].Down, Now = Ctx->Contact[Sent[id]].Seen;

        if (Was != Now && gEdgeTraces < 400) {
            gEdgeTraces++;
            if (Now) {
                TRACE("TDWN", Sent[id], ((ULONG64)Ctx->Contact[Sent[id]].X << 16) | Ctx->Contact[Sent[id]].Y);
            } else {
                TRACE("TUP ", Sent[id], Ctx->LiftSource);
            }
        }
        Ctx->Contact[Sent[id]].Down = Now;      /* what Windows now thinks */
    }
    {
        KIRQL Irql;

        KeAcquireSpinLock(&Ctx->HidLock, &Irql);
        if (Ctx->QCount < RTL_NUMBER_OF(Ctx->Queue)) {
            RtlCopyMemory(Ctx->Queue[(Ctx->QHead + Ctx->QCount) % RTL_NUMBER_OF(Ctx->Queue)], R, sizeof(Ctx->HidReport));
            Ctx->QCount++;
            Ctx->Queued++;
        } else {
            Ctx->Dropped++;             /* hidclass not reading: Windows is not taking touches at all */
        }
        KeReleaseSpinLock(&Ctx->HidLock, Irql);
        if (gPostTraces < 24) {         /* the first reports of a boot */
            gPostTraces++;
            TRACE("THID", n, ((ULONG64)R[4] << 8 | R[3]) << 16 | ((ULONG64)R[6] << 8 | R[5]));
        }
    }
    HidDrain(Ctx);
}

/* hidclass posted a read. Only noted here: VhfReadReportSubmit may call this from inside itself */
static VOID HidReadyForNext(PVOID Context)
{
    PDEVICE_CONTEXT Ctx = (PDEVICE_CONTEXT)Context;
    KIRQL Irql;

    KeAcquireSpinLock(&Ctx->HidLock, &Irql);
    Ctx->Reads++;
    Ctx->Ready = TRUE;
    KeReleaseSpinLock(&Ctx->HidLock, Irql);
}

/* a finger's panel position, mapped into the picture of the desktop (0 .. HID_LOGICAL_MAX) */
static VOID MapPoint(PDEVICE_CONTEXT Ctx, ULONG X, ULONG Y, USHORT *Hx, USHORT *Hy)
{
    LONG Line = (LONG)((ULONG64)Y * PANEL_HEIGHT / Ctx->MaxY) - PICTURE_TOP;

    if (Line < 0) {
        Line = 0;
    }
    if (Line >= PICTURE_HEIGHT) {
        Line = PICTURE_HEIGHT - 1;
    }
    X = X >= Ctx->MaxX ? HID_LOGICAL_MAX : (ULONG)((ULONG64)X * HID_LOGICAL_MAX / Ctx->MaxX);
    Y = (ULONG)((ULONG64)Line * HID_LOGICAL_MAX / (PICTURE_HEIGHT - 1));
    if (gFlip & 1) {
        X = HID_LOGICAL_MAX - X;
    }
    if (gFlip & 2) {
        Y = HID_LOGICAL_MAX - Y;
    }
    *Hx = (USHORT)X;
    *Hy = (USHORT)Y;
}

/*
 * A finger is on the screen: Woa64Thermal keeps the processors' and the memory's clocks up for TOUCH_BOOST_MS from
 * each report (\Callback\Woa64Boost: the message, the time), so the first picture after a touch is not drawn at the
 * idle clocks (r189: a third of a second for it). Woa64Display's messages carry on while pictures follow.
 */
#define WOA64_BOOST_MSG     0x54534f4f42343657ULL
#define TOUCH_BOOST_MS      600
static PCALLBACK_OBJECT gBoostCb;
static BOOLEAN gBoostTried;

static VOID TouchBoost(VOID)
{
    if (!gBoostTried && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        UNICODE_STRING Name;
        OBJECT_ATTRIBUTES Oa;

        gBoostTried = TRUE;
        RtlInitUnicodeString(&Name, L"\\Callback\\Woa64Boost");
        InitializeObjectAttributes(&Oa, &Name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE | OBJ_PERMANENT, NULL, NULL);
        if (!NT_SUCCESS(ExCreateCallback(&gBoostCb, &Oa, TRUE, TRUE))) {
            gBoostCb = NULL;
        }
    }
    if (gBoostCb != NULL) {
        ExNotifyCallback(gBoostCb, (PVOID)(ULONG_PTR)WOA64_BOOST_MSG, (PVOID)(ULONG_PTR)TOUCH_BOOST_MS);
    }
}

static VOID GoodixReport(PDEVICE_CONTEXT Ctx, const UCHAR *Touches, ULONG Count)
{
    ULONG i, id;

    if (Count != 0) {
        TouchBoost();
    }

    for (id = 0; id < GOODIX_MAX_TOUCHES; id++) {
        Ctx->Contact[id].Seen = FALSE;
    }
    for (i = 0; i < Count; i++) {
        const UCHAR *T = Touches + Ctx->PointLength * i;

        id = T[0] >> 4;
        if (id >= GOODIX_MAX_TOUCHES) {
            continue;
        }
        MapPoint(Ctx, Le16(T + 2), Le16(T + 4), &Ctx->Contact[id].X, &Ctx->Contact[id].Y);
        if (gPostTraces < 24) {         /* the chip's position (panel units) and where it maps to (HID units) */
            TRACE("TPOS", ((ULONG64)Le16(T + 2) << 16) | Le16(T + 4), ((ULONG64)Ctx->Contact[id].X << 16) | Ctx->Contact[id].Y);
        }
        Ctx->Contact[id].Seen = TRUE;
    }
    Ctx->LastTouch = MicrosNow();
    Ctx->LiftSource = 0;
    HidPost(Ctx);                       /* (it keeps Down: what Windows was told) */
}

/* every contact Windows thinks is down: lifted (after a reset, a lost chip, a stop) */
static VOID ReleaseAll(PDEVICE_CONTEXT Ctx)
{
    ULONG id;
    BOOLEAN Any = FALSE;

    for (id = 0; id < GOODIX_MAX_TOUCHES; id++) {
        Any |= Ctx->Contact[id].Down;
        Ctx->Contact[id].Seen = FALSE;
    }
    if (Any) {
        if (Ctx->LiftSource == 0) {
            Ctx->LiftSource = 3;
        }
        HidPost(Ctx);
    }
    Ctx->LiftSource = 0;
    for (id = 0; id < GOODIX_MAX_TOUCHES; id++) {
        Ctx->Contact[id].Down = FALSE;
    }
}

static BOOLEAN AnyDown(PDEVICE_CONTEXT Ctx)
{
    ULONG id;

    for (id = 0; id < GOODIX_MAX_TOUCHES; id++) {
        if (Ctx->Contact[id].Down) {
            return TRUE;
        }
    }
    return FALSE;
}

/* one look at the chip's report: TRUE when it had one */
static BOOLEAN GoodixPoll(PDEVICE_CONTEXT Ctx)
{
    UCHAR *R = Ctx->Report;
    const UCHAR Zero = 0;
    ULONG First = GOODIX_HEADER + 2 * Ctx->PointLength + 2;     /* the header and two fingers: most of the time, all */
    ULONG Count;

    Ctx->Polls++;
    if (!GoodixRead(Ctx, Ctx->TouchAddress, R, First)) {
        Ctx->ReadFails++;
        return FALSE;
    }
    Ctx->ReadFails = 0;
    if (R[0] == 0) {
        return FALSE;
    }
    Ctx->Reports++;
    Count = R[2] & 0xf;
    if ((R[0] & GOODIX_STATUS_TOUCH) && Count > 2 && Count <= GOODIX_MAX_TOUCHES &&
        !GoodixRead(Ctx, Ctx->TouchAddress + First, R + First, Ctx->PointLength * Count + 2 - (First - GOODIX_HEADER))) {
        Ctx->ReadFails++;
        GoodixWrite(Ctx, Ctx->TouchAddress, &Zero, 1);
        return FALSE;
    }
    GoodixWrite(Ctx, Ctx->TouchAddress, &Zero, 1);
    if (!ChecksumOk(R, GOODIX_HEADER)) {
        Ctx->BadRun++;
        if (Ctx->Bad++ < 8) {
            TRACE("TBAD", Le32(R), Le32(R + 4));
        }
        return TRUE;
    }
    if (R[0] & GOODIX_STATUS_REQUEST) {
        if ((R[2] & 0xf) == GOODIX_REQUEST_RESET || R[2] == GOODIX_REQUEST_RESET) {
            TRACE("TRST", 0, 0);
            ReleaseAll(Ctx);
            TouchReset(Ctx);
        }
        return TRUE;
    }
    if (!(R[0] & GOODIX_STATUS_TOUCH)) {
        if (AnyDown(Ctx)) {
            Ctx->LiftSource = 1;
            ReleaseAll(Ctx);
        }
        return TRUE;
    }
    if (Count > GOODIX_MAX_TOUCHES || (Count && !ChecksumOk(R + GOODIX_HEADER, Count * Ctx->PointLength + 2))) {
        Ctx->Bad++;
        Ctx->BadRun++;
        return TRUE;
    }
    Ctx->BadRun = 0;
    GoodixReport(Ctx, R + GOODIX_HEADER, Count);
    return TRUE;
}

static BOOLEAN InterruptLineLow(PDEVICE_CONTEXT Ctx)
{
    return (Rd(Ctx, R_PIN_INT, 4) & 1u) == 0;
}

/* ---- the thread ------------------------------------------------------------------------------------------------------ */

static KSTART_ROUTINE TouchThread;

/* the chip answering: its firmware version block, checksum intact (no traces: called periodically) */
static BOOLEAN GoodixAlive(PDEVICE_CONTEXT Ctx)
{
    UCHAR Version[28];

    return GoodixRead(Ctx, GOODIX_FW_VERSION, Version, sizeof(Version)) && ChecksumOk(Version, sizeof(Version));
}

/* TRUE when the stop event came within Ms */
static BOOLEAN StopWait(PDEVICE_CONTEXT Ctx, ULONG Ms)
{
    LARGE_INTEGER T;

    T.QuadPart = -(LONGLONG)Ms * 10000;
    return KeWaitForSingleObject(&Ctx->Stop, Executive, KernelMode, FALSE, &T) == STATUS_SUCCESS;
}

/* power, SPI, find the chip, set it up as Android does; FALSE: try again later */
static BOOLEAN TouchStart(PDEVICE_CONTEXT Ctx, BOOLEAN Reset)
{
    static const UCHAR Zero[1] = { 0 };
    BOOLEAN Found = FALSE;
    int Attempt;

    TouchPower(Ctx);
    SpiClockOn(Ctx);
    if (!SpiInit(Ctx)) {
        TRACE("TSPI", 0, 0);            /* the controller does not keep what is written: its clock is off */
        return FALSE;
    }
    for (Attempt = 0; Attempt < 3 && !Found; Attempt++) {
        if (Attempt == 2 || (Reset && Attempt == 0)) {
            TouchReset(Ctx);
        }
        Found = GoodixProbe(Ctx);
        if (!Found) {
            SleepMs(200);
        }
    }
    if (!Found) {
        TRACE("TNON", 0, 0);
        return FALSE;
    }
    /* as Android sets the chip: 240 reports a second, every scan reported */
    TRACE("TCMD", GoodixCommand(Ctx, 0x9d, Zero, 1), GoodixCommand(Ctx, 0xc6, Zero, 1));
    TRACE("TRDY", 0, 0);
    Ctx->ReadFails = Ctx->BadRun = 0;
    return TRUE;
}

static VOID TouchThread(PVOID Context)
{
    PDEVICE_CONTEXT Ctx = (PDEVICE_CONTEXT)Context;
    LARGE_INTEGER Poll, Fast;
    ULONG Idle = 0, Tick = 0, Dead = 0, Backoff = 1000, Recoveries = 0;
    ULONG64 FastUntil = 0, NextAlive;
    BOOLEAN FineClock = FALSE, Reset = FALSE;

    KeSetPriorityThread(KeGetCurrentThread(), LOW_REALTIME_PRIORITY);    /* input must not wait behind busy work */
    Ctx->ScanStart = MicrosNow();
    for (;;) {
        /* (re)start; on failure retry with a growing pause instead of leaving touch dead until the next D0 */
        while (!TouchStart(Ctx, Reset)) {
            Reset = TRUE;
            if (StopWait(Ctx, Backoff)) {
                goto Out;
            }
            Backoff = min(Backoff * 2, 30000);
        }
        Backoff = 1000;
        NextAlive = MicrosNow() + 30000000;

        Poll.QuadPart = -80000;         /* 8 ms between looks at the interrupt line when idle */
        Fast.QuadPart = -20000;         /* 2 ms while a finger is down, and 100 ms after */
        for (;;) {
            ULONG64 Now = MicrosNow();
            BOOLEAN FastNow = AnyDown(Ctx) || Now < FastUntil;

            /* the 2 ms waits need a finer clock than the 15.6 ms tick: only while touched (power) */
            if (FastNow != FineClock) {
                ExSetTimerResolution(FastNow ? 10000 : 0, FastNow);
                FineClock = FastNow;
            }
            if (KeWaitForSingleObject(&Ctx->Stop, Executive, KernelMode, FALSE, FastNow ? &Fast : &Poll) == STATUS_SUCCESS) {
                goto Out;
            }
            HidDrain(Ctx);
            if (InterruptLineLow(Ctx) || FastNow || ++Idle >= 125) {
                Idle = 0;
                if (GoodixPoll(Ctx)) {
                    FastUntil = MicrosNow() + 100000;
                }
            }
            Now = MicrosNow();
            /* the chip reports every scan while touched: a second without a report = the finger is gone for us */
            if (AnyDown(Ctx) && Now - Ctx->LastTouch > 1000000) {
                TRACE("TLFT", Ctx->Reports, Ctx->Polls);
                Ctx->LiftSource = 2;
                ReleaseAll(Ctx);
            }
            /* health: transfers failing, or garbage, in a row; or the chip silent at the periodic check */
            if (Ctx->ReadFails >= 50 || Ctx->BadRun >= 20) {
                break;
            }
            if (!AnyDown(Ctx) && Now >= NextAlive) {
                NextAlive = Now + 30000000;
                Dead = GoodixAlive(Ctx) ? 0 : Dead + 1;
                if (Dead >= 2) {
                    break;
                }
            }
            if (++Tick % 15000 == 0) {
                TRACE("TSTA", ((ULONG64)Ctx->Reports << 32) | Ctx->Polls, Ctx->Bad);
            }
            if (Tick % 1250 == 0 && (Ctx->Submitted | Ctx->Queued | Ctx->Dropped) != 0 && Tick <= 1250 * 60) {
                /* hidclass reads posted, reports handed over; queued, dropped (the first ~10 minutes, every ~10 s) */
                TRACE("TVRD", ((ULONG64)Ctx->Reads << 32) | Ctx->Submitted, ((ULONG64)Ctx->Queued << 32) | Ctx->Dropped);
            }
        }
        if (Recoveries++ < 8) {
            TRACE("TREC", ((ULONG64)Ctx->ReadFails << 32) | Ctx->BadRun, Dead);
        }
        ReleaseAll(Ctx);
        Dead = 0;
        Reset = TRUE;
    }
Out:
    ReleaseAll(Ctx);
    if (FineClock) {
        ExSetTimerResolution(0, FALSE);
    }
    /* the chip held in reset until the next D0 (TouchPower releases it): it stops scanning */
    if (Ctx->Reg[R_PIN_RESET] != NULL) {
        (void)ResetPinOutput(Ctx);
        Wr(Ctx, R_PIN_RESET, PIN_RESET_DAT, Rd(Ctx, R_PIN_RESET, PIN_RESET_DAT) & ~(1u << PIN_RESET_BIT));
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* ---- KMDF ------------------------------------------------------------------------------------------------------------ */

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD TouchDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE TouchPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE TouchReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY TouchD0Entry;
EVT_WDF_DEVICE_D0_EXIT TouchD0Exit;
EVT_WDF_OBJECT_CONTEXT_CLEANUP TouchCleanup;

NTSTATUS TouchPrepareHardware(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated)
{
    PDEVICE_CONTEXT Ctx = GetContext(Device);
    ULONG i, n = 0, Count = WdfCmResourceListGetCount(Translated);

    UNREFERENCED_PARAMETER(Raw);
    for (i = 0; i < Count && n < R_COUNT; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR D = WdfCmResourceListGetDescriptor(Translated, i);

        if (D == NULL || D->Type != CmResourceTypeMemory) {
            continue;
        }
        if (D->u.Memory.Length < gRegionSize[n]) {
            TRACE("TRES", n, D->u.Memory.Length);
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        Ctx->Reg[n] = (volatile UCHAR *)MmMapIoSpace(D->u.Memory.Start, gRegionSize[n], MmNonCached);
        if (Ctx->Reg[n] == NULL) {
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        n++;
    }
    TRACE("TMAP", n, 0);
    return n == R_COUNT ? STATUS_SUCCESS : STATUS_DEVICE_CONFIGURATION_ERROR;
}

NTSTATUS TouchReleaseHardware(WDFDEVICE Device, WDFCMRESLIST Translated)
{
    PDEVICE_CONTEXT Ctx = GetContext(Device);
    int i;

    UNREFERENCED_PARAMETER(Translated);
    for (i = 0; i < R_COUNT; i++) {
        if (Ctx->Reg[i] != NULL) {
            MmUnmapIoSpace((PVOID)Ctx->Reg[i], gRegionSize[i]);
            Ctx->Reg[i] = NULL;
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS TouchD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Previous)
{
    PDEVICE_CONTEXT Ctx = GetContext(Device);
    OBJECT_ATTRIBUTES Oa;
    HANDLE Handle;
    NTSTATUS Status;

    UNREFERENCED_PARAMETER(Previous);
    if (Ctx->Thread != NULL) {
        return STATUS_SUCCESS;
    }
    KeClearEvent(&Ctx->Stop);
    InitializeObjectAttributes(&Oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    Status = PsCreateSystemThread(&Handle, THREAD_ALL_ACCESS, &Oa, NULL, NULL, TouchThread, Ctx);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Status = ObReferenceObjectByHandle(Handle, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, (PVOID *)&Ctx->Thread, NULL);
    if (!NT_SUCCESS(Status)) {
        KeSetEvent(&Ctx->Stop, IO_NO_INCREMENT, FALSE);     /* ended, and waited for: it must not outlive the mappings */
        ZwWaitForSingleObject(Handle, FALSE, NULL);
        Ctx->Thread = NULL;
    }
    ZwClose(Handle);
    TRACE("TD0 ", Status, 0);
    return Status;
}

NTSTATUS TouchD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Target)
{
    PDEVICE_CONTEXT Ctx = GetContext(Device);

    UNREFERENCED_PARAMETER(Target);
    if (Ctx->Thread != NULL) {
        KeSetEvent(&Ctx->Stop, IO_NO_INCREMENT, FALSE);
        KeWaitForSingleObject(Ctx->Thread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(Ctx->Thread);
        Ctx->Thread = NULL;
    }
    if (Ctx->TimerResolutionSet) {
        ExSetTimerResolution(0, FALSE);
        Ctx->TimerResolutionSet = FALSE;
    }
    return STATUS_SUCCESS;
}

VOID TouchCleanup(WDFOBJECT Object)
{
    PDEVICE_CONTEXT Ctx = GetContext((WDFDEVICE)Object);

    if (Ctx->Vhf != NULL) {
        VhfDelete(Ctx->Vhf, TRUE);
        Ctx->Vhf = NULL;
    }
}

NTSTATUS TouchDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT Init)
{
    WDF_PNPPOWER_EVENT_CALLBACKS Pnp;
    WDF_OBJECT_ATTRIBUTES Attributes;
    VHF_CONFIG Config;
    WDFDEVICE Device;
    PDEVICE_CONTEXT Ctx;
    NTSTATUS Status;

    UNREFERENCED_PARAMETER(Driver);
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&Pnp);
    Pnp.EvtDevicePrepareHardware = TouchPrepareHardware;
    Pnp.EvtDeviceReleaseHardware = TouchReleaseHardware;
    Pnp.EvtDeviceD0Entry = TouchD0Entry;
    Pnp.EvtDeviceD0Exit = TouchD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &Pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attributes, DEVICE_CONTEXT);
    Attributes.EvtCleanupCallback = TouchCleanup;
    Status = WdfDeviceCreate(&Init, &Attributes, &Device);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Ctx = GetContext(Device);
    KeInitializeEvent(&Ctx->Stop, NotificationEvent, FALSE);
    KeInitializeSpinLock(&Ctx->HidLock);
    Ctx->PointLength = 8;
    Ctx->MaxX = 1080;
    Ctx->MaxY = PANEL_HEIGHT;

    VHF_CONFIG_INIT(&Config, WdfDeviceWdmGetDeviceObject(Device), sizeof(gReportDescriptor),
                    (PUCHAR)gReportDescriptor);
    Config.VhfClientContext = Ctx;
    Config.EvtVhfAsyncOperationGetFeature = HidGetFeature;
    Config.EvtVhfReadyForNextReadReport = HidReadyForNext;
    Config.VendorID = 0x18D1;           /* Google */
    Config.ProductID = 0x4B02;
    Status = VhfCreate(&Config, &Ctx->Vhf);
    TRACE("TVHF", Status, sizeof(gReportDescriptor));
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Status = VhfStart(Ctx->Vhf);
    TRACE("TVST", Status, 0);
    return Status;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG Config;
    WDFDRIVER Driver;
    WDFKEY Key;
    ULONG Value;
    NTSTATUS Status;
    DECLARE_CONST_UNICODE_STRING(TraceName, L"MonitorTrace");
    DECLARE_CONST_UNICODE_STRING(FlipName, L"Flip");

    WDF_DRIVER_CONFIG_INIT(&Config, TouchDeviceAdd);
    Status = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &Config, &Driver);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(Driver, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &Key))) {
        Value = 0;
        if (NT_SUCCESS(WdfRegistryQueryULong(Key, &TraceName, &Value))) {
            gTrace = Value == 1;
        }
        Value = 0;
        if (NT_SUCCESS(WdfRegistryQueryULong(Key, &FlipName, &Value))) {
            gFlip = Value & 3;
        }
        WdfRegistryClose(Key);
    }
    TRACE("TDRV", gFlip, 0);
    return STATUS_SUCCESS;
}

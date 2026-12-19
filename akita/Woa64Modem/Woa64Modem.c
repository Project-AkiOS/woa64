/*
 * Woa64Modem: the Pixel 8a's (akita) cellular modem, stage A: the modem started and its frames seen.
 *
 * The modem is a Samsung Exynos 5300 beside the Tensor G3, reached over zuma's PCIe channel 0 (a Samsung-wrapped
 * DesignWare root complex at 0x12100000 in HSI1: Gen1 on one lane for the modem's ROM, then Gen3 on two) and a few
 * megabytes of the phone's RAM that both sides read and write (0xea400000, 8 MB: control words and four queues;
 * 0xf6200000, a page: the ROM's words and the address the modem's MSIs are written to; 0xe8000000, 32 MB: the packet
 * processor). Windows has no PCI bus on this phone, so this driver owns the whole path the way AkIOS does
 * (xnu/bsd/dev/hakios.akita_modem.c and hakios.akita_pcie0.c, which bring this modem up on this phone; this is a port
 * of their steps, and Woa64Wifi's shape for the other PCIe channel).
 *
 * Parameters\Steps = N performs steps 1 to N when the device starts and stops (absent or 0: nothing is touched; the
 * INF's default is 1); a step that does not find what it needs ends the sequence. IOCTL_WOA64MODEM_START asks the
 * same later. The steps run on a thread of their own.
 *
 *   1  reads   the pins between the two (gph0, gph1 of the HSI1 pin controller; gpa0, gpa6, gpa7 of the alive one),
 *              the shared memory's control words, the ROM's page, the handover block as it is found (how many of its
 *              bytes are not zero: never its content); modem.bin's table of contents from the firmware directory;
 *              when the steps end here, this phone's own files are looked for where step 2 and 5 will take them
 *              (Android's partitions, the firmware directory) and each one's source, size and hash prefix said
 *   2  writes  the handover block, the pins as Android's driver sets them and the modem powered off and on, the
 *              first-stage loader (BOOT of modem.bin) where the ROM fetches it, the control words for a boot
 *   3  writes  PCIe channel 0 up at Gen1, the modem found on it (144d:a5a5), its BAR0 and MSI capability; the loader's
 *              address and size told, the doorbell rung; the boot stage awaited (0x3fff)
 *   4  writes  the link down, the modem's wake pin awaited, the link up at Gen3, the "link ack" doorbell
 *   5  writes  the firmware sent to the loader through the raw queue: the table, MAIN, VSS, APM from modem.bin;
 *              NV_NORM, NV_PROT, REPLAY from this phone's own nv_normal.bin, nv_protected.bin, replay_region.bin
 *   6  writes  the start handshake: INIT_START, PIF_INIT_DONE, PHONE_START, INIT_END: the modem is online
 *   7  reads   what the modem then says by itself, three seconds: every frame's channel and length
 *   8  writes  three questions in the modem's command protocol (the radio's power, the baseband's version, the SIM's
 *              state: nothing that changes anything, the identity is not asked for); the answers' numbers and errors
 *   9  stays   frames carried between the modem and user mode (Woa64Modem.h: channels 245, 246), the modem's file
 *              service answered for the NV data it saves (channel 41; kept as nv_*.saved.bin beside the originals),
 *              until the device stops. The link is kept up (its sleep, the interrupts, a restart after a crash and
 *              the carrier configuration's files are later stages).
 *
 * The files (Parameters\FirmwareDir, by default \SystemRoot\System32\drivers\Woa64Modem\): modem.bin (the phone's
 * modem_a partition's images/default/modem.bin), handover.bin (161 bytes), nv_normal.bin, nv_protected.bin,
 * replay_region.bin. The last four are this phone's alone (calibration, identity): never in a shared image.
 *
 * This phone's own files are taken from where Android keeps them, read-only, when they can be: Android's f2fs
 * partitions as files, \??\Android_<partition>\... (Woa64AndroidVol's read-only disks, read by Woa64F2fs):
 *   "efs" (else "efs_backup")   /nv_normal.bin, /nv_protected.bin
 *   "modem_userdata"            /replay_region.bin
 *   "persist"                   /modem/cpsha: the last 64 bytes of the handover block (the rest stays handover.bin's)
 * The firmware directory's file of the same name is the fallback (Parameters\AndroidPartitions = 0: the only source).
 * Nothing is ever written to those partitions: what the modem saves (step 9) stays in files of the firmware
 * directory, nv_*.saved.bin, each with a mark (nv_*.saved.id: the save's size and hash, and those of the original
 * that was current when the modem was started). At the next start a save is sent instead of the original if its mark
 * fits it (whole, not torn) and the original is still the one the mark names: then the save is the newer of the
 * two. If Android has run since and rewritten its copy, the original no longer fits the mark and wins
 * (Parameters\PreferSavedNv = 0: saves are never sent).
 *
 * What goes to the trace and the diagnostics block: register words, lengths, counts, message numbers. Never a frame's
 * content, the handover block or the NV data (of this phone's files: where each came from, its size and the first
 * four bytes of its SHA-256, tags MFS*).
 *
 * Failure codes (step * 100 + n): 101 a block could not be mapped, 102 modem.bin not opened, 103 not a table of
 * contents, 104 not the table expected; 201 no handover block, 202 BOOT not read, 203 the shared memory does not keep
 * what is written; 301 HSI1 unpowered or no link, 302 not the modem, 303 the ROM did not finish; 401 the wake pin
 * stayed low, 402 no link, 403 the modem not there again; 501 a command not sent, 502 answered otherwise, 503 no
 * answer, 504 an NV file missing or short, 505 modem.bin not read; 601 no INIT_START, 602 no PHONE_START, 603 the
 * queues not reset; 901 the modem stopped (its active pin fell).
 *
 * The register values and the protocol's numbers are the hardware's and the firmware's facts, taken over from AkIOS'
 * two files, which name where each comes from. Google's driver for this modem is GPL: none of it is here.
 *
 * The device (ACPI\AKWP000A) needs no resources: every block is mapped by its fixed address.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <ntddk.h>
#include <wdf.h>
#include <ntdddisk.h>
#include <ntddscsi.h>
#include "Woa64Modem.h"

/* ---- where things are: PCIe channel 0 (hakios.akita_pcie0.c) ---- */

#define PCIE0_ELBI              0x12100000ULL
#define PCIE0_SOC               0x12114000ULL
#define PCIE0_UDBG              0x1213c000ULL
#define PCIE0_PHY               0x12140000ULL   /* common 0x000.., lane 0 0x1000.., lane 1 0x2000.. */
#define PCIE0_PCS               0x12120000ULL
#define PCIE0_SYSREG            0x12020000ULL
#define PCIE0_DBI               0x12400000ULL
#define PCIE0_DBI2              0x12500000ULL   /* the shadow registers (BAR masks) */
#define PCIE0_ATU               0x12700000ULL
#define PCIE0_CFG               0x40ffe000ULL
#define PCIE0_CFG_SIZE          0x2000u
#define PCIE0_MEM               0x40000000ULL   /* = bus 0x14e00000; 2 MB of it */
#define PCIE0_MEM_BUS           0x14e00000u
#define PCIE0_MEM_SIZE          0x00200000u
#define PCIE0_SYSMMU            0x12060000ULL
#define PCIE0_S2MPU             0x12090000ULL

#define PMU_BASE                0x15460000ULL
#define PMU_HSI1_STATUS         (PMU_BASE + 0x2b04)     /* bit 0: the HSI1 block powered (read as memory) */
#define PMU_PCIE0_PHY           (PMU_BASE + 0x3ec4)     /* bit 0: 1 = isolation off; bit 10 set before training */
#define TENSOR_SMC_PMU_SEC_REG  0x82000504u
#define PMU_REG_READ            0
#define PMU_REG_RMW             2

#define PIN_HSI1                0x12040000ULL   /* gph0: PERST# pin 0, CLKREQ# pin 1, the modem's 2 and 3; gph1 */
#define PIN_ALIVE               0x154d0000ULL
#define PIN_CON                 0x00            /* 4 bits a pin: 0 input, 1 output, 2.. a function */
#define PIN_DAT                 0x04
#define PIN_PUD                 0x08
#define PIN_DRV                 0x0c
#define BANK_GPH0               0x00
#define BANK_GPH1               0x20
#define BANK_GPA0               0x00
#define BANK_GPA6               0xa0
#define BANK_GPA7               0xc0

#define ELBI_IRQ0               0x000
#define ELBI_IRQ1               0x004
#define ELBI_IRQ2               0x008
#define ELBI_IRQ0_EN            0x010
#define ELBI_IRQ1_EN            0x014
#define ELBI_IRQ2_EN            0x018
#define ELBI_LTSSM_ENABLE       0x054
#define ELBI_REQ_EXIT_L1        0x06c
#define ELBI_XFER_PENDING       0x074
#define ELBI_DEVICE_TYPE        0x080
#define ELBI_XMIT_PME_TURNOFF   0x118
#define ELBI_LINKUP             0x2c8           /* LTSSM state in bits 5:0 */
#define ELBI_LINKDOWN_RST_CTRL  0x3a0
#define ELBI_SOFT_RESET         0x3a4
#define ELBI_QCH_SEL            0x3a8
#define ELBI_REQ_EXIT_L1_MODE   0x3bc
#define ELBI_SLV_PEND_SEL_NAK   0x3d8
#define ELBI_MSTR_PEND_SEL_NAK  0x474
#define ELBI_HISTORY_CHECK      0xc00
#define ELBI_STATE_POWER_S      0xc04
#define ELBI_STATE_POWER_M      0xc08
#define ELBI_DBI_L1_EXIT_DIS    0x1078
#define ELBI_PMA_RST0           0x1400
#define ELBI_PMA_RST1           0x1404
#define ELBI_PMA_RST2           0x1408
#define LTSSM_L0                0x11

#define CFG_ID                  0x00
#define CFG_COMMAND             0x04
#define CFG_CLASS_REV           0x08
#define CFG_BAR(n)              (0x10 + 4 * (n))
#define CFG_BUSES               0x18
#define CFG_INTERRUPT           0x3c
#define RC_PM_CAP               0x40
#define RC_EXP_CAP              0x70
#define EXP_LNKCAP              0x0c
#define EXP_LNKCTL_STA          0x10
#define EXP_DEVCTL2             0x28
#define EXP_LNKCTL2             0x30
#define DBI_PORT_LINK_CTRL      0x710
#define DBI_GEN2_CTRL           0x80c
#define DBI_MSI_ADDR_LO         0x820
#define DBI_MSI_ADDR_HI         0x824
#define DBI_MSI_ENABLE0         0x828
#define DBI_MSI_MASK0           0x82c
#define DBI_MSI_STATUS0         0x830
#define DBI_GEN3_RELATED        0x890
#define DBI_MISC_CONTROL        0x8bc           /* bit 0: read-only registers writable */
#define DBI_COHERENCY           0x8e8
#define DBI_AUX_CLK_FREQ        0xb40
#define DBI_L1_SUBSTATES        0xb44

#define ATU_CR1                 0x00
#define ATU_CR2                 0x04
#define ATU_BASE_LO             0x08
#define ATU_BASE_HI             0x0c
#define ATU_LIMIT               0x10
#define ATU_TARGET_LO           0x14
#define ATU_TARGET_HI           0x18
#define ATU_TYPE_MEM            0
#define ATU_TYPE_CFG0           4

/* ---- where things are: the modem (hakios.akita_modem.c) ---- */

/* RAM both sides use (the phone's cp_rmem, cp_msi_rmem, cp_rmem_1: outside what the firmware gives Windows) */
#define IPC_PHYS                0xea400000ULL   /* control words and the queues, 8 MB */
#define IPC_SIZE                0x00800000u
#define MSI_PHYS                0xf6200000ULL   /* a page: where the modem's MSIs are written; the ROM's words */
#define PKTPROC_PHYS            0xe8000000ULL   /* the packet processor's 32 MB (the modem's 0x20000000) */
#define PKTPROC_UL_INFO         0x01c00000u

/* the ROM's words in the MSI page */
#define MSI_ERR_REPORT          0x08
#define MSI_BOOT_STAGE          0x10            /* bits the ROM sets as it goes; bit 7: waits for the doorbell */
#define MSI_IMG_ADDR_LO         0x14
#define MSI_IMG_ADDR_HI         0x18
#define MSI_IMG_SIZE            0x1c
#define BOOT_STAGE_DONE         0x3fffu

/* the shared memory */
#define IPC_MAGIC               0x000
#define IPC_ACCESS              0x004
#define IPC_FMT_TX_HEAD         0x008
#define IPC_FMT_TX_TAIL         0x00c
#define IPC_FMT_RX_HEAD         0x010
#define IPC_FMT_RX_TAIL         0x014
#define IPC_RAW_TX_HEAD         0x018
#define IPC_RAW_TX_TAIL         0x01c
#define IPC_RAW_RX_HEAD         0x020
#define IPC_RAW_RX_TAIL         0x024
#define IPC_SRINFO_OFFSET       0x064
#define IPC_CAP_OFFSET          0x070
#define IPC_BOOT_INDICATOR      0x090
#define IPC_AP_CAP0             0x0a0
#define IPC_CP_CAP0             0x0a4
#define IPC_AP_CAP1             0x0a8
#define IPC_CP_CAP1             0x0ac
#define IPC_AP2CP_MSG           0x800
#define IPC_CP2AP_MSG           0x804
#define IPC_AP2CP_STATUS        0x808
#define IPC_CP2AP_STATUS        0x80c
#define IPC_HANDOVER            0x82c
#define IPC_HANDOVER_SIZE       161u
#define IPC_BOOT_LOG            0xc00           /* a length word, then text the modem's loader writes */
#define IPC_FMT_TX_BUF          0x1000
#define IPC_FMT_TX_SIZE         0x1000u
#define IPC_FMT_RX_BUF          0x2000
#define IPC_FMT_RX_SIZE         0x1000u
#define IPC_RAW_TX_BUF          0x3000
#define IPC_RAW_TX_SIZE         0x1fd000u
#define IPC_RAW_RX_BUF          0x200000
#define IPC_RAW_RX_SIZE         0x200000u
#define IPC_BOOT_IMG            0x10000         /* the first-stage loader, for the ROM (inside the raw TX buffer) */

#define MAGIC_IPC               0x000000aau
#define MAGIC_BOOT              0x0000bdbdu
#define STATUS_DUAL_SIM         0x00004000u     /* ap2cp status bits 15:14 = 1 */
#define AP_CAPABILITIES         0x00000003u     /* the uplink packet processor, extended channels: what Android says */

/* the interrupt words (ap2cp_msg, cp2ap_msg) */
#define MSG_INIT_START          0xc1u
#define MSG_INIT_END            0xc2u
#define MSG_PHONE_START         0xc8u
#define MSG_PIF_INIT_DONE       0xcdu
#define MSG_SEND_RAW            0x81u
#define MSG_SEND_FMT            0x82u
#define DOORBELL_OFFSET         0x60000u        /* in the modem's BAR0 window */
#define DOORBELL_MSG            0x00010000u
#define DOORBELL_LINK_ACK       0x0001000eu

/* a frame: 12 bytes, then the payload, then zeros to a multiple of 8 */
#define FRAME_SYNC              0xabcdu
#define FRAME_SINGLE            0xc000u
#define FRAME_HEADER            12u
#define CH_BOOT                 241u
#define CH_RFS                  41u             /* the modem's file service */
#define CH_RIL                  245u            /* the command protocol, SIM 1's stack */

/* the command protocol's three numbers step 8 asks (the rest is user mode's) */
#define SIT_GET_SIM_STATUS      0x0200u
#define SIT_GET_RADIO_POWER     0x0801u
#define SIT_GET_BASEBAND_VERSION 0x0901u

/* the endpoint */
#define EP_VENDOR_SAMSUNG       0x144du
#define EP_MSI_CAP              0x50

/* modem.bin's table of contents: 32-byte entries */
typedef struct _TOC_ENTRY {
    CHAR  Name[12];
    ULONG FileOffset, LoadAddress, Size, Crc, Index;
} TOC_ENTRY;
#define TOC_BYTES               0x410u
#define TOC_ENTRIES             8u
#define DOWNLOAD_CHUNK          0xc000u
#define BOOT_MOST               0x100000u
#define NV_MOST                 0x100000u

/* the file service */
#define RFS_CHUNK               0x7dcu
#define RFS_MAX_FILE            0x100000u

#define FILES_DIR               L"\\SystemRoot\\System32\\drivers\\Woa64Modem\\"

/* Android's partitions this phone's files are read from (by GPT name), and the files */
#define PART_EFS                0u
#define PART_EFS_BACKUP         1u
#define PART_MODEM_USERDATA     2u
#define PART_PERSIST            3u
#define PART_MODEM_A            4u      /* ext4 (Woa64Ext4): images/default/modem.bin */
#define PART_MODEM_B            5u
#define PART_COUNT              6u
#define FW_PATH                 "/images/default/modem.bin"
#define PARTS_WAIT_TRIES        60u             /* every 500 ms: Android's partitions may come after us at boot */
#define PART_NONE               0xffu
#define PF_NV_NORMAL            0u
#define PF_NV_PROTECTED         1u
#define PF_REPLAY               2u
#define PF_CPSHA                3u
#define SOURCE_FILE             5u              /* (1 to 4: partition + 1) the firmware directory's file */
#define SOURCE_SAVED            6u              /* what the modem saved under Windows */
#define HANDOVER_CPSHA          0x60u           /* the handover block's last field: 64 characters */
#define CPSHA_SIZE              64u
#define NV_MARK_MAGIC           0x564e3657u     /* "W6NV" */

/* beside a saved NV file: which bytes it is, and which original was current when it was saved */
typedef struct _NV_MARK {
    ULONG Magic, Size;
    UCHAR Hash[8];
    ULONG BaseSize, Reserved;
    UCHAR BaseHash[8];
} NV_MARK;
#define POOL_TAG                'dM46'
#define STEPS_MOST              9
#define PAYLOAD_MOST            0x1000u
#define RX_SLOTS                64u
#define TX_SLOTS                16u

/*
 * Bring-up tracing: with Parameters\MonitorTrace = 1 steps are reported to the EL2 monitor (HVC #0x415A). Never set
 * it without that monitor: HVC is undefined at EL1 when nothing runs at EL2. gTraceLeft caps this driver's share of the
 * monitor's per-boot trace budget (Parameters\TraceBudget); gFrameTraceLeft the part of it frames may take.
 */
extern void Woa64ModemHvcTrace(ULONG Tag, ULONG64 A, ULONG64 B);
extern ULONG64 Woa64ModemSmc(ULONG64 Function, ULONG64 A1, ULONG64 A2, ULONG64 A3, ULONG64 A4);
static BOOLEAN gTrace;
static LONG gTraceLeft = 128, gFrameTraceLeft = 40;
static LONG gAnswerTraces;           /* M8AN: answers looked at (step 8's, outside the budget) */
#define TAG4(s) ((ULONG)(s)[0] | ((ULONG)(s)[1] << 8) | ((ULONG)(s)[2] << 16) | ((ULONG)(s)[3] << 24))
#define TRACE(t, a, b) do { if (gTrace && InterlockedDecrement(&gTraceLeft) >= 0) \
                                Woa64ModemHvcTrace(TAG4(t), (ULONG64)(a), (ULONG64)(b)); } while (0)
#define FTRACE(t, a, b) do { if (InterlockedDecrement(&gFrameTraceLeft) >= 0) TRACE(t, a, b); } while (0)

/*
 * Diagnostics block, always kept: the monitor finds it in the loaded image by its magic "W64DIAG1" and prints it at its
 * planned reset. Words: 1 step reached | failure << 32 (step * 100 + n, 0: none); 2 the ROM's boot stage | its error
 * report << 32; 3 the link status register | tries << 32 | speed asked << 40 | PHY locks << 48 (bit 0 PLL, 1 CDR,
 * 2 offset calibration, 3 external PLL); 4 the modem's vendor:device | class/revision << 32; 5 the modem's last word
 * (cp2ap_msg) | handshake << 32 (bit 0 INIT_START seen, 1 PHONE_START seen, 2 INIT_END sent, 3 online) | the
 * modem's capabilities << 40 (24 bits); 6 the download: bytes sent | stage << 32 | the handover block's non-zero bytes
 * as found << 40 | the table's entries << 56; 7 frames received (16 bits) | frames sent << 16 | pins << 32 (bit 0
 * AP2CP wake, 1 dump, 2 AP active, 3 AP2CP CP_WRST_N, 4 power, 5 NRESET, 6 PM_WRST_N, 7 CP2AP CP_WRST_N, 8 PS_HOLD,
 * 9 CP2AP wake, 10 CP active).
 */
static volatile ULONG64 gDiag[8] = { 0x3147414944343657ULL, 0, 0, 0, 0, 0, 0, 0 };

typedef struct _PIN {
    UCHAR Alive, Bank, Bit;
} PIN;
static const PIN AP2CP_WAKEUP = { 0, BANK_GPH0, 2 }, AP2CP_DUMP_NOTI = { 0, BANK_GPH0, 3 },
    AP2CP_AP_ACTIVE = { 0, BANK_GPH1, 0 }, AP2CP_CP_WRST_N = { 0, BANK_GPH1, 1 }, AP2CP_CP_PWR = { 0, BANK_GPH1, 2 },
    AP2CP_NRESET = { 0, BANK_GPH1, 7 }, CP2AP_CP_WRST_N = { 1, BANK_GPA0, 1 }, AP2CP_PM_WRST_N = { 1, BANK_GPA0, 2 },
    CP2AP_PS_HOLD = { 1, BANK_GPA6, 4 }, CP2AP_WAKEUP = { 1, BANK_GPA6, 5 }, CP2AP_CP_ACTIVE = { 1, BANK_GPA7, 0 };

typedef struct _QUEUE {
    ULONG Head, Tail, Buffer, Size;
} QUEUE;
static const QUEUE RAW_TX = { IPC_RAW_TX_HEAD, IPC_RAW_TX_TAIL, IPC_RAW_TX_BUF, IPC_RAW_TX_SIZE },
    RAW_RX = { IPC_RAW_RX_HEAD, IPC_RAW_RX_TAIL, IPC_RAW_RX_BUF, IPC_RAW_RX_SIZE },
    FMT_TX = { IPC_FMT_TX_HEAD, IPC_FMT_TX_TAIL, IPC_FMT_TX_BUF, IPC_FMT_TX_SIZE },
    FMT_RX = { IPC_FMT_RX_HEAD, IPC_FMT_RX_TAIL, IPC_FMT_RX_BUF, IPC_FMT_RX_SIZE };

/* a frame's payload waiting between the thread and user mode */
typedef struct _SLOT {
    UCHAR Channel;
    ULONG Length;
    UCHAR Data[WOA64MODEM_DATA_MOST];
} SLOT;

/* one modem in the phone: its state is the driver's */
static struct {
    /* the blocks */
    volatile UCHAR *PinHsi1, *PinAlive, *Pmu, *Elbi, *Soc, *Udbg, *Phy, *Pcs, *Sysreg, *Dbi, *Dbi2, *Atu, *Cfg;
    volatile UCHAR *Sysmmu, *SysmmuVid, *S2mpu, *Doorbell;
    volatile UCHAR *Ipc, *Msi, *PktDl, *PktUl;
    BOOLEAN Prepared, LinkIsUp, LinkUp;
    ULONG   Locks, Tries;
    ULONG   EpSavedMsi[4], EpPmCap;
    /* the firmware */
    WCHAR   Dir[200];
    UNICODE_STRING DirU;
    HANDLE  FwFile;                 /* modem.bin: from Android's modem_a/_b, or FirmwareDir's */
    ULONG   FwSource;               /* 0 none, 1 the file, 2 modem_a, 3 modem_b */
    ULONG64 FwSize;
    TOC_ENTRY Toc[TOC_ENTRIES];
    UCHAR   TocRaw[TOC_BYTES];
    UCHAR   *Frame, *Chunk, *Payload;
    USHORT  FrameCount;
    UCHAR   ChannelCount[256];
    USHORT  Token;
    BOOLEAN PartsWaited;            /* Android's partitions waited for once */
    struct {
        BOOLEAN Known;
        ULONG   Size;
        UCHAR   Hash[8];
    } NvBase[2];                        /* the originals (not the saves) current at this start's download */
    ULONG   UseParts, PreferSaved;
    /* the file service */
    struct {
        ULONG  Id, Size, Offset;        /* the transfer under way (Size 0: none) */
        USHORT Sequence;
        UCHAR  *Data;
    } Rfs;
    /* the sequence */
    ULONG   Steps, Step, Failure, State;
    ULONG   DelayS, ListenS, HandoverInPlace, SaveNv;
    ULONG   Handshake, RxFrames, TxFrames, RxDropped, NvSaved[2];
    ULONG   BootStage, LinkStatus, Endpoint, CpCaps, CpMsg, CpStatus;
    PVOID   Thread;
    volatile LONG Stop, Running;
    /* user mode's side */
    WDFWAITLOCK Lock;
    WDFQUEUE ReadQueue;
    SLOT    *Rx, *Tx;
    ULONG   RxHead, RxCount, TxHead, TxCount;
} M;

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD ModemDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE ModemPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE ModemReleaseHardware;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL ModemIoControl;

/* ---- access ---- */

static __inline ULONG Rd(volatile UCHAR *Base, ULONG Off)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(Base + Off));
}

static __inline void Wr(volatile UCHAR *Base, ULONG Off, ULONG Value)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(Base + Off), Value);
}

static __inline void SetBits(volatile UCHAR *Base, ULONG Off, ULONG Bits)
{
    Wr(Base, Off, Rd(Base, Off) | Bits);
}

static __inline void ClearBits(volatile UCHAR *Base, ULONG Off, ULONG Bits)
{
    Wr(Base, Off, Rd(Base, Off) & ~Bits);
}

static void StallUs(ULONG Us)
{
    KeStallExecutionProcessor(Us);
}

static void SleepMs(ULONG Ms)
{
    LARGE_INTEGER D;

    D.QuadPart = -10000LL * (LONGLONG)Ms;
    KeDelayExecutionThread(KernelMode, FALSE, &D);
}

static ULONG64 NowUs(void)
{
    LARGE_INTEGER F, C = KeQueryPerformanceCounter(&F);

    return (ULONG64)C.QuadPart / ((ULONG64)F.QuadPart / 1000000 ? (ULONG64)F.QuadPart / 1000000 : 1);
}

static ULONG64 NowMs(void)
{
    return NowUs() / 1000;
}

/* a block of registers, or RAM that is not Windows' (uncached: the modem reads and writes it too), mapped once */
static BOOLEAN MapIo(volatile UCHAR **Va, ULONG64 Phys, ULONG Size)
{
    PHYSICAL_ADDRESS Pa;

    if (*Va == NULL) {
        Pa.QuadPart = (LONGLONG)Phys;
        *Va = (volatile UCHAR *)MmMapIoSpace(Pa, Size, MmNonCached);
    }
    return *Va != NULL;
}

static void UnmapIo(volatile UCHAR **Va, ULONG Size)
{
    if (*Va != NULL) {
        MmUnmapIoSpace((PVOID)*Va, Size);
        *Va = NULL;
    }
}

/* bytes into and out of the shared memory: plain aligned stores and loads, no memcpy (device-type mappings) */
static void SharedPut(volatile UCHAR *Dst, const UCHAR *Src, ULONG Len)
{
    while (Len != 0 && ((ULONG_PTR)Dst & 7) != 0) {
        *Dst++ = *Src++;
        Len--;
    }
    for (; Len >= 8; Len -= 8, Dst += 8, Src += 8) {
        ULONG64 V;

        RtlCopyMemory(&V, Src, 8);
        *(volatile ULONG64 *)Dst = V;
    }
    while (Len != 0) {
        *Dst++ = *Src++;
        Len--;
    }
    KeMemoryBarrier();
}

static void SharedGet(UCHAR *Dst, volatile const UCHAR *Src, ULONG Len)
{
    while (Len != 0 && ((ULONG_PTR)Src & 7) != 0) {
        *Dst++ = *Src++;
        Len--;
    }
    for (; Len >= 8; Len -= 8, Dst += 8, Src += 8) {
        ULONG64 V = *(volatile const ULONG64 *)Src;

        RtlCopyMemory(Dst, &V, 8);
    }
    while (Len != 0) {
        *Dst++ = *Src++;
        Len--;
    }
}

/* the step N begun if the steps asked for reach it */
static BOOLEAN Announce(ULONG N)
{
    if (N > M.Steps || M.Stop) {
        return FALSE;
    }
    M.Step = N;
    gDiag[1] = (gDiag[1] & 0xffffffff00000000ULL) | N;
    TRACE("MSTP", N, M.Steps);
    return TRUE;
}

static void Failed(ULONG Code, ULONG64 A, ULONG64 B)
{
    M.Failure = M.Step * 100 + Code;
    gDiag[1] = (gDiag[1] & 0xffffffffULL) | ((ULONG64)M.Failure << 32);
    TRACE("MERR", M.Failure, A);
    UNREFERENCED_PARAMETER(B);
}

/* ---- the PMU's PHY isolation, through the secure monitor ---- */

static ULONG PmuRead(ULONG64 Address)
{
    return (ULONG)Woa64ModemSmc(TENSOR_SMC_PMU_SEC_REG, Address, PMU_REG_READ, 0, 0);
}

static void PmuUpdate(ULONG64 Address, ULONG Mask, ULONG Value)
{
    ULONG64 R = Woa64ModemSmc(TENSOR_SMC_PMU_SEC_REG, Address, PMU_REG_RMW, Mask, Value);

    if (R != 0) {
        TRACE("MPMX", Address, R);                  /* the secure monitor refused */
    }
}

/* ---- pins ---- */

static volatile UCHAR *PinBank(const PIN *P)
{
    return (P->Alive ? M.PinAlive : M.PinHsi1) + P->Bank;
}

static ULONG PinGet(const PIN *P)
{
    return (Rd(PinBank(P), PIN_DAT) >> P->Bit) & 1;
}

static void PinInput(const PIN *P, ULONG Pud)
{
    volatile UCHAR *B = PinBank(P);

    Wr(B, PIN_PUD, (Rd(B, PIN_PUD) & ~(0xfu << (4 * P->Bit))) | (Pud << (4 * P->Bit)));
    Wr(B, PIN_CON, Rd(B, PIN_CON) & ~(0xfu << (4 * P->Bit)));
}

/* an output at that level; the wait only if the level changed (as Android's driver) */
static void PinOut(const PIN *P, ULONG Level, ULONG WaitMs)
{
    volatile UCHAR *B = PinBank(P);
    BOOLEAN WasOutput = ((Rd(B, PIN_CON) >> (4 * P->Bit)) & 0xf) == 1;
    ULONG Before = PinGet(P);

    Wr(B, PIN_DAT, (Rd(B, PIN_DAT) & ~(1u << P->Bit)) | (Level << P->Bit));
    if (!WasOutput) {
        Wr(B, PIN_PUD, Rd(B, PIN_PUD) & ~(0xfu << (4 * P->Bit)));
        Wr(B, PIN_CON, (Rd(B, PIN_CON) & ~(0xfu << (4 * P->Bit))) | (1u << (4 * P->Bit)));
    }
    if ((Before != Level || !WasOutput) && WaitMs != 0) {
        SleepMs(WaitMs);
    }
}

static ULONG PinsWord(void)
{
    return PinGet(&AP2CP_WAKEUP) | PinGet(&AP2CP_DUMP_NOTI) << 1 | PinGet(&AP2CP_AP_ACTIVE) << 2 |
           PinGet(&AP2CP_CP_WRST_N) << 3 | PinGet(&AP2CP_CP_PWR) << 4 | PinGet(&AP2CP_NRESET) << 5 |
           PinGet(&AP2CP_PM_WRST_N) << 6 | PinGet(&CP2AP_CP_WRST_N) << 7 | PinGet(&CP2AP_PS_HOLD) << 8 |
           PinGet(&CP2AP_WAKEUP) << 9 | PinGet(&CP2AP_CP_ACTIVE) << 10;
}

/* A: gph0 CON | gph1 CON << 32; B: the pins' levels (the diagnostics block's bits) | gpa6 CON << 32 */
static void PinsSay(const char *Tag)
{
    ULONG Pins = PinsWord();

    gDiag[7] = (gDiag[7] & 0xffffffffULL) | ((ULONG64)Pins << 32);
    TRACE(Tag, ((ULONG64)Rd(M.PinHsi1, BANK_GPH1 + PIN_CON) << 32) | Rd(M.PinHsi1, BANK_GPH0 + PIN_CON),
          ((ULONG64)Rd(M.PinAlive, BANK_GPA6 + PIN_CON) << 32) | Pins);
}

/* the shared memory's words kept for the state and the diagnostics block */
static void SharedNote(void)
{
    M.BootStage = Rd(M.Msi, MSI_BOOT_STAGE);
    M.CpMsg = Rd(M.Ipc, IPC_CP2AP_MSG);
    M.CpStatus = Rd(M.Ipc, IPC_CP2AP_STATUS);
    M.CpCaps = Rd(M.Ipc, IPC_CP_CAP0);
    gDiag[2] = M.BootStage | ((ULONG64)Rd(M.Msi, MSI_ERR_REPORT) << 32);
    gDiag[5] = M.CpMsg | ((ULONG64)(M.Handshake & 0xff) << 32) | ((ULONG64)(M.CpCaps & 0xffffff) << 40);
    gDiag[7] = (gDiag[7] & 0xffffffff00000000ULL) | (M.RxFrames & 0xffff) | ((M.TxFrames & 0xffff) << 16);
}

/*
 * A: magic | access << 16 | the ROM's boot stage << 32; B: the modem's word | its status << 32. Then the queues: MQFM
 * A: FMT tx head | tail << 16 | rx head << 32 | tail << 48, B: our word | our status << 32; MQRW A: RAW tx head |
 * tail << 32, B: RAW rx head | tail << 32.
 */
static void SharedSay(const char *Tag)
{
    SharedNote();
    TRACE(Tag, (Rd(M.Ipc, IPC_MAGIC) & 0xffff) | ((Rd(M.Ipc, IPC_ACCESS) & 0xffff) << 16) | ((ULONG64)M.BootStage << 32),
          M.CpMsg | ((ULONG64)M.CpStatus << 32));
    TRACE("MQFM", (Rd(M.Ipc, IPC_FMT_TX_HEAD) & 0xffff) | ((Rd(M.Ipc, IPC_FMT_TX_TAIL) & 0xffff) << 16) |
          ((ULONG64)(Rd(M.Ipc, IPC_FMT_RX_HEAD) & 0xffff) << 32) | ((ULONG64)(Rd(M.Ipc, IPC_FMT_RX_TAIL) & 0xffff) << 48),
          Rd(M.Ipc, IPC_AP2CP_MSG) | ((ULONG64)Rd(M.Ipc, IPC_AP2CP_STATUS) << 32));
    TRACE("MQRW", Rd(M.Ipc, IPC_RAW_TX_HEAD) | ((ULONG64)Rd(M.Ipc, IPC_RAW_TX_TAIL) << 32),
          Rd(M.Ipc, IPC_RAW_RX_HEAD) | ((ULONG64)Rd(M.Ipc, IPC_RAW_RX_TAIL) << 32));
}

/* the text the modem's loader leaves in the shared memory: its length alone is said */
static void BootLogSay(void)
{
    TRACE("MLOG", Rd(M.Ipc, IPC_BOOT_LOG), M.Step);
}

/* ---- PCIe channel 0: the PHY (two lanes) ---- */

static void Perst(ULONG Level)
{
    Wr(M.PinHsi1, PIN_DAT, (Rd(M.PinHsi1, PIN_DAT) & ~1u) | Level);
}

static BOOLEAN WaitBit(volatile UCHAR *Base, ULONG Off, ULONG Bit)
{
    ULONG i;

    for (i = 0; i < 10000; i++) {
        StallUs(10);
        if (Rd(Base, Off) & (1u << Bit)) {
            return TRUE;
        }
    }
    return FALSE;
}

static void PhyPowerDown(void)
{
    ULONG Lane, i;

    ClearBits(M.Phy, 0x204, 0x3u << 2);
    Wr(M.Pcs, 0x150, 0x300d9);                      /* PLL off, bias on */
    StallUs(5);
    for (Lane = 0x1000; Lane <= 0x2000; Lane += 0x1000) {
        Wr(M.Phy, Lane + 0x044, 0x2a);
        Wr(M.Phy, Lane + 0x048, 0xaa);
        Wr(M.Phy, Lane + 0x04c, 0xa8);
        Wr(M.Phy, Lane + 0x050, 0x80);
        Wr(M.Phy, Lane + 0x85c, 0x0a);
        StallUs(1);
    }
    Wr(M.Phy, 0x208, 0xff);
    Wr(M.Phy, 0x228, 0xff);
    StallUs(1);
    Wr(M.Phy, 0x580, 0x0a);
    Wr(M.Phy, 0x928, 0xaa);
    Wr(M.Phy, 0x00c, 0x0a);
    SetBits(M.Phy, 0x600, 0x20);                    /* the PLL's lock signal forced off */
    Wr(M.Pcs, 0x150, 0x300de);                      /* PLL off, bias off */
    StallUs(5);
    for (i = 0; i < 100 && (Rd(M.Phy, 0x260) & 0x4) != 0; i++) {
        StallUs(1);
    }
    if ((Rd(M.Phy, 0x260) & 0x4) != 0) {
        TRACE("MPLS", Rd(M.Phy, 0x260), 0);         /* the PHY's PLL did not stop: the external PLL is left on */
        return;
    }
    SetBits(M.Udbg, 0x700, 1u << 1);                /* the external PLL off */
    StallUs(10);
}

static void PhyPowerUp(void)
{
    ULONG Lane;

    ClearBits(M.Udbg, 0x700, 1u << 1);
    StallUs(100);
    ClearBits(M.Phy, 0x600, 0x30);
    Wr(M.Phy, 0x00c, 0x00);
    Wr(M.Phy, 0x928, 0x55);
    Wr(M.Phy, 0x580, 0x02);
    Wr(M.Phy, 0x208, 0x00);
    Wr(M.Phy, 0x228, 0x00);
    for (Lane = 0x1000; Lane <= 0x2000; Lane += 0x1000) {
        Wr(M.Phy, Lane + 0x044, 0x00);
        Wr(M.Phy, Lane + 0x048, 0x00);
        Wr(M.Phy, Lane + 0x04c, 0x00);
        Wr(M.Phy, Lane + 0x050, 0x00);
        Wr(M.Phy, Lane + 0x85c, 0x00);
    }
    StallUs(10);
}

static const struct { USHORT Off; UCHAR Value; } PhyCommon[] = {
    { 0x0000, 0x88 }, { 0x001c, 0x66 }, { 0x01f4, 0x00 }, { 0x0510, 0x81 }, { 0x0514, 0x59 }, { 0x051c, 0x11 },
    { 0x062c, 0x0e }, { 0x0644, 0x22 }, { 0x0688, 0x03 }, { 0x06d4, 0x28 }, { 0x0788, 0x64 }, { 0x078c, 0x64 },
    { 0x0790, 0x50 }, { 0x0794, 0x50 }, { 0x0944, 0x05 }, { 0x0948, 0x05 }, { 0x094c, 0x05 }, { 0x0950, 0x05 },
    /* the 38.4 MHz reference clock to the external PLL */
    { 0x0590, 0x02 }, { 0x07f8, 0xb0 }, { 0x0730, 0x08 },
    { 0x0344, 0xc0 },                               /* delay in L1.2 */
    { 0x0040, 0x04 }, { 0x0204, 0x03 }, { 0x02d4, 0x1f }, { 0x0358, 0x10 },    /* CLKREQ# not followed in L1.2 */
    { 0x0018, 0x01 },                               /* ERIO on */
    { 0x0514, 0x5b }, { 0x0608, 0x0c }, { 0x060c, 0x0f }, { 0x0610, 0x0f }, { 0x0614, 0x0f }, { 0x0618, 0x0f },
    { 0x0510, 0x80 }, { 0x0688, 0x03 }, { 0x0644, 0x23 }, { 0x0624, 0x11 },
    { 0x0630, 0x0f }, { 0x06d0, 0x53 },
}, PhyLane[] = {
    { 0x140, 0x04 }, { 0x144, 0x04 }, { 0x148, 0x04 }, { 0x14c, 0x02 }, { 0x150, 0x00 }, { 0x154, 0x00 },
    { 0x158, 0x00 }, { 0x15c, 0x00 }, { 0x2cc, 0x1c }, { 0x2dc, 0x6c }, { 0x30c, 0x29 }, { 0x3b4, 0x2f },
    { 0xa64, 0x05 }, { 0xa68, 0x05 }, { 0xa84, 0x05 }, { 0xa88, 0x05 }, { 0xa98, 0x00 }, { 0xa9c, 0x00 },
    { 0xaa8, 0x07 }, { 0xab8, 0x00 }, { 0xabc, 0x00 }, { 0xaf8, 0x90 }, { 0xb34, 0x03 }, { 0xbb0, 0x03 },
    { 0xbb4, 0x03 }, { 0xbc0, 0x06 }, { 0xbc4, 0x06 }, { 0xbe8, 0x01 }, { 0xbf8, 0x04 }, { 0xc98, 0x00 },
    { 0xca4, 0x81 },
};

/* returns the locks: bit 0 PLL, 1 CDR, 2 offset calibration, 3 external PLL (Android goes on without them) */
static ULONG PhyConfig(void)
{
    ULONG i, Lane, Locks = 0;

    Wr(M.Phy, 0x032c, 0x3);                         /* the PHY's input clock ungated */
    ClearBits(M.Udbg, 0x710, 1u << 1);              /* the external PLL out of its init */
    ClearBits(M.Udbg, 0x700, 1u << 1);              /* ... and its RESETB overridden */
    if (WaitBit(M.Udbg, 0x704, 3)) {
        Locks |= 8;
    }
    ClearBits(M.Soc, 0x4, 1u << 2);                 /* the PHY's input clock: the external PLL, not TCXO */
    SetBits(M.Soc, 0x4, 0x3u << 4);
    Wr(M.Elbi, ELBI_DEVICE_TYPE, 0x4);              /* root port */
    Wr(M.Elbi, ELBI_SOFT_RESET, 0xf);
    Wr(M.Elbi, ELBI_SOFT_RESET, 0xd);
    StallUs(10);
    Wr(M.Elbi, ELBI_SOFT_RESET, 0xf);
    StallUs(10);
    Wr(M.Elbi, ELBI_PMA_RST1, 1);
    Wr(M.Elbi, ELBI_PMA_RST2, 1);
    Wr(M.Elbi, ELBI_PMA_RST0, 1);
    Wr(M.Elbi, ELBI_PMA_RST1, 0);
    Wr(M.Elbi, ELBI_PMA_RST2, 0);
    Wr(M.Elbi, ELBI_PMA_RST0, 0);
    Wr(M.Elbi, ELBI_SLV_PEND_SEL_NAK, 1);

    for (i = 0; i < ARRAYSIZE(PhyCommon); i++) {
        Wr(M.Phy, PhyCommon[i].Off, PhyCommon[i].Value);
    }
    for (Lane = 0x1000; Lane <= 0x2000; Lane += 0x1000) {
        for (i = 0; i < ARRAYSIZE(PhyLane); i++) {
            Wr(M.Phy, Lane + PhyLane[i].Off, PhyLane[i].Value);
        }
    }

    Wr(M.Pcs, 0x190, 0x100b0604);
    Wr(M.Pcs, 0x154, 0x000700d5);
    Wr(M.Pcs, 0x100, 0x16400000);
    Wr(M.Pcs, 0x104, 0x08600000);
    Wr(M.Pcs, 0x114, 0x18500000);
    Wr(M.Pcs, 0x124, 0x60700000);
    Wr(M.Pcs, 0x174, 0x00000007);
    Wr(M.Pcs, 0x178, 0x00000100);
    Wr(M.Pcs, 0x17c, 0x00000010);

    Wr(M.Elbi, ELBI_PMA_RST1, 1);                   /* the PMA's resets let go */
    StallUs(10);
    Wr(M.Elbi, ELBI_PMA_RST2, 1);
    Wr(M.Elbi, ELBI_PMA_RST0, 1);

    /* (read a lane's width further than channel 1's, as Android's code for this channel does and its trace shows) */
    if (WaitBit(M.Phy, 0x1a80, 0)) {
        Locks |= 1;
    }
    if (WaitBit(M.Phy, 0x25c0, 4)) {
        Locks |= 2;
    }
    if (WaitBit(M.Phy, 0x240c, 7)) {
        Locks |= 4;
    }
    SetBits(M.Udbg, 0x710, 0x3u << 8);              /* the external PLL gated in L2 */
    Wr(M.Phy, 0x132c, 0x0);                         /* (the same shift) */
    Wr(M.Elbi, ELBI_DBI_L1_EXIT_DIS, 1);
    return Locks;
}

/* ---- PCIe channel 0: the root complex ---- */

static void SetupRc(ULONG Gen, ULONG Lanes)
{
    ULONG V;

    /* DesignWare's */
    SetBits(M.Dbi, DBI_MISC_CONTROL, 1);            /* read-only registers writable */
    V = Rd(M.Dbi, RC_EXP_CAP + EXP_LNKCTL2) & ~0xfu;
    Wr(M.Dbi, RC_EXP_CAP + EXP_LNKCTL2, V | 3);
    V = Rd(M.Dbi, RC_EXP_CAP + EXP_LNKCAP) & ~0xfu;
    Wr(M.Dbi, RC_EXP_CAP + EXP_LNKCAP, V | 3);
    V = Rd(M.Dbi, DBI_PORT_LINK_CTRL);
    V &= ~(1u << 7);
    V |= 1u << 5;
    V = (V & ~(0x3fu << 16)) | (0x3u << 16);        /* two lanes */
    Wr(M.Dbi, DBI_PORT_LINK_CTRL, V);
    V = Rd(M.Dbi, DBI_GEN2_CTRL);
    Wr(M.Dbi, DBI_GEN2_CTRL, (V & ~(0x1fu << 8)) | (0x2u << 8));
    Wr(M.Dbi, DBI_MSI_MASK0, 0xfffffffd);
    Wr(M.Dbi, DBI_MSI_ENABLE0, 0xffffffff);
    Wr(M.Dbi, DBI_MSI_ADDR_LO, (ULONG)MSI_PHYS);
    Wr(M.Dbi, DBI_MSI_ADDR_HI, 0);
    Wr(M.Dbi, CFG_BAR(0), 0x00000004);
    Wr(M.Dbi, CFG_BAR(1), 0x00000000);
    V = Rd(M.Dbi, CFG_INTERRUPT);
    Wr(M.Dbi, CFG_INTERRUPT, (V & 0xffff00ffu) | 0x00000100u);
    V = Rd(M.Dbi, CFG_BUSES);
    Wr(M.Dbi, CFG_BUSES, (V & 0xff000000u) | 0x00ff0100u);
    V = Rd(M.Dbi, CFG_COMMAND);
    Wr(M.Dbi, CFG_COMMAND, (V & 0xffff0000u) | 0x107u);
    Wr(M.Dbi, CFG_BAR(0), 0);
    V = Rd(M.Dbi, CFG_CLASS_REV);
    Wr(M.Dbi, CFG_CLASS_REV, (V & 0xffffu) | (0x0604u << 16));
    SetBits(M.Dbi, DBI_GEN2_CTRL, 1u << 17);
    ClearBits(M.Dbi, DBI_MISC_CONTROL, 1);

    /* Samsung's */
    Wr(M.Dbi, DBI_MISC_CONTROL, 1);
    Wr(M.Dbi2, CFG_BAR(0), 0);                      /* the modem's channel only: the root port's BAR0 and ROM BAR off */
    Wr(M.Dbi2, 0x30, 0);
    Wr(M.Dbi, CFG_ID, 0x144du | (0xececu << 16));
    V = Rd(M.Dbi, RC_EXP_CAP + EXP_LNKCAP);
    V &= ~((0x7u << 15) | 0xfu);
    V |= (0x7u << 15) | 3;
    Wr(M.Dbi, RC_EXP_CAP + EXP_LNKCAP, V);
    Wr(M.Dbi, DBI_AUX_CLK_FREQ, 0x1a);
    Wr(M.Dbi, DBI_L1_SUBSTATES, 0xea);
    Wr(M.Dbi, RC_PM_CAP + 4, 0);
    V = Rd(M.Dbi, RC_EXP_CAP + EXP_LNKCTL2) & ~0xfu;
    Wr(M.Dbi, RC_EXP_CAP + EXP_LNKCTL2, V | Gen);
    V = Rd(M.Dbi, RC_EXP_CAP + EXP_DEVCTL2) & ~0xfu;
    Wr(M.Dbi, RC_EXP_CAP + EXP_DEVCTL2, V | 5);

    /* cache coherency, as Android has it for this channel */
    Wr(M.Dbi, DBI_COHERENCY, 0x10101010);
    SetBits(M.Sysreg, 0x704, 0x3);

    ClearBits(M.Elbi, ELBI_HISTORY_CHECK, 1u << 2);
    Wr(M.Elbi, ELBI_STATE_POWER_S, 0xffffffff);
    Wr(M.Elbi, ELBI_STATE_POWER_M, 0xffffffff);
    SetBits(M.Elbi, ELBI_HISTORY_CHECK, 0x3);

    /* the width asked for: one lane for the ROM, two after */
    V = Rd(M.Dbi, DBI_PORT_LINK_CTRL);
    Wr(M.Dbi, DBI_PORT_LINK_CTRL, (V & ~(0x3fu << 16)) | ((Lanes == 2 ? 0x3u : 0x1u) << 16));
    V = Rd(M.Dbi, DBI_GEN2_CTRL);
    Wr(M.Dbi, DBI_GEN2_CTRL, (V & ~(0x1fu << 8)) | (Lanes << 8));
}

static void AtuRegion(ULONG N, ULONG Type, ULONG64 Base, ULONG64 Limit, ULONG64 Target)
{
    volatile UCHAR *R = M.Atu + 0x200 * N;

    Wr(R, ATU_CR1, Type);
    Wr(R, ATU_BASE_LO, (ULONG)Base);
    Wr(R, ATU_BASE_HI, (ULONG)(Base >> 32));
    Wr(R, ATU_LIMIT, (ULONG)Limit);
    Wr(R, ATU_TARGET_LO, (ULONG)Target);
    Wr(R, ATU_TARGET_HI, (ULONG)(Target >> 32));
    Wr(R, ATU_CR2, 1u << 31);
}

static BOOLEAN Train(ULONG Gen, ULONG Lanes)
{
    ULONG Attempt;

    for (Attempt = 1; Attempt <= 10 && !M.Stop; Attempt++) {
        ULONG State = 0, Status, Waited;

        M.Locks = PhyConfig();
        M.Tries = Attempt;
        PmuUpdate(PMU_PCIE0_PHY, 1u << 10, 1u << 10);
        ClearBits(M.Udbg, 0x800, 0x60);
        Wr(M.Phy, 0x032c, 0x0);
        Wr(M.Dbi, DBI_GEN3_RELATED, 0x12000);       /* no equalization (as Android) */
        Perst(1);
        SleepMs(19);                                /* perst-delay-us 18000 */
        SetBits(M.Elbi, ELBI_REQ_EXIT_L1_MODE, 0x11);
        Wr(M.Elbi, ELBI_LINKDOWN_RST_CTRL, 2);
        Wr(M.Elbi, ELBI_XFER_PENDING, 1);
        ClearBits(M.Elbi, ELBI_QCH_SEL, 0xfff);
        Wr(M.Elbi, ELBI_MSTR_PEND_SEL_NAK, 1);
        Wr(M.Elbi, ELBI_DBI_L1_EXIT_DIS, 1);
        SetupRc(Gen, Lanes);
        Wr(M.Elbi, ELBI_LTSSM_ENABLE, 1);
        for (Waited = 0; Waited < 4800; Waited++) {
            State = Rd(M.Elbi, ELBI_LINKUP) & 0x3f;
            if (State == LTSSM_L0) {
                break;
            }
            StallUs(11);
        }
        if (State == LTSSM_L0) {
            if (Gen != 1) {
                SleepMs(3);                         /* the change of speed happens by itself */
            }
            Status = Rd(M.Dbi, RC_EXP_CAP + EXP_LNKCTL_STA);
            M.LinkStatus = Status;
            gDiag[3] = Status | ((ULONG64)Attempt << 32) | ((ULONG64)Gen << 40) | ((ULONG64)M.Locks << 48);
            TRACE("MLNK", Status, ((ULONG64)Attempt << 32) | (M.Locks << 16) | (Gen << 8) | Lanes);
            if (((Status >> 16) & 0xf) >= Gen) {
                return TRUE;
            }
        } else {
            gDiag[3] = ((ULONG64)Attempt << 32) | ((ULONG64)Gen << 40) | ((ULONG64)M.Locks << 48);
            if (Attempt <= 2 || Attempt == 10) {
                TRACE("MLNO", ((ULONG64)Attempt << 32) | State, M.Locks);       /* no L0 this try */
            }
        }
        Perst(0);
        Wr(M.Elbi, ELBI_LTSSM_ENABLE, 0);
    }
    return FALSE;
}

/* The blocks mapped, what stands between the modem and memory said, the pins, the PHY powered down as Android's probe. */
static BOOLEAN PciePrepare(void)
{
    ULONG Hsi1;

    if (!MapIo(&M.Pmu, PMU_HSI1_STATUS & ~0xfffULL, 0x1000)) {
        return FALSE;
    }
    Hsi1 = Rd(M.Pmu, (ULONG)(PMU_HSI1_STATUS & 0xfff));
    TRACE("MPMU", Hsi1, PmuRead(PMU_PCIE0_PHY));    /* HSI1's power (bit 0: on); the PHY's control (bit 0: isolation off) */
    if ((Hsi1 & 1) == 0) {
        return FALSE;                               /* HSI1 is not powered: nothing of it is touched */
    }
    if (!MapIo(&M.Elbi, PCIE0_ELBI, 0x2000) || !MapIo(&M.Soc, PCIE0_SOC, 0x1000) || !MapIo(&M.Udbg, PCIE0_UDBG, 0x1000) ||
        !MapIo(&M.Phy, PCIE0_PHY, 0x3000) || !MapIo(&M.Pcs, PCIE0_PCS, 0x1000) || !MapIo(&M.Sysreg, PCIE0_SYSREG, 0x1000) ||
        !MapIo(&M.Dbi, PCIE0_DBI, 0x1000) || !MapIo(&M.Dbi2, PCIE0_DBI2, 0x1000) || !MapIo(&M.Atu, PCIE0_ATU, 0x1000) ||
        !MapIo(&M.Cfg, PCIE0_CFG, PCIE0_CFG_SIZE) || !MapIo(&M.Sysmmu, PCIE0_SYSMMU, 0x1000) ||
        !MapIo(&M.SysmmuVid, PCIE0_SYSMMU + 0x8000, 0x1000) || !MapIo(&M.S2mpu, PCIE0_S2MPU, 0x1000)) {
        return FALSE;
    }
    /*
     * The DBI is not read here (AkIOS says the root port's identity at this point): the controller's core clock comes
     * from the PHY, which is in the bootloader's state now. Its first access is after the PHY's configuration.
     */
    TRACE("MELB", (Rd(M.Elbi, ELBI_LINKUP) & 0x3f) | ((ULONG64)Rd(M.Elbi, ELBI_SOFT_RESET) << 32), Rd(M.Sysreg, 0x704));
    /* the SysMMU: A control | stream 0's control << 32 (bit 0: translating); the S2MPU: B control | protection << 32 */
    TRACE("MMMU", Rd(M.Sysmmu, 0x0) | ((ULONG64)Rd(M.SysmmuVid, 0x0) << 32),
          Rd(M.S2mpu, 0x0) | ((ULONG64)Rd(M.S2mpu, 0x50) << 32));
    if ((Rd(M.SysmmuVid, 0x0) & 1) != 0) {
        ClearBits(M.SysmmuVid, 0x0, 1);             /* it translates already (nobody here set it up): turned off */
        Wr(M.SysmmuVid, 0x10, 1);
    }
    if ((Rd(M.S2mpu, 0x50) & 0xff) != 0) {
        Wr(M.S2mpu, 0x54, 0xff);                    /* Linux's way without a hypervisor: no stream protected */
        TRACE("MS2O", Rd(M.S2mpu, 0x50), 0);
    }

    /* the pins: PERST# an output, low; CLKREQ# its function, pulled up (gph0-2, -3 are the modem's own) */
    Wr(M.PinHsi1, PIN_DAT, Rd(M.PinHsi1, PIN_DAT) & ~1u);
    Wr(M.PinHsi1, PIN_DRV, (Rd(M.PinHsi1, PIN_DRV) & ~0xffu) | 0x33);
    Wr(M.PinHsi1, PIN_PUD, (Rd(M.PinHsi1, PIN_PUD) & ~0xf0u) | 0x30);
    Wr(M.PinHsi1, PIN_CON, (Rd(M.PinHsi1, PIN_CON) & ~0xffu) | 0x21);

    /* Android's probe: no interrupt of the wrapper, the PHY's isolation off, the PHY powered down */
    Wr(M.Elbi, ELBI_IRQ0_EN, 0);
    Wr(M.Elbi, ELBI_IRQ1_EN, 0);
    Wr(M.Elbi, ELBI_IRQ2_EN, 0);
    PmuUpdate(PMU_PCIE0_PHY, 1, 1);
    PhyPowerDown();
    M.Prepared = TRUE;
    return TRUE;
}

/*
 * The link up: Gen 1 for the modem's ROM (one lane), Gen 3 after (two lanes). True with the link in L0 at that speed,
 * the configuration and memory windows open, the MSI registers set.
 */
static BOOLEAN PcieUp(ULONG Gen)
{
    ULONG Lanes = Gen == 1 ? 1 : 2;

    if (!M.Prepared && !PciePrepare()) {
        return FALSE;
    }
    Wr(M.Soc, 0x0, 0x15);
    PhyPowerUp();
    if (!Train(Gen, Lanes)) {
        return FALSE;
    }
    Wr(M.Elbi, ELBI_IRQ0, Rd(M.Elbi, ELBI_IRQ0));   /* what the wrapper noted meanwhile, cleared */
    Wr(M.Elbi, ELBI_IRQ1, Rd(M.Elbi, ELBI_IRQ1));
    Wr(M.Elbi, ELBI_IRQ2, Rd(M.Elbi, ELBI_IRQ2));
    AtuRegion(0, ATU_TYPE_CFG0, PCIE0_CFG, PCIE0_CFG + PCIE0_CFG_SIZE - 1, 0x01000000);     /* bus 1, device 0 */
    AtuRegion(1, ATU_TYPE_MEM, PCIE0_MEM, PCIE0_MEM + PCIE0_MEM_SIZE - 1, PCIE0_MEM_BUS);
    Wr(M.Elbi, ELBI_XFER_PENDING, 0);
    /* the MSIs: where the modem's writes are caught, no MSI on the wrapper's own line, vectors 0 and 4 to 7 */
    Wr(M.Dbi, DBI_MSI_ADDR_LO, (ULONG)MSI_PHYS);
    Wr(M.Dbi, DBI_MSI_ADDR_HI, 0);
    ClearBits(M.Elbi, ELBI_IRQ2_EN, 1u << 17);
    Wr(M.Dbi, DBI_MSI_ENABLE0, 0xf1);
    Wr(M.Dbi, DBI_MSI_MASK0, 0xffffff0c);
    Wr(M.Pcs, 0x150, 0x300d5);                      /* this channel only: PLL and bias always on */
    M.LinkIsUp = TRUE;
    return TRUE;
}

/* The link down: the far end told (PME_Turn_Off; the modem's ROM never answers it), LTSSM off, PERST# low, the PHY off. */
static void PcieDown(void)
{
    ULONG State, Acked = 0, L2 = 0, i;

    if (!M.Prepared) {
        return;
    }
    State = Rd(M.Elbi, ELBI_LINKUP) & 0x3f;
    M.LinkIsUp = FALSE;
    ClearBits(M.Elbi, ELBI_IRQ1_EN, 0x400);
    if (State >= 0x0d && State <= 0x14) {
        Wr(M.Elbi, ELBI_REQ_EXIT_L1, 1);
        Wr(M.Elbi, ELBI_REQ_EXIT_L1_MODE, (Rd(M.Elbi, ELBI_REQ_EXIT_L1_MODE) & ~0x1u) | 0x10);
        Wr(M.Elbi, ELBI_XMIT_PME_TURNOFF, 1);
        for (i = 0; i < 2000 && !Acked; i++) {
            Acked = (Rd(M.Elbi, ELBI_IRQ0) >> 29) & 1;
            StallUs(10);
        }
        Wr(M.Elbi, ELBI_XMIT_PME_TURNOFF, 0);
        for (i = 0; i < 2000 && !L2; i++) {
            L2 = (Rd(M.Elbi, ELBI_LINKUP) & 0x3f) == 0x15;
            StallUs(10);
        }
    }
    TRACE("MLDN", State, Acked | (L2 << 1));        /* the LTSSM as it was; bit 0 turn-off acknowledged, 1 L2 reached */
    ClearBits(M.Elbi, ELBI_HISTORY_CHECK, 0x3);
    Perst(0);
    ClearBits(M.Soc, 0x0, 0x3);
    Wr(M.Elbi, ELBI_LTSSM_ENABLE, 0);
    ClearBits(M.Elbi, ELBI_SOFT_RESET, 0x2);        /* soft power reset */
    StallUs(20);
    SetBits(M.Elbi, ELBI_SOFT_RESET, 0x2);
    PhyPowerDown();
}

/* the endpoint's configuration space (bus 1, device 0, function 0) through region 0 */
static ULONG EpRead(ULONG Reg)
{
    ULONG V;

    if (!M.LinkIsUp) {
        return 0xffffffff;
    }
    Wr(M.Elbi, ELBI_XFER_PENDING, 1);
    V = Rd(M.Cfg, Reg & 0xffc);
    Wr(M.Elbi, ELBI_XFER_PENDING, 0);
    return V;
}

static void EpWrite(ULONG Reg, ULONG Value)
{
    if (!M.LinkIsUp) {
        return;
    }
    Wr(M.Elbi, ELBI_XFER_PENDING, 1);
    Wr(M.Cfg, Reg & 0xffc, Value);
    Wr(M.Elbi, ELBI_XFER_PENDING, 0);
}

/* the MSIs that arrived (group 0's status: bit 4 the modem's message, bit 5 its status), read and cleared */
static ULONG MsiTake(void)
{
    ULONG S;

    if (!M.LinkIsUp) {
        return 0;
    }
    S = Rd(M.Dbi, DBI_MSI_STATUS0);
    if (S != 0) {
        Wr(M.Dbi, DBI_MSI_STATUS0, S);
    }
    return S;
}

/* ---- the files ---- */

static void PathOf(PCWSTR Name, UNICODE_STRING *Path, WCHAR *Buffer, USHORT Bytes)
{
    Path->Buffer = Buffer;
    Path->Length = 0;
    Path->MaximumLength = Bytes;
    if (Name[0] != L'\\') {                     /* (a whole path: as it is) */
        (void)RtlAppendUnicodeStringToString(Path, &M.DirU);
    }
    (void)RtlAppendUnicodeToString(Path, Name);
}

static NTSTATUS FileOpen(PCWSTR Name, HANDLE *File, ULONG64 *Size)
{
    WCHAR Buffer[260];
    UNICODE_STRING Path;
    OBJECT_ATTRIBUTES Oa;
    IO_STATUS_BLOCK Io;
    FILE_STANDARD_INFORMATION Info;
    NTSTATUS Status;

    *File = NULL;
    *Size = 0;
    PathOf(Name, &Path, Buffer, sizeof(Buffer));
    InitializeObjectAttributes(&Oa, &Path, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    Status = ZwCreateFile(File, GENERIC_READ | SYNCHRONIZE, &Oa, &Io, NULL, FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ,
                          FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0);
    if (!NT_SUCCESS(Status)) {
        *File = NULL;
        return Status;
    }
    Status = ZwQueryInformationFile(*File, &Io, &Info, sizeof(Info), FileStandardInformation);
    if (!NT_SUCCESS(Status)) {
        ZwClose(*File);
        *File = NULL;
        return Status;
    }
    *Size = (ULONG64)Info.EndOfFile.QuadPart;
    return STATUS_SUCCESS;
}

static NTSTATUS FileRead(HANDLE File, ULONG64 Offset, UCHAR *Data, ULONG Length)
{
    IO_STATUS_BLOCK Io;
    LARGE_INTEGER At;
    NTSTATUS Status;

    At.QuadPart = (LONGLONG)Offset;
    Status = ZwReadFile(File, NULL, NULL, NULL, &Io, Data, Length, &At, NULL);
    if (NT_SUCCESS(Status) && Io.Information != Length) {
        Status = STATUS_END_OF_FILE;
    }
    return Status;
}

/* a whole small file (the NV files, the handover block), Least to Most bytes */
static NTSTATUS ReadWholeFile(PCWSTR Name, ULONG Least, ULONG Most, UCHAR **Data, ULONG *Size)
{
    HANDLE File;
    ULONG64 Bytes;
    NTSTATUS Status;
    UCHAR *Buffer;

    *Data = NULL;
    *Size = 0;
    Status = FileOpen(Name, &File, &Bytes);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    if (Bytes < Least || Bytes > Most) {
        ZwClose(File);
        return STATUS_FILE_INVALID;
    }
    Buffer = (UCHAR *)ExAllocatePool2 (POOL_FLAG_PAGED, (SIZE_T)Bytes + 8, POOL_TAG);
    if (Buffer == NULL) {
        ZwClose(File);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    Status = FileRead(File, 0, Buffer, (ULONG)Bytes);
    ZwClose(File);
    if (!NT_SUCCESS(Status)) {
        ExFreePoolWithTag(Buffer, POOL_TAG);
        return Status;
    }
    *Data = Buffer;
    *Size = (ULONG)Bytes;
    return STATUS_SUCCESS;
}

/*
 * The firmware directory, made if missing (r82: the saves failed c000003a: with this phone's files read from Android's
 * partitions nothing had ever put the directory there).
 */
static NTSTATUS DirMake(void)
{
    UNICODE_STRING Dir = M.DirU;
    OBJECT_ATTRIBUTES Oa;
    IO_STATUS_BLOCK Io;
    HANDLE H;
    NTSTATUS Status;

    while (Dir.Length >= sizeof(WCHAR) && Dir.Buffer[Dir.Length / sizeof(WCHAR) - 1] == L'\\') {
        Dir.Length -= sizeof(WCHAR);                /* (no trailing backslash on a directory name) */
    }
    Io.Information = 0;
    InitializeObjectAttributes(&Oa, &Dir, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    Status = ZwCreateFile(&H, FILE_LIST_DIRECTORY | SYNCHRONIZE, &Oa, &Io, NULL, FILE_ATTRIBUTE_NORMAL,
                          FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN_IF,
                          FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
    if (NT_SUCCESS(Status)) {
        ZwClose(H);
    }
    TRACE("MDIR", (ULONG)Status, Io.Information);
    return Status;
}

static NTSTATUS WriteWholeFile(PCWSTR Name, const UCHAR *Data, ULONG Length)
{
    WCHAR Buffer[260];
    UNICODE_STRING Path;
    OBJECT_ATTRIBUTES Oa;
    IO_STATUS_BLOCK Io;
    LARGE_INTEGER At;
    HANDLE File;
    NTSTATUS Status;

    PathOf(Name, &Path, Buffer, sizeof(Buffer));
    InitializeObjectAttributes(&Oa, &Path, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    Status = ZwCreateFile(&File, GENERIC_WRITE | SYNCHRONIZE, &Oa, &Io, NULL, FILE_ATTRIBUTE_NORMAL, 0, FILE_OVERWRITE_IF,
                          FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE | FILE_WRITE_THROUGH, NULL, 0);
    if (Status == STATUS_OBJECT_PATH_NOT_FOUND && NT_SUCCESS(DirMake())) {
        Status = ZwCreateFile(&File, GENERIC_WRITE | SYNCHRONIZE, &Oa, &Io, NULL, FILE_ATTRIBUTE_NORMAL, 0,
                              FILE_OVERWRITE_IF, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE |
                              FILE_WRITE_THROUGH, NULL, 0);
    }
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    At.QuadPart = 0;
    Status = ZwWriteFile(File, NULL, NULL, NULL, &Io, (PVOID)Data, Length, &At, NULL);
    ZwClose(File);
    return Status;
}

/* ---- this phone's files, from Android's partitions ---- */

static const ULONG ShaK[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
};
#define SHA_ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void Sha256Block(ULONG *H, const UCHAR *P)
{
    ULONG W[64], S[8], i, T1, T2;

    for (i = 0; i < 16; i++) {
        W[i] = ((ULONG)P[4 * i] << 24) | ((ULONG)P[4 * i + 1] << 16) | ((ULONG)P[4 * i + 2] << 8) | P[4 * i + 3];
    }
    for (i = 16; i < 64; i++) {
        W[i] = W[i - 16] + (SHA_ROR(W[i - 15], 7) ^ SHA_ROR(W[i - 15], 18) ^ (W[i - 15] >> 3)) + W[i - 7] +
               (SHA_ROR(W[i - 2], 17) ^ SHA_ROR(W[i - 2], 19) ^ (W[i - 2] >> 10));
    }
    for (i = 0; i < 8; i++) {
        S[i] = H[i];
    }
    for (i = 0; i < 64; i++) {
        T1 = S[7] + (SHA_ROR(S[4], 6) ^ SHA_ROR(S[4], 11) ^ SHA_ROR(S[4], 25)) + ((S[4] & S[5]) ^ (~S[4] & S[6])) +
             ShaK[i] + W[i];
        T2 = (SHA_ROR(S[0], 2) ^ SHA_ROR(S[0], 13) ^ SHA_ROR(S[0], 22)) + ((S[0] & S[1]) ^ (S[0] & S[2]) ^ (S[1] & S[2]));
        S[7] = S[6];
        S[6] = S[5];
        S[5] = S[4];
        S[4] = S[3] + T1;
        S[3] = S[2];
        S[2] = S[1];
        S[1] = S[0];
        S[0] = T1 + T2;
    }
    for (i = 0; i < 8; i++) {
        H[i] += S[i];
    }
}

/* SHA-256 of a buffer: what sha256sum says of the same bytes on a PC (only its first bytes are ever traced) */
static void Sha256(const UCHAR *Data, ULONG Length, UCHAR *Digest)
{
    ULONG H[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
    UCHAR Tail[128];
    ULONG Done, Rest, TailBytes, i;
    ULONG64 Bits = (ULONG64)Length * 8;

    for (Done = 0; Length - Done >= 64; Done += 64) {
        Sha256Block(H, Data + Done);
    }
    Rest = Length - Done;
    RtlZeroMemory(Tail, sizeof(Tail));
    RtlCopyMemory(Tail, Data + Done, Rest);
    Tail[Rest] = 0x80;
    TailBytes = Rest < 56 ? 64 : 128;
    for (i = 0; i < 8; i++) {
        Tail[TailBytes - 1 - i] = (UCHAR)(Bits >> (8 * i));
    }
    Sha256Block(H, Tail);
    if (TailBytes == 128) {
        Sha256Block(H, Tail + 64);
    }
    for (i = 0; i < 32; i++) {
        Digest[i] = (UCHAR)(H[i / 4] >> (24 - 8 * (i % 4)));
    }
    RtlSecureZeroMemory(Tail, sizeof(Tail));
}

/* a digest's first four bytes as sha256sum prints them (its first eight digits) */
static ULONG HashWord(const UCHAR *Digest)
{
    return ((ULONG)Digest[0] << 24) | ((ULONG)Digest[1] << 16) | ((ULONG)Digest[2] << 8) | Digest[3];
}

static void BufferFree(UCHAR **Data, ULONG Size)
{
    if (*Data != NULL) {
        RtlSecureZeroMemory(*Data, Size);
        ExFreePoolWithTag(*Data, POOL_TAG);
        *Data = NULL;
    }
}

/* \??\Android_<partition> and Path (names between '/'), Woa64AndroidVol's link to a partition of Android's */
static BOOLEAN PartPath(ULONG Part, const char *Path, WCHAR *Buffer, ULONG Chars)
{
    static const PCWSTR Names[PART_COUNT] = { L"efs", L"efs_backup", L"modem_userdata", L"persist", L"modem_a", L"modem_b" };
    UNICODE_STRING S;
    ULONG n;

    S.Buffer = Buffer;
    S.Length = 0;
    S.MaximumLength = (USHORT)((Chars - 1) * sizeof(WCHAR));
    (void)RtlAppendUnicodeToString(&S, L"\\??\\Android_");
    (void)RtlAppendUnicodeToString(&S, Names[Part]);
    for (n = 0; Path[n] != 0; n++) {
        if (S.Length + sizeof(WCHAR) > S.MaximumLength || (UCHAR)Path[n] >= 0x80) {
            return FALSE;
        }
        S.Buffer[S.Length / sizeof(WCHAR)] = Path[n] == '/' ? L'\\' : (WCHAR)Path[n];
        S.Length += sizeof(WCHAR);
    }
    S.Buffer[S.Length / sizeof(WCHAR)] = 0;
    return TRUE;
}

/*
 * Android's partitions, once: up to 30 s for Woa64AndroidVol to make them (at boot it may start after this driver).
 * Traced (MFSD): whether efs came, and after how many tries.
 */
static void PartsWait(void)
{
    WCHAR Buffer[64];
    HANDLE File;
    NTSTATUS Status = STATUS_OBJECT_PATH_NOT_FOUND;
    ULONG Try;

    if (M.PartsWaited) {
        return;
    }
    M.PartsWaited = TRUE;
    (void)PartPath(PART_EFS, "/", Buffer, RTL_NUMBER_OF(Buffer));     /* its root directory */
    for (Try = 0; Try < PARTS_WAIT_TRIES && !M.Stop; Try++) {
        OBJECT_ATTRIBUTES Oa;
        IO_STATUS_BLOCK Io;
        UNICODE_STRING Path;

        RtlInitUnicodeString(&Path, Buffer);
        InitializeObjectAttributes(&Oa, &Path, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
        Status = ZwCreateFile(&File, FILE_LIST_DIRECTORY | SYNCHRONIZE, &Oa, &Io, NULL, 0,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN,
                              FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
        if (NT_SUCCESS(Status)) {
            ZwClose(File);
            break;
        }
        if (Status != STATUS_OBJECT_PATH_NOT_FOUND && Status != STATUS_OBJECT_NAME_NOT_FOUND) {
            break;                                  /* there, but not readable: no use waiting */
        }
        {
            LARGE_INTEGER Wait;

            Wait.QuadPart = -500 * 10000LL;
            (void)KeDelayExecutionThread(KernelMode, FALSE, &Wait);
        }
    }
    TRACE("MFSD", (ULONG)Status, Try);
}

/* a whole small file of one of Android's partitions, Least to Most bytes */
static NTSTATUS PartFile(ULONG Part, const char *Path, ULONG Least, ULONG Most, UCHAR **Data, ULONG *Size)
{
    WCHAR Buffer[128];
    NTSTATUS Status;

    *Data = NULL;
    *Size = 0;
    if (!PartPath(Part, Path, Buffer, RTL_NUMBER_OF(Buffer))) {
        return STATUS_OBJECT_NAME_INVALID;
    }
    PartsWait();
    Status = ReadWholeFile(Buffer, Least, Most, Data, Size);
    if (!NT_SUCCESS(Status)) {
        TRACE("MFSX", Part, (ULONG)Status);         /* not from here: the open's or the read's status */
    }
    return Status;
}

/*
 * One of this phone's own files: from Android's partition (the first of its two that gives it), else the firmware
 * directory's file. Said: which file, where it came from, its size and its hash's first bytes. Digest: 32 bytes.
 */
static NTSTATUS PhoneFile(ULONG Which, ULONG Least, ULONG Most, UCHAR **Data, ULONG *Size, ULONG *Source, UCHAR *Digest)
{
    static const struct {
        PCWSTR File;
        const char *Path;
        UCHAR Part[2];
    } Files[] = {
        { L"nv_normal.bin", "/nv_normal.bin", { PART_EFS, PART_EFS_BACKUP } },
        { L"nv_protected.bin", "/nv_protected.bin", { PART_EFS, PART_EFS_BACKUP } },
        { L"replay_region.bin", "/replay_region.bin", { PART_MODEM_USERDATA, PART_NONE } },
        { NULL, "/modem/cpsha", { PART_PERSIST, PART_NONE } },
    };
    NTSTATUS Status = STATUS_OBJECT_NAME_NOT_FOUND;
    UCHAR Hash[32];
    ULONG i;

    *Data = NULL;
    *Size = 0;
    *Source = 0;
    for (i = 0; i < 2 && M.UseParts && *Source == 0; i++) {
        if (Files[Which].Part[i] != PART_NONE) {
            Status = PartFile(Files[Which].Part[i], Files[Which].Path, Least, Most, Data, Size);
            if (NT_SUCCESS(Status)) {
                *Source = Files[Which].Part[i] + 1u;
            }
        }
    }
    if (*Source == 0 && Files[Which].File != NULL) {
        Status = ReadWholeFile(Files[Which].File, Least, Most, Data, Size);
        if (NT_SUCCESS(Status)) {
            *Source = SOURCE_FILE;
        }
    }
    if (*Source == 0) {
        TRACE("MFSF", Which, (ULONG)Status);        /* nowhere */
        return Status;
    }
    Sha256(*Data, *Size, Hash);
    TRACE("MFSF", Which | (*Source << 8), *Size | ((ULONG64)HashWord(Hash) << 32));
    if (Digest != NULL) {
        RtlCopyMemory(Digest, Hash, sizeof(Hash));
    }
    return STATUS_SUCCESS;
}

/*
 * An NV file for the download (Which: PF_NV_NORMAL, PF_NV_PROTECTED), at least Need bytes: the original (Android's, or
 * the firmware directory's), or what the modem saved under Windows when that is the newer of the two. A save is
 * newer when its mark says it was made while this very original was current; it is whole when the mark's size and
 * hash are its own. Said (MFSS): 0 no save, 1 the save is sent, 2 no mark or not this file's (torn, replaced),
 * 3 the original has changed since (Android ran: its copy wins), 4 too short for the table.
 */
static NTSTATUS NvFile(ULONG Which, ULONG Need, UCHAR **Data, ULONG *Size)
{
    PCWSTR SavedName = Which == PF_NV_NORMAL ? L"nv_normal.saved.bin" : L"nv_protected.saved.bin";
    PCWSTR MarkName = Which == PF_NV_NORMAL ? L"nv_normal.saved.id" : L"nv_protected.saved.id";
    UCHAR Hash[32], *Saved = NULL, *MarkData = NULL;
    ULONG Source, SavedSize = 0, MarkSize = 0, Verdict = 0;
    NV_MARK Mark;
    NTSTATUS Status;

    M.NvBase[Which].Known = FALSE;
    Status = PhoneFile(Which, 1, NV_MOST, Data, Size, &Source, Hash);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    M.NvBase[Which].Known = TRUE;
    M.NvBase[Which].Size = *Size;
    RtlCopyMemory(M.NvBase[Which].Hash, Hash, sizeof(M.NvBase[Which].Hash));
    if (!M.PreferSaved || !NT_SUCCESS(ReadWholeFile(SavedName, 1, NV_MOST, &Saved, &SavedSize))) {
        TRACE("MFSS", Which, 0);
        return STATUS_SUCCESS;
    }
    RtlZeroMemory(&Mark, sizeof(Mark));
    if (NT_SUCCESS(ReadWholeFile(MarkName, sizeof(Mark), sizeof(Mark), &MarkData, &MarkSize))) {
        RtlCopyMemory(&Mark, MarkData, sizeof(Mark));
        BufferFree(&MarkData, MarkSize);
    }
    Sha256(Saved, SavedSize, Hash);
    if (Mark.Magic != NV_MARK_MAGIC || Mark.Size != SavedSize ||
        RtlCompareMemory(Mark.Hash, Hash, sizeof(Mark.Hash)) != sizeof(Mark.Hash)) {
        Verdict = 2;
    } else if (Mark.BaseSize != M.NvBase[Which].Size ||
               RtlCompareMemory(Mark.BaseHash, M.NvBase[Which].Hash, sizeof(Mark.BaseHash)) != sizeof(Mark.BaseHash)) {
        Verdict = 3;
    } else if (SavedSize < Need) {
        Verdict = 4;
    } else {
        Verdict = 1;
    }
    TRACE("MFSS", Which | (Verdict << 8), SavedSize | ((ULONG64)HashWord(Hash) << 32));
    if (Verdict == 1) {
        BufferFree(Data, *Size);
        *Data = Saved;
        *Size = SavedSize;
    } else {
        BufferFree(&Saved, SavedSize);
    }
    return STATUS_SUCCESS;
}

/* the mark beside an NV file just saved (Index 0: normal, 1: protected); without one the save is never sent */
static void NvMarkWrite(ULONG Index, const UCHAR *Data, ULONG Size)
{
    UCHAR Hash[32];
    NV_MARK Mark;

    if (!M.NvBase[Index].Known) {
        return;
    }
    Sha256(Data, Size, Hash);
    RtlZeroMemory(&Mark, sizeof(Mark));
    Mark.Magic = NV_MARK_MAGIC;
    Mark.Size = Size;
    RtlCopyMemory(Mark.Hash, Hash, sizeof(Mark.Hash));
    Mark.BaseSize = M.NvBase[Index].Size;
    RtlCopyMemory(Mark.BaseHash, M.NvBase[Index].Hash, sizeof(Mark.BaseHash));
    (void)WriteWholeFile(Index == 0 ? L"nv_normal.saved.id" : L"nv_protected.saved.id", (const UCHAR *)&Mark, sizeof(Mark));
}

/*
 * Step 1 alone (nothing is written anywhere, the modem is not touched): each of this phone's files fetched as the
 * later steps would and let go again, so that a first boot shows where they come from (MFSD Android's partitions
 * there, MFSX a file not read, MFSF each file: compare the hash prefixes with sha256sum of the files pulled through
 * Android). efs_backup,
 * which the later steps only turn to when efs fails, is tried as well (MFSB: 0, or its nv_normal.bin's size and hash
 * prefix; MFSS says whether a save of the modem's would be sent).
 */
static void PhoneFilesProbe(void)
{
    UCHAR *Data = NULL, Hash[32];
    ULONG Size = 0, Source = 0, Which;

    for (Which = PF_NV_NORMAL; Which <= PF_CPSHA && !M.Stop; Which++) {
        NTSTATUS Status = Which <= PF_NV_PROTECTED ? NvFile(Which, 1, &Data, &Size)
                                                   : PhoneFile(Which, 1, NV_MOST, &Data, &Size, &Source, NULL);

        if (NT_SUCCESS(Status)) {
            BufferFree(&Data, Size);
        }
    }
    if (M.UseParts && NT_SUCCESS(PartFile(PART_EFS_BACKUP, "/nv_normal.bin", 1, NV_MOST, &Data, &Size))) {
        Sha256(Data, Size, Hash);
        TRACE("MFSB", Size, HashWord(Hash));
        BufferFree(&Data, Size);
    } else {
        TRACE("MFSB", 0, 0);
    }
    M.NvBase[0].Known = M.NvBase[1].Known = FALSE;
}

/* the handover block's last field from Android's persist partition, when it is there: 64 hexadecimal characters */
static BOOLEAN HandoverCpsha(UCHAR *Handover)
{
    UCHAR *Sha = NULL;
    ULONG Size = 0, Source = 0, i, Hex = 1, Same;

    if (!M.UseParts || !NT_SUCCESS(PhoneFile(PF_CPSHA, CPSHA_SIZE, CPSHA_SIZE, &Sha, &Size, &Source, NULL))) {
        return FALSE;
    }
    for (i = 0; i < CPSHA_SIZE; i++) {
        UCHAR C = Sha[i];

        if (!((C >= '0' && C <= '9') || (C >= 'a' && C <= 'f') || (C >= 'A' && C <= 'F'))) {
            Hex = 0;
        }
    }
    Same = RtlCompareMemory(Handover + HANDOVER_CPSHA, Sha, CPSHA_SIZE) == CPSHA_SIZE;
    TRACE("MFSH", Same | (Hex << 1), Source);       /* bit 0: handover.bin had the same; bit 1: taken (it is hex text) */
    if (Hex) {
        RtlCopyMemory(Handover + HANDOVER_CPSHA, Sha, CPSHA_SIZE);
    }
    BufferFree(&Sha, Size);
    return Hex != 0;
}

/*
 * The handover block built here, as Android's cbd builds it (update_handover_block_info): the board's values and
 * the IMEIs from the device tree Google's bootloader makes at every boot (/chosen/plat, /chosen/config), which the
 * firmware hands over as the ACPI table "W64C" (akitawoa64Pkg Woa64Chosen.h), the last 64 bytes from persist's
 * /modem/cpsha. Layout (little endian): 0x00 version 1, 0x04 platform, 0x08 hwinfo (0), 0x0c major, 0x10 minor (16),
 * 0x14 modem_sku, 0x18 modem_hw (16), 0x1c factory-mode magic (0), 0x20 EFS-clear magic (0), 0x24 modem_flag (0: no
 * /chosen/config/modem_flag on this phone), 0x28 rf_sub, 0x2c rfid, 0x30 product (16), 0x34 stage, 0x38 variant (16),
 * 0x3c userdebug magic (0), 0x40 imei1[16], 0x50 imei2[16], 0x60 cpsha[64]. Nothing of it is ever traced.
 */
#define W64C_SIGNATURE          0x43343657u     /* "W64C" */
#define W64C_ACPI_HEADER        36u
#define W64C_RECORD_HEADER      32u
#define W64C_ENTRY_HEADER       40u             /* Name[32], Length, Reserved */
#define W64C_TABLE_MOST         4096u

typedef struct {
    ULONG ProviderSignature;
    ULONG Action;
    ULONG TableID;
    ULONG TableBufferLength;
    UCHAR TableBuffer[1];
} WOA64_FIRMWARE_TABLE_QUERY;

NTSYSAPI NTSTATUS NTAPI ZwQuerySystemInformation(ULONG Class, PVOID Buffer, ULONG Length, PULONG Returned);

static const char *const gPlatNames[] = {
    "plat/platform", "plat/product", "plat/stage", "plat/major", "plat/minor", "plat/variant",
    "plat/modem_sku", "plat/modem_hw", "plat/rf_sub", "plat/rfid"
};

static ULONG Get32(const UCHAR *P)
{
    return (ULONG)P[0] | ((ULONG)P[1] << 8) | ((ULONG)P[2] << 16) | ((ULONG)P[3] << 24);
}

static void Set32(UCHAR *P, ULONG V)
{
    P[0] = (UCHAR)V; P[1] = (UCHAR)(V >> 8); P[2] = (UCHAR)(V >> 16); P[3] = (UCHAR)(V >> 24);
}

static void Set16(UCHAR *P, ULONG V)
{
    P[0] = (UCHAR)V; P[1] = (UCHAR)(V >> 8);
}

static BOOLEAN NameIs(const UCHAR *Name, const char *Want)
{
    ULONG i;

    for (i = 0; i < 32 && Want[i] != 0; i++) {
        if (Name[i] != (UCHAR)Want[i]) {
            return FALSE;
        }
    }
    return i < 32 && Name[i] == 0;
}

/* the block from W64C (and persist): Found bit n = gPlatNames[n], bit 10/11 = imei1/2, bit 12 = cpsha; TRUE if whole */
static BOOLEAN HandoverBuild(UCHAR *Block, ULONG *Found)
{
    WOA64_FIRMWARE_TABLE_QUERY *Q;
    ULONG QuerySize = FIELD_OFFSET(WOA64_FIRMWARE_TABLE_QUERY, TableBuffer) + W64C_TABLE_MOST, Returned = 0;
    ULONG Plat[10] = { 0 }, Length, Count, Status, Pos, i, n;
    const UCHAR *T, *R;
    NTSTATUS Nt;

    *Found = 0;
    RtlZeroMemory(Block, IPC_HANDOVER_SIZE);
    Q = (WOA64_FIRMWARE_TABLE_QUERY *)ExAllocatePool2 (POOL_FLAG_PAGED, QuerySize, POOL_TAG);
    if (Q == NULL) {
        return FALSE;
    }
    RtlZeroMemory(Q, QuerySize);
    Q->ProviderSignature = 0x41435049u;              /* ACPI */
    Q->Action = 1;                                   /* SystemFirmwareTable_Get */
    Q->TableID = W64C_SIGNATURE;
    Q->TableBufferLength = W64C_TABLE_MOST;
    Nt = ZwQuerySystemInformation(76, Q, QuerySize, &Returned);   /* SystemFirmwareTableInformation */
    T = Q->TableBuffer;
    Length = Q->TableBufferLength;
    if (!NT_SUCCESS(Nt) || Length < W64C_ACPI_HEADER + W64C_RECORD_HEADER || Length > W64C_TABLE_MOST ||
        Get32(T) != W64C_SIGNATURE) {
        TRACE("M2HT", (ULONG)Nt, Length);            /* no W64C table from the firmware */
        BufferFree((UCHAR **)&Q, QuerySize);
        return FALSE;
    }
    R = T + W64C_ACPI_HEADER;
    Length -= W64C_ACPI_HEADER;
    Status = Get32(R + 20);
    Count = Get32(R + 24);
    if (Get32(R) != W64C_SIGNATURE || Get32(R + 4) > Length) {
        TRACE("M2HT", 0xbad, Length);
        BufferFree((UCHAR **)&Q, QuerySize);
        return FALSE;
    }
    Length = Get32(R + 4);
    for (Pos = W64C_RECORD_HEADER, n = 0; n < Count && Pos + W64C_ENTRY_HEADER <= Length; n++) {
        const UCHAR *E = R + Pos;
        ULONG L = Get32(E + 32);

        if (L > Length - Pos - W64C_ENTRY_HEADER) {
            break;
        }
        for (i = 0; i < 10; i++) {
            if (L == 4 && NameIs(E, gPlatNames[i])) {          /* big-endian cells, as in the tree */
                Plat[i] = ((ULONG)E[40] << 24) | ((ULONG)E[41] << 16) | ((ULONG)E[42] << 8) | E[43];
                *Found |= 1u << i;
            }
        }
        if (L == 16 && NameIs(E, "config/imei1")) {
            RtlCopyMemory(Block + 0x40, E + 40, 16);
            *Found |= 1u << 10;
        }
        if (L == 16 && NameIs(E, "config/imei2")) {
            RtlCopyMemory(Block + 0x50, E + 40, 16);
            *Found |= 1u << 11;
        }
        Pos += W64C_ENTRY_HEADER + ((L + 7) & ~7u);
    }
    BufferFree((UCHAR **)&Q, QuerySize);

    Set32(Block + 0x00, 1);
    Set32(Block + 0x04, Plat[0]);
    Set32(Block + 0x0c, Plat[3]);
    Set16(Block + 0x10, Plat[4]);
    Set32(Block + 0x14, Plat[6]);
    Set16(Block + 0x18, Plat[7]);
    Set32(Block + 0x28, Plat[8]);
    Set32(Block + 0x2c, Plat[9]);
    Set16(Block + 0x30, Plat[1]);
    Set32(Block + 0x34, Plat[2]);
    Set16(Block + 0x38, Plat[5]);
    if (HandoverCpsha(Block)) {
        *Found |= 1u << 12;
    }
    {
        UCHAR Hash[32];

        Sha256(Block, IPC_HANDOVER_SIZE, Hash);
        TRACE("M2HB", *Found | (Status << 16), Count | ((ULONG64)HashWord(Hash) << 32));   /* 0x1fff = all; hash prefix */
    }
    return *Found == 0x1fffu;
}

/* the block to write: built (W64C + persist), else handover.bin; *Source 1 built, 2 file. Compared when both exist. */
static NTSTATUS HandoverGet(UCHAR **Block, ULONG *Source)
{
    UCHAR *Built, *File = NULL;
    ULONG Found = 0, FileSize = 0;
    BOOLEAN Whole;
    NTSTATUS Nt;

    *Block = NULL;
    *Source = 0;
    Built = (UCHAR *)ExAllocatePool2 (POOL_FLAG_PAGED, IPC_HANDOVER_SIZE, POOL_TAG);
    if (Built == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    Whole = HandoverBuild(Built, &Found);
    Nt = ReadWholeFile(L"handover.bin", IPC_HANDOVER_SIZE, IPC_HANDOVER_SIZE, &File, &FileSize);
    if (NT_SUCCESS(Nt) && Whole) {
        /* both: bit 0 the same as the file, bit 1 the same but for cpsha (bytes 0x60..) */
        ULONG Same = (RtlCompareMemory(Built, File, IPC_HANDOVER_SIZE) == IPC_HANDOVER_SIZE ? 1u : 0u) |
                     (RtlCompareMemory(Built, File, HANDOVER_CPSHA) == HANDOVER_CPSHA ? 2u : 0u);
        TRACE("M2HC", Same, 0);
    }
    if (Whole) {
        BufferFree(&File, FileSize);
        *Block = Built;
        *Source = 1;
        return STATUS_SUCCESS;
    }
    BufferFree(&Built, IPC_HANDOVER_SIZE);
    if (NT_SUCCESS(Nt)) {
        HandoverCpsha(File);
        *Block = File;
        *Source = 2;
    }
    return Nt;
}

/* ---- modem.bin: Android's modem_a (else modem_b, ext4), else the file in FirmwareDir ---- */

static void FwClose(void)
{
    if (M.FwFile != NULL) {
        ZwClose(M.FwFile);
        M.FwFile = NULL;
    }
    M.FwSource = 0;
    M.FwSize = 0;
}

static NTSTATUS FwRead(ULONG64 Offset, UCHAR *Data, ULONG Length)
{
    if (M.FwFile != NULL) {
        return FileRead(M.FwFile, Offset, Data, Length);
    }
    return STATUS_INVALID_DEVICE_STATE;
}

/* modem.bin in one of Android's modem partitions, as a file (Woa64AndroidVol + Woa64Ext4: read only) */
static BOOLEAN FwOpenPart(ULONG Part)
{
    WCHAR Buffer[128];
    NTSTATUS Status;

    if (!PartPath(Part, FW_PATH, Buffer, RTL_NUMBER_OF(Buffer))) {
        return FALSE;
    }
    PartsWait();
    Status = FileOpen(Buffer, &M.FwFile, &M.FwSize);
    TRACE("MFW1", Part, ((ULONG64)(ULONG)Status << 32) | (ULONG)M.FwSize);   /* the open's status, the size */
    if (!NT_SUCCESS(Status)) {
        M.FwFile = NULL;
        M.FwSize = 0;
        return FALSE;
    }
    M.FwSource = Part == PART_MODEM_A ? 2 : 3;
    return TRUE;
}

/* the dry run (Steps 1): all of modem.bin read and hashed (compare with sha256sum on a PC), and how long it took */
static void FwProbe(void)
{
    ULONG H[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
    UCHAR *Buffer, Tail[128], Digest[32];
    ULONG64 At = 0, T0 = KeQueryInterruptTime(), Bits = M.FwSize * 8;
    ULONG i, Rest, TailBytes;
    const ULONG Step = 0x10000;

    if (M.FwSource == 0 || M.FwSize == 0) {
        return;
    }
    Buffer = (UCHAR *)ExAllocatePool2 (POOL_FLAG_PAGED, Step, POOL_TAG);
    if (Buffer == NULL) {
        return;
    }
    while (At + Step <= M.FwSize && !M.Stop) {
        if (!NT_SUCCESS(FwRead(At, Buffer, Step))) {
            TRACE("MFWH", 0xbad, At);
            ExFreePoolWithTag(Buffer, POOL_TAG);
            return;
        }
        for (i = 0; i < Step; i += 64) {
            Sha256Block(H, Buffer + i);
        }
        At += Step;
    }
    Rest = (ULONG)(M.FwSize - At);
    if (Rest != 0 && !NT_SUCCESS(FwRead(At, Buffer, Rest))) {
        TRACE("MFWH", 0xbad, At);
        ExFreePoolWithTag(Buffer, POOL_TAG);
        return;
    }
    for (i = 0; i + 64 <= Rest; i += 64) {
        Sha256Block(H, Buffer + i);
    }
    Rest -= i;
    RtlZeroMemory(Tail, sizeof(Tail));
    RtlCopyMemory(Tail, Buffer + i, Rest);
    Tail[Rest] = 0x80;
    TailBytes = Rest < 56 ? 64 : 128;
    for (i = 0; i < 8; i++) {
        Tail[TailBytes - 1 - i] = (UCHAR)(Bits >> (8 * i));
    }
    Sha256Block(H, Tail);
    if (TailBytes == 128) {
        Sha256Block(H, Tail + 64);
    }
    for (i = 0; i < 32; i++) {
        Digest[i] = (UCHAR)(H[i / 4] >> (24 - 8 * (i % 4)));
    }
    ExFreePoolWithTag(Buffer, POOL_TAG);
    /* source; hash prefix; milliseconds for the whole read (+ hashing) */
    TRACE("MFWH", M.FwSource | ((ULONG64)HashWord(Digest) << 32), (KeQueryInterruptTime() - T0) / 10000);
}

static BOOLEAN FirmwareOpen(void)
{
    NTSTATUS Status;
    ULONG i;

    if (M.FwSource != 0) {
        return TRUE;
    }
    if (!(M.UseParts && (FwOpenPart(PART_MODEM_A) || FwOpenPart(PART_MODEM_B)))) {
        Status = FileOpen(L"modem.bin", &M.FwFile, &M.FwSize);
        if (!NT_SUCCESS(Status)) {
            M.FwFile = NULL;
            Failed(2, (ULONG)Status, 0);
            return FALSE;
        }
        M.FwSource = 1;
    }
    TRACE("MFWS", M.FwSource, M.FwSize);
    if (M.FwSize < TOC_BYTES || !NT_SUCCESS(FwRead(0, M.TocRaw, TOC_BYTES)) ||
        RtlCompareMemory(M.TocRaw, "TOC", 4) != 4) {
        Failed(3, M.FwSize, 0);
        goto Close;
    }
    RtlCopyMemory(M.Toc, M.TocRaw, sizeof(M.Toc));
    for (i = 0; i < TOC_ENTRIES; i++) {
        M.Toc[i].Name[11] = 0;
    }
    TRACE("MTOC", M.FwSize, ((ULONG64)M.Toc[1].Size << 32) | M.Toc[2].Size);    /* the file; BOOT's and MAIN's sizes */
    TRACE("MTO2", ((ULONG64)M.Toc[3].Size << 32) | M.Toc[4].Size,               /* VSS, APM; NV_NORM, NV_PROT */
          ((ULONG64)M.Toc[5].Size << 32) | M.Toc[6].Size);
    gDiag[6] = (gDiag[6] & 0x00ffffffffffffffULL) | ((ULONG64)M.Toc[0].Index << 56);
    if (strcmp(M.Toc[1].Name, "BOOT") != 0 || strcmp(M.Toc[2].Name, "MAIN") != 0 || M.Toc[1].Size == 0 ||
        M.Toc[1].Size > BOOT_MOST) {
        Failed(4, 0, 0);
        goto Close;
    }
    for (i = 1; i <= 4; i++) {
        if ((ULONG64)M.Toc[i].FileOffset + M.Toc[i].Size > M.FwSize) {
            Failed(4, i, 0);
            goto Close;
        }
    }
    for (i = 5; i < TOC_ENTRIES; i++) {
        if (M.Toc[i].Size > NV_MOST) {
            Failed(4, i, 0);
            goto Close;
        }
    }
    return TRUE;

Close:
    FwClose();
    return FALSE;
}

/* ---- the queues ---- */

/* Bytes into a queue we fill (we move the head, the modem the tail); FALSE if they do not fit within WaitMs. */
static BOOLEAN QueuePut(const QUEUE *Q, const UCHAR *Data, ULONG Len, ULONG WaitMs)
{
    ULONG64 Until = NowMs() + WaitMs;

    for (;;) {
        ULONG Head = Rd(M.Ipc, Q->Head), Tail = Rd(M.Ipc, Q->Tail), Room, First;

        if (Head >= Q->Size || Tail >= Q->Size) {
            TRACE("MQBD", ((ULONG64)Head << 32) | Tail, Q->Buffer);     /* a head or tail past the queue */
            return FALSE;
        }
        Room = Head < Tail ? Tail - Head - 1 : Q->Size + Tail - Head - 1;
        if (Room >= Len) {
            First = Q->Size - Head < Len ? Q->Size - Head : Len;
            SharedPut(M.Ipc + Q->Buffer + Head, Data, First);
            SharedPut(M.Ipc + Q->Buffer, Data + First, Len - First);
            Wr(M.Ipc, Q->Head, (Head + Len) % Q->Size);
            return TRUE;
        }
        if (NowMs() > Until || M.Stop) {
            TRACE("MQFL", ((ULONG64)Head << 32) | Tail, ((ULONG64)Q->Buffer << 32) | Len);  /* no room */
            return FALSE;
        }
        StallUs(100);
    }
}

static ULONG QueueUsed(const QUEUE *Q)
{
    ULONG Head = Rd(M.Ipc, Q->Head), Tail = Rd(M.Ipc, Q->Tail);

    if (Head >= Q->Size || Tail >= Q->Size) {
        return 0;
    }
    return Head >= Tail ? Head - Tail : Q->Size - Tail + Head;
}

static void QueuePeek(const QUEUE *Q, ULONG At, UCHAR *Dst, ULONG Len)
{
    ULONG Tail = (Rd(M.Ipc, Q->Tail) + At) % Q->Size, First = Q->Size - Tail < Len ? Q->Size - Tail : Len;

    SharedGet(Dst, M.Ipc + Q->Buffer + Tail, First);
    SharedGet(Dst + First, M.Ipc + Q->Buffer, Len - First);
}

/*
 * One frame out of a queue the modem fills: its channel, its payload (up to Room bytes kept) and the payload's whole
 * length. 0: nothing whole is there; -1: what is there is not a frame (the queue is then emptied).
 */
static LONG FrameTake(const QUEUE *Q, UCHAR *Channel, UCHAR *Payload, ULONG Room, ULONG *Length, USHORT *Config)
{
    UCHAR Header[FRAME_HEADER];
    ULONG Used = QueueUsed(Q), Total, Len;

    if (Used < FRAME_HEADER) {
        return 0;
    }
    QueuePeek(Q, 0, Header, sizeof(Header));
    Len = Header[6] | (ULONG)Header[7] << 8;
    Total = (Len + 7) & ~7u;
    if ((Header[0] | (ULONG)Header[1] << 8) != FRAME_SYNC || Len < FRAME_HEADER) {
        TRACE("MFBD", ((ULONG64)Q->Buffer << 32) | Used, Header[0] | (ULONG)Header[1] << 8 | Len << 16);    /* not a frame */
        Wr(M.Ipc, Q->Tail, Rd(M.Ipc, Q->Head));
        return -1;
    }
    if (Used < Total) {
        return 0;
    }
    *Channel = Header[8];
    *Length = Len - FRAME_HEADER;
    if (Config != NULL) {
        *Config = (USHORT)(Header[4] | (ULONG)Header[5] << 8);
    }
    QueuePeek(Q, FRAME_HEADER, Payload, *Length < Room ? *Length : Room);
    Wr(M.Ipc, Q->Tail, (Rd(M.Ipc, Q->Tail) + Total) % Q->Size);
    M.RxFrames++;
    return 1;
}

/* A frame into a queue: the header, the payload (two pieces: a command's head and its data), the padding. */
static BOOLEAN FramePut(const QUEUE *Q, UCHAR Channel, const UCHAR *Head, ULONG HeadLen, const UCHAR *Data, ULONG DataLen)
{
    ULONG Len = FRAME_HEADER + HeadLen + DataLen, Total = (Len + 7) & ~7u;
    UCHAR *F = M.Frame;

    if (F == NULL || Len > 0xffff || HeadLen > 16 || DataLen > DOWNLOAD_CHUNK) {
        return FALSE;
    }
    M.FrameCount++;
    M.ChannelCount[Channel]++;
    F[0] = FRAME_SYNC & 0xff;
    F[1] = FRAME_SYNC >> 8;
    F[2] = (UCHAR)M.FrameCount;
    F[3] = (UCHAR)(M.FrameCount >> 8);
    F[4] = FRAME_SINGLE & 0xff;
    F[5] = FRAME_SINGLE >> 8;
    F[6] = (UCHAR)Len;
    F[7] = (UCHAR)(Len >> 8);
    F[8] = Channel;
    F[9] = M.ChannelCount[Channel];
    F[10] = F[11] = 0;
    if (HeadLen != 0) {
        RtlCopyMemory(F + FRAME_HEADER, Head, HeadLen);
    }
    if (DataLen != 0) {
        RtlCopyMemory(F + FRAME_HEADER + HeadLen, Data, DataLen);
    }
    RtlZeroMemory(F + Len, Total - Len);
    if (!QueuePut(Q, F, Total, 3000)) {
        return FALSE;
    }
    M.TxFrames++;
    return TRUE;
}

static void Ring(ULONG Value)
{
    Wr(M.Doorbell, 0, Value);
    (void)Rd(M.Doorbell, 0);
}

/* a word for the modem and the doorbell that makes it look (the link is kept up in this stage) */
static BOOLEAN Message(ULONG Word)
{
    Wr(M.Ipc, IPC_AP2CP_MSG, Word);
    if (!M.LinkUp) {
        return FALSE;
    }
    Ring(DOORBELL_MSG);
    return TRUE;
}

/* ---- the download ---- */

/*
 * One command of the download and its answer: 4 bytes on the boot channel, byte 1's low nibble the same and its high
 * nibble 0xc. The loader is not told with a doorbell: it watches the queue.
 */
static BOOLEAN DownloadCommand(const UCHAR *Head, ULONG HeadLen, const UCHAR *Data, ULONG DataLen, ULONG WaitMs)
{
    ULONG64 Until = NowMs() + WaitMs;
    UCHAR Channel = 0, Answer[16];
    ULONG Length = 0, Spins;

    RtlZeroMemory(Answer, sizeof(Answer));
    if (!FramePut(&RAW_TX, CH_BOOT, Head, HeadLen, Data, DataLen)) {
        Failed(1, Head[0] | (ULONG)Head[1] << 8, 0);
        return FALSE;
    }
    for (Spins = 0;; Spins++) {
        LONG R = FrameTake(&RAW_RX, &Channel, Answer, sizeof(Answer), &Length, NULL);

        (void)MsiTake();
        if (R < 0) {
            Failed(2, 0, 0);
            return FALSE;
        }
        if (R > 0) {
            if (Channel == CH_BOOT && Length >= 2 && (Answer[1] & 0xf0) == 0xc0 && (Answer[1] & 0x0f) == (Head[1] & 0x0f) &&
                (Answer[0] & 0xf0) == (Head[0] & 0xf0)) {
                return TRUE;
            }
            /* A: the command's first word | channel << 32 | length << 40; B: the answer's first word */
            TRACE("MDAN", Head[0] | (ULONG)Head[1] << 8 | ((ULONG64)Channel << 32) | ((ULONG64)Length << 40),
                  Answer[0] | (ULONG)Answer[1] << 8 | (ULONG)Answer[2] << 16 | (ULONG)Answer[3] << 24);
            Failed(2, Head[0] | (ULONG)Head[1] << 8, 0);
            return FALSE;
        }
        if (NowMs() > Until || M.Stop) {
            TRACE("MDNO", Head[0] | (ULONG)Head[1] << 8 | ((ULONG64)DataLen << 32),
                  Rd(M.Ipc, IPC_CP2AP_MSG) | ((ULONG64)Rd(M.Msi, MSI_BOOT_STAGE) << 32));
            Failed(3, Head[0] | (ULONG)Head[1] << 8, 0);
            return FALSE;
        }
        if (Spins < 5000) {
            StallUs(20);
        } else {
            SleepMs(1);
        }
    }
}

static BOOLEAN DownloadSimple(UCHAR Code, UCHAR Kind, ULONG WaitMs)
{
    UCHAR Head[4];

    Head[0] = Code;
    Head[1] = Kind;
    Head[2] = Head[3] = 0;
    return DownloadCommand(Head, sizeof(Head), NULL, 0, WaitMs);
}

/* a piece of a stage: sb a1, the bytes after this word, the stage's size, the piece's offset, the piece */
static BOOLEAN DownloadPiece(ULONG Stage, ULONG Total, ULONG Offset, const UCHAR *Data, ULONG Len)
{
    UCHAR Head[12];

    Head[0] = (UCHAR)(Stage << 4 | 0xb);
    Head[1] = 0xa1;
    Head[2] = (UCHAR)(Len + 8);
    Head[3] = (UCHAR)((Len + 8) >> 8);
    RtlCopyMemory(Head + 4, &Total, 4);
    RtlCopyMemory(Head + 8, &Offset, 4);
    return DownloadCommand(Head, sizeof(Head), Data, Len, 5000);
}

static BOOLEAN Download(void)
{
    ULONG64 T0 = NowMs(), Sent = 0;
    ULONG Stage, FileSize = 0, Source = 0;
    BOOLEAN Ok = FALSE;
    UCHAR *File = NULL;

    if (!DownloadSimple(0x10, 0xa1, 5000) || !DownloadPiece(1, TOC_BYTES, 0, M.TocRaw, TOC_BYTES) ||
        !DownloadSimple(0x1d, 0xa1, 5000)) {
        goto Out;
    }
    TRACE("M5TC", NowMs() - T0, 0);                 /* the table of contents is with the loader */
    for (Stage = 2; Stage < TOC_ENTRIES && !M.Stop; Stage++) {
        const TOC_ENTRY *E = &M.Toc[Stage];
        ULONG Offset;
        ULONG64 T1 = NowMs();

        gDiag[6] = (gDiag[6] & 0xffffff0000000000ULL) | (Sent & 0xffffffff) | ((ULONG64)Stage << 32);
        if (Stage >= 5) {
            /* this phone's own: stages 5 and 6 the NV files (or the modem's newer saves), 7 the replay region */
            NTSTATUS Status = Stage == 7 ? PhoneFile(PF_REPLAY, 1, NV_MOST, &File, &FileSize, &Source, NULL)
                                         : NvFile(Stage - 5, E->Size, &File, &FileSize);

            if (!NT_SUCCESS(Status) || FileSize < E->Size) {
                TRACE("M5NV", Stage, ((ULONG64)(ULONG)Status << 32) | FileSize);    /* missing, or shorter than the table says */
                Failed(4, Stage, 0);
                goto Out;
            }
        }
        if (!DownloadSimple((UCHAR)(Stage << 4), 0xa1, 5000)) {
            goto Out;
        }
        for (Offset = 0; Offset < E->Size;) {
            ULONG Len = E->Size - Offset < DOWNLOAD_CHUNK ? E->Size - Offset : DOWNLOAD_CHUNK;

            if (File != NULL) {
                RtlCopyMemory(M.Chunk, File + Offset, Len);
            } else if (!NT_SUCCESS(FwRead((ULONG64)E->FileOffset + Offset, M.Chunk, Len))) {
                Failed(5, Stage, Offset);
                goto Out;
            }
            if (!DownloadPiece(Stage, E->Size, Offset, M.Chunk, Len)) {
                TRACE("M5AT", Stage, ((ULONG64)Offset << 32) | E->Size);
                goto Out;
            }
            Offset += Len;
            Sent += Len;
            gDiag[6] = (gDiag[6] & 0xffffff0000000000ULL) | (Sent & 0xffffffff) | ((ULONG64)Stage << 32);
            if (M.Stop) {
                goto Out;
            }
        }
        if (Stage == 2) {
            UCHAR Head[8] = { 0x21, 0xa3, 0, 0, 0, 0, 0, 0 };

            RtlCopyMemory(Head + 4, &E->Crc, 4);
            if (!DownloadCommand(Head, sizeof(Head), NULL, 0, 10000)) {
                goto Out;
            }
        }
        if (!DownloadSimple((UCHAR)(Stage << 4 | 0xd), 0xa1, 10000)) {
            goto Out;
        }
        if (File != NULL) {
            RtlSecureZeroMemory(File, FileSize);
            ExFreePoolWithTag(File, POOL_TAG);
            File = NULL;
        }
        TRACE("M5ST", Stage, ((ULONG64)E->Size << 32) | (ULONG)(NowMs() - T1));     /* a stage sent: its size, the ms */
    }
    if (Stage == TOC_ENTRIES) {
        Ok = DownloadSimple(0x00, 0xa4, 5000);      /* run it */
    }

Out:
    if (File != NULL) {
        RtlSecureZeroMemory(File, FileSize);
        ExFreePoolWithTag(File, POOL_TAG);
    }
    RtlSecureZeroMemory(M.Chunk, DOWNLOAD_CHUNK);
    TRACE("M5DN", Ok, ((ULONG64)Sent << 32) | (ULONG)(NowMs() - T0));
    return Ok;
}

/* ---- the sequence's pieces ---- */

/* the queues emptied, the magic that says "ready" */
static BOOLEAN QueuesReset(void)
{
    ULONG O;

    Wr(M.Ipc, IPC_MAGIC, 0);
    Wr(M.Ipc, IPC_ACCESS, 0);
    for (O = IPC_FMT_TX_HEAD; O <= IPC_RAW_RX_TAIL; O += 4) {
        Wr(M.Ipc, O, 0);
    }
    Wr(M.Ipc, IPC_MAGIC, MAGIC_IPC);
    Wr(M.Ipc, IPC_ACCESS, 1);
    return Rd(M.Ipc, IPC_MAGIC) == MAGIC_IPC && Rd(M.Ipc, IPC_ACCESS) == 1;
}

/* the modem's configuration space after a link came up: its BAR0 where the window is, memory and mastering, its MSIs */
static BOOLEAN EndpointSetup(BOOLEAN First)
{
    ULONG Id = EpRead(0x00), i;

    if ((Id & 0xffff) != EP_VENDOR_SAMSUNG) {
        TRACE("MEPX", Id, First);
        return FALSE;
    }
    if (!First && M.EpPmCap != 0) {
        EpWrite(M.EpPmCap + 4, EpRead(M.EpPmCap + 4) & ~0x3u);  /* D0 */
        SleepMs(10);
    }
    EpWrite(0x10, PCIE0_MEM_BUS);
    EpWrite(0x14, 0);
    EpWrite(0x04, (EpRead(0x04) & 0xffff0000u) | 0x6);
    if (First) {
        /* the MSI capability: where its writes go (the reserved page: the root complex catches them), four vectors, on */
        ULONG Control = EpRead(EP_MSI_CAP), At, N;
        BOOLEAN Wide = (Control & (1u << 23)) != 0;

        EpWrite(EP_MSI_CAP + 4, (ULONG)MSI_PHYS);
        if (Wide) {
            EpWrite(EP_MSI_CAP + 8, 0);
        }
        EpWrite(EP_MSI_CAP + (Wide ? 12 : 8), 4);   /* data 4: its four vectors are 4 to 7 of group 0, as Android's */
        EpWrite(EP_MSI_CAP, (Control & ~(7u << 20)) | (2u << 20) | (1u << 16));
        for (i = 0; i < 4; i++) {
            M.EpSavedMsi[i] = EpRead(EP_MSI_CAP + 4 * i);
        }
        M.Endpoint = Id;
        gDiag[4] = Id | ((ULONG64)EpRead(0x08) << 32);
        TRACE("MEP1", Id | ((ULONG64)EpRead(0x08) << 32), EpRead(0x10) | ((ULONG64)EpRead(0x04) << 32));
        TRACE("MEPM", M.EpSavedMsi[0] | ((ULONG64)M.EpSavedMsi[1] << 32), M.EpSavedMsi[2] | ((ULONG64)M.EpSavedMsi[3] << 32));
        /* its power-management capability (for D3hot before the link sleeps: a later stage) */
        for (At = EpRead(0x34) & 0xfc, N = 0; At >= 0x40 && N < 16; N++) {
            ULONG Cap = EpRead(At);

            if ((Cap & 0xff) == 0x01) {
                M.EpPmCap = At;
                break;
            }
            At = (Cap >> 8) & 0xfc;
        }
    } else {
        for (i = 1; i < 4; i++) {
            EpWrite(EP_MSI_CAP + 4 * i, M.EpSavedMsi[i]);
        }
        EpWrite(EP_MSI_CAP, M.EpSavedMsi[0]);
        TRACE("MEP2", Id, EpRead(0x10) | ((ULONG64)EpRead(0x04) << 32));
    }
    M.LinkUp = MapIo(&M.Doorbell, PCIE0_MEM + DOORBELL_OFFSET, 0x1000);
    return M.LinkUp;
}

/* a word from the modem (cp2ap_msg), waited for; what else it says meanwhile is said */
static BOOLEAN MessageWait(ULONG Word, ULONG WaitMs, const char *Tag)
{
    ULONG64 T0 = NowMs();
    ULONG Last = Rd(M.Ipc, IPC_CP2AP_MSG), Stage = Rd(M.Msi, MSI_BOOT_STAGE);

    for (;;) {
        ULONG Now = Rd(M.Ipc, IPC_CP2AP_MSG), S = Rd(M.Msi, MSI_BOOT_STAGE);

        (void)MsiTake();
        if (Now == Word) {
            TRACE(Tag, Word, NowMs() - T0);         /* it came, after so many ms */
            return TRUE;
        }
        if (Now != Last || S != Stage) {
            TRACE("MWAI", Now | ((ULONG64)S << 32), NowMs() - T0);
            Last = Now;
            Stage = S;
        }
        if (NowMs() - T0 > WaitMs || M.Stop) {
            TRACE("MWNO", Word | ((ULONG64)Now << 32), PinsWord());
            return FALSE;
        }
        SleepMs(1);
    }
}

/* the packet processor's two headers as Android leaves them (the modem's addresses of the rings); no buffer is given */
static void PktprocHeaders(BOOLEAN Uplink)
{
    static const ULONG Dl[4][3] = { { 0x20001000, 0xd80, 0x20100000 }, { 0x2000e800, 0xd80, 0x207c0000 },
                                    { 0x2001c000, 0xd80, 0x20e80000 }, { 0x20029800, 0xd80, 0x21540000 } };
    static const ULONG Ul[2][3] = { { 0x21c01000, 0x6e0, 0x21c90000 }, { 0x21c0ec00, 0x370, 0x21e48000 } };
    ULONG Q;

    if (!Uplink) {
        Wr(M.PktDl, 0, 0x00063054);                 /* 4 queues, socket-buffer descriptors, own interrupts, 0x630 a packet */
        for (Q = 0; Q < 4; Q++) {
            volatile UCHAR *Info = M.PktDl + 4 + 20 * Q;

            Wr(Info, 0, Dl[Q][0]);
            Wr(Info, 4, Dl[Q][1]);
            Wr(Info, 8, Dl[Q][2]);
            Wr(Info, 12, 0);                        /* fore: no buffer of ours yet */
            Wr(Info, 16, 0);                        /* rear */
        }
    } else {
        for (Q = 0; Q < 2; Q++) {
            volatile UCHAR *Info = M.PktUl + 8 + 20 * Q;

            Wr(Info, 0, Ul[Q][0]);
            Wr(Info, 4, Ul[Q][1]);
            Wr(Info, 8, Ul[Q][2]);
            Wr(Info, 12, 0);
            Wr(Info, 16, 0);
        }
    }
}

/* a request of the command protocol on SIM 1's stack (step 8's own questions); the modem told to look */
static BOOLEAN SitRequest(USHORT Id, const UCHAR *Parameters, ULONG Len)
{
    UCHAR Head[12];

    RtlZeroMemory(Head, sizeof(Head));
    M.Token++;
    Head[2] = (UCHAR)Id;
    Head[3] = (UCHAR)(Id >> 8);
    Head[4] = (UCHAR)(12 + Len);
    Head[5] = (UCHAR)((12 + Len) >> 8);
    Head[6] = (UCHAR)M.Token;
    Head[7] = (UCHAR)(M.Token >> 8);
    if (!FramePut(&FMT_TX, CH_RIL, Head, sizeof(Head), Parameters, Len)) {
        return FALSE;
    }
    (void)Message(MSG_SEND_FMT);
    TRACE("MASK", Id, M.Token);
    return TRUE;
}

/* ---- user mode's side ---- */

/* a waiting frame to each waiting IOCTL_WOA64MODEM_RECEIVE */
static void RxPump(void)
{
    for (;;) {
        WDFREQUEST Request;
        WOA64MODEM_FRAME *Out;
        NTSTATUS Status;
        SLOT *S;
        ULONG Bytes = 0;

        WdfWaitLockAcquire(M.Lock, NULL);
        if (M.RxCount == 0 || M.Rx == NULL || !NT_SUCCESS(WdfIoQueueRetrieveNextRequest(M.ReadQueue, &Request))) {
            WdfWaitLockRelease(M.Lock);
            return;
        }
        S = &M.Rx[M.RxHead];
        Status = WdfRequestRetrieveOutputBuffer(Request, WOA64MODEM_FRAME_HEAD + S->Length, (PVOID *)&Out, NULL);
        if (NT_SUCCESS(Status)) {
            Out->Channel = S->Channel;
            Out->Reserved[0] = Out->Reserved[1] = Out->Reserved[2] = 0;
            Out->Length = S->Length;
            RtlCopyMemory(Out->Data, S->Data, S->Length);
            Bytes = WOA64MODEM_FRAME_HEAD + S->Length;
            RtlSecureZeroMemory(S->Data, S->Length);
            M.RxHead = (M.RxHead + 1) % RX_SLOTS;
            M.RxCount--;
        }
        WdfWaitLockRelease(M.Lock);
        WdfRequestCompleteWithInformation(Request, Status, Bytes);      /* (too small a buffer: the frame stays) */
    }
}

/* a command frame from the modem kept for user mode */
static void RxKeep(UCHAR Channel, const UCHAR *Payload, ULONG Length)
{
    if (Length > WOA64MODEM_DATA_MOST || M.Rx == NULL) {
        M.RxDropped++;
        return;
    }
    WdfWaitLockAcquire(M.Lock, NULL);
    if (M.RxCount == RX_SLOTS) {
        M.RxDropped++;
    } else {
        SLOT *S = &M.Rx[(M.RxHead + M.RxCount) % RX_SLOTS];

        S->Channel = Channel;
        S->Length = Length;
        RtlCopyMemory(S->Data, Payload, Length);
        M.RxCount++;
    }
    WdfWaitLockRelease(M.Lock);
    RxPump();
}

/* user mode's frames sent */
static void TxDrain(void)
{
    for (;;) {
        SLOT *S;
        BOOLEAN Sent;

        WdfWaitLockAcquire(M.Lock, NULL);
        if (M.TxCount == 0 || M.Tx == NULL) {
            WdfWaitLockRelease(M.Lock);
            return;
        }
        S = &M.Tx[M.TxHead];
        Sent = FramePut(&FMT_TX, S->Channel, NULL, 0, S->Data, S->Length);
        RtlSecureZeroMemory(S->Data, S->Length);
        M.TxHead = (M.TxHead + 1) % TX_SLOTS;
        M.TxCount--;
        WdfWaitLockRelease(M.Lock);
        if (Sent) {
            (void)Message(MSG_SEND_FMT);
        }
    }
}

/* the waiting receives ended (the sequence is over) */
static void RxEnd(void)
{
    WDFREQUEST Request;

    while (M.ReadQueue != NULL && NT_SUCCESS(WdfIoQueueRetrieveNextRequest(M.ReadQueue, &Request))) {
        WdfRequestComplete(Request, STATUS_DEVICE_NOT_READY);
    }
}

/* ---- the frames ---- */

/*
 * The command queue's frames: said by their numbers alone (A: channel | length << 8 | type << 32 | id << 48; B: token
 * | error << 16 for an answer), kept for user mode in step 9.
 */
static ULONG FmtServe(BOOLEAN Keep)
{
    ULONG N = 0;

    for (;;) {
        UCHAR Channel = 0, *P = M.Payload;
        ULONG Length = 0;
        USHORT Config = 0;

        if (FrameTake(&FMT_RX, &Channel, P, PAYLOAD_MOST, &Length, &Config) <= 0) {
            return N;
        }
        N++;
        if (Length >= 8 && Length <= PAYLOAD_MOST) {
            ULONG Type = P[0] | (ULONG)P[1] << 8, Id = P[2] | (ULONG)P[3] << 8;

            FTRACE("MFMT", Channel | (Length << 8) | ((ULONG64)Type << 32) | ((ULONG64)Id << 48),
                   Type == 1 && Length >= 12 ? (P[6] | (ULONG)P[7] << 8 | (ULONG)P[10] << 16 | (ULONG)P[11] << 24) : 0);
            if (Type == 1 && Length >= 12 && gTrace) {
                ULONG Token = P[6] | (ULONG)P[7] << 8;

                if (Token >= 0x101 && Token <= 0x103 && InterlockedIncrement(&gAnswerTraces) <= 8) {   /* step 8's questions */
                    ULONG64 First = 0;
                    ULONG i;

                    for (i = 0; i < 8 && 12 + i < Length; i++) {
                        First |= (ULONG64)P[12 + i] << (8 * i);
                    }
                    Woa64ModemHvcTrace(TAG4("M8AN"), Id | ((ULONG64)Token << 16) |
                                       ((ULONG64)(P[10] | (ULONG)P[11] << 8) << 32), First);
                }
            }
        } else {
            FTRACE("MFMT", Channel | (Length << 8), Config);
        }
        if (Keep && Length <= PAYLOAD_MOST) {
            RxKeep(Channel, P, Length);
        }
        RtlSecureZeroMemory(P, Length < PAYLOAD_MOST ? Length : PAYLOAD_MOST);
    }
}

/* ---- the file service (channel 41) ---- */

static void RfsSend(ULONG Command, ULONG Sequence, ULONG A, ULONG B, ULONG C, ULONG Words)
{
    UCHAR Msg[20];

    RtlZeroMemory(Msg, sizeof(Msg));
    Msg[0] = (UCHAR)Command;
    Msg[2] = (UCHAR)Sequence;
    Msg[3] = (UCHAR)(Sequence >> 8);
    Msg[4] = (UCHAR)(4 * Words);
    RtlCopyMemory(Msg + 8, &A, 4);
    RtlCopyMemory(Msg + 12, &B, 4);
    RtlCopyMemory(Msg + 16, &C, 4);
    if (FramePut(&RAW_TX, CH_RFS, Msg, 8, Msg + 8, 4 * Words)) {
        (void)Message(MSG_SEND_RAW);
    }
}

/* an NV file the modem saved, whole: kept in the firmware directory under a name of its own (1: normal,
   3: protected), then its mark (a save whose mark does not fit it, as after a power cut, is not used: NvFile) */
static void RfsSaved(void)
{
    PCWSTR Name = M.Rfs.Id == 1 ? L"nv_normal.saved.bin" : M.Rfs.Id == 3 ? L"nv_protected.saved.bin" : NULL;
    NTSTATUS Status = STATUS_NOT_SUPPORTED;

    if (Name != NULL) {
        M.NvSaved[M.Rfs.Id == 1 ? 0 : 1] = M.Rfs.Size;
        if (M.SaveNv) {
            Status = WriteWholeFile(Name, M.Rfs.Data, M.Rfs.Size);
            if (NT_SUCCESS(Status)) {
                NvMarkWrite(M.Rfs.Id == 1 ? 0 : 1, M.Rfs.Data, M.Rfs.Size);
            }
        }
    }
    TRACE("MNVS", M.Rfs.Id | ((ULONG64)M.Rfs.Size << 32), (ULONG)Status);
    RtlSecureZeroMemory(M.Rfs.Data, M.Rfs.Size);
}

static void RfsMessage(const UCHAR *Msg, ULONG Length)
{
    ULONG Command, Sequence, V[4] = { 0, 0, 0, 0 };

    if (Length < 8) {
        return;
    }
    Command = Msg[0] | (ULONG)Msg[1] << 8;
    Sequence = Msg[2] | (ULONG)Msg[3] << 8;
    RtlCopyMemory(V, Msg + 8, Length - 8 < sizeof(V) ? Length - 8 : sizeof(V));
    switch (Command) {
    case 7:                                         /* it opens an NV file */
    case 5:                                         /* ... closes it */
        FTRACE("MRFS", Command, V[0]);
        RfsSend(3, Sequence, 0, V[0], 0, 2);
        break;
    case 6:                                         /* "take size bytes from me" (direction 2) */
        if (V[3] != 2 || V[2] == 0 || V[2] > RFS_MAX_FILE || V[1] != 0 || M.Rfs.Size != 0 || M.Rfs.Data == NULL) {
            FTRACE("MRFX", V[0] | ((ULONG64)V[3] << 32), V[1] | ((ULONG64)V[2] << 32));     /* a transfer not served */
            break;
        }
        M.Rfs.Id = V[0];
        M.Rfs.Size = V[2];
        M.Rfs.Offset = 0;
        M.Rfs.Sequence = (USHORT)Sequence;
        RfsSend(2, Sequence, M.Rfs.Id, 0, M.Rfs.Size < RFS_CHUNK ? M.Rfs.Size : RFS_CHUNK, 3);
        break;
    case 2:                                         /* a piece of it */
        if (M.Rfs.Size == 0 || Length < 20 || V[1] != M.Rfs.Id || V[2] > Length - 20 || V[2] > M.Rfs.Size - M.Rfs.Offset) {
            FTRACE("MRFD", V[1], V[2] | ((ULONG64)Length << 32));       /* data nobody asked for */
            break;
        }
        RtlCopyMemory(M.Rfs.Data + M.Rfs.Offset, Msg + 20, V[2]);
        M.Rfs.Offset += V[2];
        if (M.Rfs.Offset < M.Rfs.Size) {
            RfsSend(2, M.Rfs.Sequence, M.Rfs.Id, M.Rfs.Offset,
                    M.Rfs.Size - M.Rfs.Offset < RFS_CHUNK ? M.Rfs.Size - M.Rfs.Offset : RFS_CHUNK, 3);
        } else {
            RfsSaved();
            RfsSend(3, M.Rfs.Sequence, 0, M.Rfs.Id, 0, 2);
            M.Rfs.Size = 0;
        }
        break;
    case 1:
    case 3:
        break;                                      /* its acknowledgements */
    case 4:                                         /* a file of Android's by its path (the carrier configuration): not here yet */
        FTRACE("MRFO", V[0], Length);
        RfsSend(3, Sequence, 2, V[0], 0, 3);
        break;
    default:
        FTRACE("MRF?", Command | ((ULONG64)Sequence << 32), Length);
        break;
    }
}

/* the raw queue's frames: the file service's served (step 9), the others counted and said by channel and length */
static ULONG RawServe(BOOLEAN Serve)
{
    ULONG N = 0;

    for (;;) {
        UCHAR Channel = 0, *P = M.Payload;
        ULONG Length = 0;
        USHORT Config = 0;

        if (FrameTake(&RAW_RX, &Channel, P, PAYLOAD_MOST, &Length, &Config) <= 0) {
            return N;
        }
        N++;
        if (Serve && Channel == CH_RFS && Length <= PAYLOAD_MOST && ((Config & 0xc000) == 0xc000 || Config == 0)) {
            RfsMessage(P, Length);
        } else {
            FTRACE("MRAW", Channel | (Length << 8), Config);
        }
        RtlSecureZeroMemory(P, Length < PAYLOAD_MOST ? Length : PAYLOAD_MOST);
    }
}

/* ---- the sequence ---- */

static void ModemRun(void)
{
    UCHAR *Handover = NULL, *Boot;
    ULONG HandoverSize = 0, NonZero = 0, Stage = 0, i, Word, Status;
    ULONG64 T0;
    NTSTATUS Nt;

    if (!Announce(1)) {
        return;
    }
    if (!MapIo(&M.PinHsi1, PIN_HSI1, 0x1000) || !MapIo(&M.PinAlive, PIN_ALIVE, 0x1000) || !MapIo(&M.Ipc, IPC_PHYS, IPC_SIZE) ||
        !MapIo(&M.Msi, MSI_PHYS, 0x1000) || !MapIo(&M.PktDl, PKTPROC_PHYS, 0x1000) ||
        !MapIo(&M.PktUl, PKTPROC_PHYS + PKTPROC_UL_INFO, 0x1000)) {
        Failed(1, 0, 0);
        return;
    }
    if (M.Frame == NULL) {
        M.Frame = (UCHAR *)ExAllocatePool2 (POOL_FLAG_PAGED, FRAME_HEADER + 16 + DOWNLOAD_CHUNK + 8, POOL_TAG);
        M.Chunk = (UCHAR *)ExAllocatePool2 (POOL_FLAG_PAGED, DOWNLOAD_CHUNK, POOL_TAG);
        M.Payload = (UCHAR *)ExAllocatePool2 (POOL_FLAG_PAGED, PAYLOAD_MOST, POOL_TAG);
        M.Rfs.Data = (UCHAR *)ExAllocatePool2 (POOL_FLAG_PAGED, RFS_MAX_FILE, POOL_TAG);
    }
    if (M.Frame == NULL || M.Chunk == NULL || M.Payload == NULL || M.Rfs.Data == NULL) {
        Failed(1, 1, 0);
        return;
    }
    PinsSay("M1PN");
    SharedSay("M1SH");
    BootLogSay();
    /* the handover block as it is found: how much of it is not zero (its content is this phone's: never said) */
    for (i = 0; i < IPC_HANDOVER_SIZE; i++) {
        if (READ_REGISTER_UCHAR(M.Ipc + IPC_HANDOVER + i) != 0) {
            NonZero++;
        }
    }
    gDiag[6] = (gDiag[6] & 0xff0000ffffffffffULL) | ((ULONG64)NonZero << 40);
    TRACE("M1HO", NonZero, Rd(M.Ipc, IPC_BOOT_INDICATOR));
    if (M.Steps <= 1) {
        UCHAR *Probe = NULL;
        ULONG ProbeSource = 0;

        PhoneFilesProbe();
        if (NT_SUCCESS(HandoverGet(&Probe, &ProbeSource))) {
            TRACE("M2HS", ProbeSource, 0);
            BufferFree(&Probe, IPC_HANDOVER_SIZE);
        }
    }
    if (!FirmwareOpen()) {
        return;
    }
    if (M.Steps <= 1) {
        FwProbe();
    }

    if (!Announce(2)) {
        return;
    }
    Nt = HandoverGet(&Handover, &HandoverSize);         /* (HandoverSize: the source, 1 built, 2 handover.bin) */
    TRACE("M2HS", HandoverSize, (ULONG)Nt);
    if (!NT_SUCCESS(Nt) && !(M.HandoverInPlace && NonZero >= 16)) {
        TRACE("M2HO", (ULONG)Nt, NonZero);          /* no handover.bin, and nothing usable in place */
        Failed(1, (ULONG)Nt, 0);
        return;
    }
    Boot = (UCHAR *)ExAllocatePool2 (POOL_FLAG_PAGED, M.Toc[1].Size, POOL_TAG);
    if (Boot == NULL || !NT_SUCCESS(FwRead(M.Toc[1].FileOffset, Boot, M.Toc[1].Size))) {
        if (Boot != NULL) {
            ExFreePoolWithTag(Boot, POOL_TAG);
        }
        if (Handover != NULL) {
            ExFreePoolWithTag(Handover, POOL_TAG);
        }
        Failed(2, 0, 0);
        return;
    }
    /* (Android's order: the handover block; the power sequence; the image; the control words) */
    if (Handover != NULL) {
        SharedPut(M.Ipc + IPC_HANDOVER, Handover, IPC_HANDOVER_SIZE);
        RtlSecureZeroMemory(Handover, IPC_HANDOVER_SIZE);
        ExFreePoolWithTag(Handover, POOL_TAG);
    }
    Wr(M.Msi, MSI_BOOT_STAGE, 0);
    PinOut(&AP2CP_AP_ACTIVE, 1, 0);
    PinOut(&AP2CP_DUMP_NOTI, 0, 0);
    PinInput(&CP2AP_CP_WRST_N, 0);
    PinInput(&CP2AP_PS_HOLD, 0);
    PinInput(&CP2AP_WAKEUP, 1);                     /* pulled down */
    PinInput(&CP2AP_CP_ACTIVE, 0);
    Wr(M.Ipc, IPC_AP2CP_MSG, 0);
    Wr(M.Ipc, IPC_CP2AP_MSG, 0);
    /* off ... */
    PinOut(&AP2CP_WAKEUP, 1, 10);
    PinOut(&AP2CP_WAKEUP, 0, 0);
    PinOut(&AP2CP_NRESET, 0, 0);
    PinOut(&AP2CP_CP_WRST_N, 0, 0);
    PinOut(&AP2CP_CP_PWR, 0, 30);
    PinOut(&AP2CP_PM_WRST_N, 0, 50);
    PinsSay("M2OF");
    /* ... and on */
    PinOut(&AP2CP_PM_WRST_N, 1, 10);
    PinOut(&AP2CP_CP_PWR, 1, 10);
    PinOut(&AP2CP_NRESET, 1, 10);
    PinOut(&AP2CP_CP_WRST_N, 1, 0);
    PinsSay("M2ON");
    SharedPut(M.Ipc + IPC_BOOT_IMG, Boot, M.Toc[1].Size);
    ExFreePoolWithTag(Boot, POOL_TAG);
    Wr(M.Ipc, IPC_CAP_OFFSET, IPC_AP_CAP0);
    Wr(M.Ipc, IPC_SRINFO_OFFSET, 0x400000);
    Wr(M.Ipc, IPC_AP2CP_STATUS, 0);
    Wr(M.Ipc, IPC_CP2AP_STATUS, 0);
    for (i = IPC_AP_CAP0; i <= IPC_CP_CAP1; i += 4) {
        Wr(M.Ipc, i, 0);
    }
    Wr(M.Ipc, IPC_AP2CP_STATUS, STATUS_DUAL_SIM);
    PinOut(&AP2CP_AP_ACTIVE, 1, 0);
    if (!QueuesReset()) {
        Failed(3, Rd(M.Ipc, IPC_MAGIC), 0);         /* the shared memory does not keep what is written */
        return;
    }
    Wr(M.Ipc, IPC_MAGIC, MAGIC_BOOT);
    SharedSay("M2SH");
    SleepMs(200);
    PinsSay("M2PN");

    if (!Announce(3)) {
        return;
    }
    if (!PcieUp(1)) {
        SharedNote();
        PinsSay("M3PN");
        Failed(1, Rd(M.Msi, MSI_BOOT_STAGE), 0);    /* HSI1 unpowered, a block not mapped, or no link */
        return;
    }
    if (!EndpointSetup(TRUE)) {
        Failed(2, 0, 0);
        return;
    }
    /* the ROM says when it waits for the doorbell (stage bit 7; Android reads 0xff at this point) */
    T0 = NowMs();
    while ((Rd(M.Msi, MSI_BOOT_STAGE) & 0x80) == 0 && NowMs() - T0 < 1000) {
        SleepMs(2);
    }
    TRACE("M3BS", Rd(M.Msi, MSI_BOOT_STAGE), NowMs() - T0);
    Wr(M.Msi, MSI_IMG_ADDR_LO, (ULONG)(IPC_PHYS + IPC_BOOT_IMG));
    Wr(M.Msi, MSI_IMG_ADDR_HI, 0);
    Wr(M.Msi, MSI_IMG_SIZE, M.Toc[1].Size);
    Ring(DOORBELL_MSG);
    T0 = NowMs();
    for (;;) {
        ULONG S = Rd(M.Msi, MSI_BOOT_STAGE);

        if (S != Stage) {
            Stage = S;
            M.BootStage = S;
            gDiag[2] = S | ((ULONG64)Rd(M.Msi, MSI_ERR_REPORT) << 32);
        }
        if (S == BOOT_STAGE_DONE) {
            break;
        }
        if (NowMs() - T0 > 4000 || M.Stop) {
            TRACE("M3NO", S | ((ULONG64)Rd(M.Msi, MSI_ERR_REPORT) << 32), Rd(M.Doorbell, 0));
            PinsSay("M3PN");
            Failed(3, S, 0);                        /* the ROM did not finish in 4 s */
            return;
        }
        SleepMs(2);
    }
    TRACE("M3OK", Stage, NowMs() - T0);             /* the ROM took the loader and jumped to it */

    if (!Announce(4)) {
        return;
    }
    SleepMs(30);
    PinOut(&AP2CP_WAKEUP, 0, 5);
    M.LinkUp = FALSE;
    PcieDown();
    T0 = NowMs();
    while (PinGet(&CP2AP_WAKEUP) == 0) {
        if (NowMs() - T0 > 4000 || M.Stop) {
            PinsSay("M4PN");
            BootLogSay();
            Failed(1, 0, 0);                        /* the modem's wake pin stayed low */
            return;
        }
        SleepMs(5);
    }
    TRACE("M4WK", NowMs() - T0, 0);
    PinOut(&AP2CP_WAKEUP, 1, 5);
    if (!PcieUp(3)) {
        PinsSay("M4PN");
        BootLogSay();
        Failed(2, 0, 0);
        return;
    }
    if (!EndpointSetup(FALSE)) {
        Failed(3, 0, 0);
        return;
    }
    Ring(DOORBELL_LINK_ACK);
    BootLogSay();

    if (!Announce(5)) {
        return;
    }
    if (!Download()) {
        SharedSay("M5SH");
        PinsSay("M5PN");
        BootLogSay();
        return;
    }

    if (!Announce(6)) {
        return;
    }
    if (!MessageWait(MSG_INIT_START, 15000, "M6IS")) {
        SharedSay("M6SH");
        BootLogSay();
        Failed(1, 0, 0);
        return;
    }
    M.Handshake |= 1;
    PktprocHeaders(FALSE);
    Wr(M.Ipc, IPC_AP_CAP0, AP_CAPABILITIES);
    Wr(M.Ipc, IPC_AP_CAP1, 0);
    (void)Message(MSG_PIF_INIT_DONE);
    if (!MessageWait(MSG_PHONE_START, 15000, "M6PS")) {
        SharedSay("M6SH");
        BootLogSay();
        Failed(2, 0, 0);
        return;
    }
    M.Handshake |= 2;
    /* A: the modem's capabilities | ours << 32; B: the uplink header as the modem left it */
    TRACE("M6CP", Rd(M.Ipc, IPC_CP_CAP0) | ((ULONG64)AP_CAPABILITIES << 32),
          Rd(M.PktUl, 0) | ((ULONG64)Rd(M.PktUl, 4) << 32));
    PktprocHeaders(TRUE);
    if (!QueuesReset()) {
        Failed(3, 0, 0);
        return;
    }
    (void)Message(MSG_INIT_END);
    M.Handshake |= 4 | 8;                           /* INIT_END sent: the modem is online */
    SharedSay("M6ON");
    PinsSay("M6PN");
    BootLogSay();

    if (!Announce(7)) {
        return;
    }
    T0 = NowMs();
    Word = Rd(M.Ipc, IPC_CP2AP_MSG);
    Status = Rd(M.Ipc, IPC_CP2AP_STATUS);
    i = 0;
    while (NowMs() - T0 < 3000 && !M.Stop) {
        ULONG W = Rd(M.Ipc, IPC_CP2AP_MSG), S = Rd(M.Ipc, IPC_CP2AP_STATUS), Taken = MsiTake();

        if (W != Word || S != Status) {
            FTRACE("M7WD", W | ((ULONG64)S << 32), Taken | ((NowMs() - T0) << 32));
            Word = W;
            Status = S;
        }
        i += FmtServe(FALSE);
        i += RawServe(FALSE);
        SleepMs(2);
    }
    TRACE("M7FR", i, M.RxFrames);                   /* frames seen while listening */
    SharedSay("M7SH");
    PinsSay("M7PN");

    if (!Announce(8)) {
        return;
    }
    {
        static const struct { USHORT Id; UCHAR Len; UCHAR Parameters[1]; } Asks[] = {
            { SIT_GET_RADIO_POWER, 0, { 0 } }, { SIT_GET_BASEBAND_VERSION, 1, { 0xff } }, { SIT_GET_SIM_STATUS, 0, { 0 } },
        };
        ULONG Next = 0;
        ULONG64 NextAt = NowMs() + 500;

        T0 = NowMs();
        while (NowMs() - T0 < 1000ULL * M.ListenS && !M.Stop) {
            (void)MsiTake();
            if (Next < ARRAYSIZE(Asks) && NowMs() >= NextAt) {
                (void)SitRequest(Asks[Next].Id, Asks[Next].Parameters, Asks[Next].Len);
                Next++;
                NextAt = NowMs() + 400;
            }
            (void)FmtServe(FALSE);
            (void)RawServe(TRUE);
            SleepMs(2);
        }
    }
    SharedSay("M8SH");

    if (!Announce(9)) {
        return;
    }
    M.State = WOA64MODEM_ONLINE;
    T0 = NowMs();
    while (!M.Stop) {
        (void)MsiTake();
        if (PinGet(&CP2AP_CP_ACTIVE) == 0) {
            /* its "active" pin low after the start: the modem's firmware stopped. Said; a restart is a later stage. */
            SharedSay("M9XX");
            PinsSay("M9PN");
            BootLogSay();
            M.State = WOA64MODEM_CRASHED;
            M.LinkUp = FALSE;
            PcieDown();
            Failed(1, 0, 0);
            return;
        }
        (void)FmtServe(TRUE);
        (void)RawServe(TRUE);
        TxDrain();
        if (NowMs() - T0 >= 60000) {
            T0 = NowMs();
            SharedNote();
            FTRACE("M9MN", M.RxFrames | ((ULONG64)M.TxFrames << 32), M.RxDropped | ((ULONG64)M.CpStatus << 32));
        }
        SleepMs(10);
    }
}

static KSTART_ROUTINE ModemThread;
static void ModemThread(PVOID Context)
{
    ULONG i;

    UNREFERENCED_PARAMETER(Context);
    for (i = 0; i < M.DelayS * 10 && !M.Stop; i++) {
        SleepMs(100);
    }
    ModemRun();
    if (M.Ipc != NULL && M.Msi != NULL) {
        SharedNote();
    }
    if (M.State != WOA64MODEM_CRASHED) {
        M.State = WOA64MODEM_STOPPED;
    }
    RxEnd();
    TRACE("MEND", gDiag[1], gDiag[5]);
    InterlockedExchange(&M.Running, 0);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* the thread that ran before, if any, waited for and let go (it has ended, or is told to) */
static void ModemReap(void)
{
    if (M.Thread != NULL) {
        KeWaitForSingleObject(M.Thread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(M.Thread);
        M.Thread = NULL;
    }
}

static NTSTATUS ModemStart(ULONG Steps)
{
    OBJECT_ATTRIBUTES Oa;
    HANDLE Thread;
    NTSTATUS Status;

    if (InterlockedCompareExchange(&M.Running, 1, 0) != 0) {
        return STATUS_DEVICE_BUSY;
    }
    ModemReap();
    M.Steps = Steps > STEPS_MOST ? STEPS_MOST : Steps;
    M.Stop = 0;
    M.Failure = 0;
    M.Handshake = 0;
    M.State = WOA64MODEM_STARTING;
    gDiag[1] = 0;
    InitializeObjectAttributes(&Oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    Status = PsCreateSystemThread(&Thread, THREAD_ALL_ACCESS, &Oa, NULL, NULL, ModemThread, NULL);
    if (NT_SUCCESS(Status)) {
        Status = ObReferenceObjectByHandle(Thread, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, &M.Thread, NULL);
        ZwClose(Thread);
    } else {
        M.State = WOA64MODEM_IDLE;
        InterlockedExchange(&M.Running, 0);
    }
    return Status;
}

/* ---- the device ---- */

VOID ModemIoControl(WDFQUEUE Queue, WDFREQUEST Request, size_t OutLength, size_t InLength, ULONG Code)
{
    NTSTATUS Status = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR Bytes = 0;

    UNREFERENCED_PARAMETER(Queue);
    UNREFERENCED_PARAMETER(OutLength);
    switch (Code) {
    case IOCTL_WOA64MODEM_GET_STATE: {
        WOA64MODEM_STATE *S;

        Status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*S), (PVOID *)&S, NULL);
        if (NT_SUCCESS(Status)) {
            RtlZeroMemory(S, sizeof(*S));
            S->Version = WOA64MODEM_VERSION;
            S->State = M.State;
            S->Steps = M.Steps;
            S->Step = M.Step;
            S->Failure = M.Failure;
            S->BootStage = M.BootStage;
            S->LinkStatus = M.LinkStatus;
            S->Endpoint = M.Endpoint;
            S->CpCapabilities = M.CpCaps;
            S->CpMessage = M.CpMsg;
            S->CpStatus = M.CpStatus;
            S->RxFrames = M.RxFrames;
            S->TxFrames = M.TxFrames;
            S->RxDropped = M.RxDropped;
            S->NvSaved[0] = M.NvSaved[0];
            S->NvSaved[1] = M.NvSaved[1];
            Bytes = sizeof(*S);
        }
        break;
    }
    case IOCTL_WOA64MODEM_SEND: {
        WOA64MODEM_FRAME *F;

        Status = WdfRequestRetrieveInputBuffer(Request, WOA64MODEM_FRAME_HEAD, (PVOID *)&F, NULL);
        if (!NT_SUCCESS(Status)) {
            break;
        }
        if ((F->Channel != WOA64MODEM_CH_SIM1 && F->Channel != WOA64MODEM_CH_SIM2) || F->Length == 0 ||
            F->Length > WOA64MODEM_DATA_MOST || F->Length > InLength - WOA64MODEM_FRAME_HEAD) {
            Status = STATUS_INVALID_PARAMETER;
            break;
        }
        WdfWaitLockAcquire(M.Lock, NULL);
        if (M.State != WOA64MODEM_ONLINE || M.Tx == NULL) {
            Status = STATUS_DEVICE_NOT_READY;
        } else if (M.TxCount == TX_SLOTS) {
            Status = STATUS_DEVICE_BUSY;
        } else {
            SLOT *S = &M.Tx[(M.TxHead + M.TxCount) % TX_SLOTS];

            S->Channel = F->Channel;
            S->Length = F->Length;
            RtlCopyMemory(S->Data, F->Data, F->Length);
            M.TxCount++;
            Status = STATUS_SUCCESS;
        }
        WdfWaitLockRelease(M.Lock);
        break;
    }
    case IOCTL_WOA64MODEM_RECEIVE:
        if (M.State != WOA64MODEM_ONLINE && M.State != WOA64MODEM_STARTING) {
            Status = STATUS_DEVICE_NOT_READY;
            break;
        }
        Status = WdfRequestForwardToIoQueue(Request, M.ReadQueue);
        if (NT_SUCCESS(Status)) {
            RxPump();
            if (M.State != WOA64MODEM_ONLINE && M.State != WOA64MODEM_STARTING) {
                RxEnd();                            /* (the sequence ended meanwhile) */
            }
            return;
        }
        break;
    case IOCTL_WOA64MODEM_START: {
        ULONG *Steps;

        Status = WdfRequestRetrieveInputBuffer(Request, sizeof(ULONG), (PVOID *)&Steps, NULL);
        if (NT_SUCCESS(Status)) {
            Status = *Steps == 0 ? STATUS_INVALID_PARAMETER : ModemStart(*Steps);
        }
        break;
    }
    default:
        break;
    }
    WdfRequestCompleteWithInformation(Request, Status, Bytes);
}

NTSTATUS ModemPrepareHardware(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(Raw);
    UNREFERENCED_PARAMETER(Translated);
    TRACE("MPRP", M.Steps, 0);
    if (M.Rx == NULL) {
        M.Rx = (SLOT *)ExAllocatePool2 (POOL_FLAG_PAGED, RX_SLOTS * sizeof(SLOT), POOL_TAG);
        M.Tx = (SLOT *)ExAllocatePool2 (POOL_FLAG_PAGED, TX_SLOTS * sizeof(SLOT), POOL_TAG);
    }
    if (M.Steps != 0) {
        (void)ModemStart(M.Steps);                  /* (a thread that could not start: the device does nothing) */
    }
    return STATUS_SUCCESS;
}

NTSTATUS ModemReleaseHardware(WDFDEVICE Device, WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(Translated);
    M.Stop = 1;
    ModemReap();
    RxEnd();
    /* the modem stays as it is (powered, the link up); only the files and the mappings go */
    FwClose();
    UnmapIo(&M.Doorbell, 0x1000);
    UnmapIo(&M.S2mpu, 0x1000);
    UnmapIo(&M.SysmmuVid, 0x1000);
    UnmapIo(&M.Sysmmu, 0x1000);
    UnmapIo(&M.Cfg, PCIE0_CFG_SIZE);
    UnmapIo(&M.Atu, 0x1000);
    UnmapIo(&M.Dbi2, 0x1000);
    UnmapIo(&M.Dbi, 0x1000);
    UnmapIo(&M.Sysreg, 0x1000);
    UnmapIo(&M.Pcs, 0x1000);
    UnmapIo(&M.Phy, 0x3000);
    UnmapIo(&M.Udbg, 0x1000);
    UnmapIo(&M.Soc, 0x1000);
    UnmapIo(&M.Elbi, 0x2000);
    UnmapIo(&M.Pmu, 0x1000);
    UnmapIo(&M.PktUl, 0x1000);
    UnmapIo(&M.PktDl, 0x1000);
    UnmapIo(&M.Msi, 0x1000);
    UnmapIo(&M.Ipc, IPC_SIZE);
    UnmapIo(&M.PinAlive, 0x1000);
    UnmapIo(&M.PinHsi1, 0x1000);
    M.Prepared = FALSE;
    M.LinkIsUp = M.LinkUp = FALSE;
    return STATUS_SUCCESS;
}

NTSTATUS ModemDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT Init)
{
    WDF_PNPPOWER_EVENT_CALLBACKS Pnp;
    WDF_OBJECT_ATTRIBUTES Attributes;
    WDF_IO_QUEUE_CONFIG QueueConfig;
    WDFDEVICE Device;
    WDFQUEUE Queue;
    NTSTATUS Status;
    DECLARE_CONST_UNICODE_STRING(NtName, WOA64MODEM_NT_DEVICE);
    DECLARE_CONST_UNICODE_STRING(DosName, WOA64MODEM_DOS_DEVICE);

    UNREFERENCED_PARAMETER(Driver);
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&Pnp);
    Pnp.EvtDevicePrepareHardware = ModemPrepareHardware;
    Pnp.EvtDeviceReleaseHardware = ModemReleaseHardware;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &Pnp);
    Status = WdfDeviceInitAssignName(Init, &NtName);
    if (!NT_SUCCESS(Status)) {
        TRACE("MADD", Status, 1);
        return Status;
    }
    Status = WdfDeviceCreate(&Init, WDF_NO_OBJECT_ATTRIBUTES, &Device);
    if (!NT_SUCCESS(Status)) {
        TRACE("MADD", Status, 2);
        return Status;
    }
    (void)WdfDeviceCreateSymbolicLink(Device, &DosName);

    /* the requests at passive level (files, a wait lock); the receives wait in a queue of their own */
    WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
    Attributes.ExecutionLevel = WdfExecutionLevelPassive;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&QueueConfig, WdfIoQueueDispatchParallel);
    QueueConfig.EvtIoDeviceControl = ModemIoControl;
    QueueConfig.PowerManaged = WdfFalse;
    Status = WdfIoQueueCreate(Device, &QueueConfig, &Attributes, &Queue);
    if (NT_SUCCESS(Status)) {
        WDF_IO_QUEUE_CONFIG_INIT(&QueueConfig, WdfIoQueueDispatchManual);
        QueueConfig.PowerManaged = WdfFalse;
        Status = WdfIoQueueCreate(Device, &QueueConfig, WDF_NO_OBJECT_ATTRIBUTES, &M.ReadQueue);
    }
    if (NT_SUCCESS(Status)) {
        WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
        Attributes.ParentObject = Device;
        Status = WdfWaitLockCreate(&Attributes, &M.Lock);
    }
    TRACE("MADD", Status, 0);
    return Status;
}

static void QueryUlong(WDFKEY Key, PCWSTR Name, ULONG *Value)
{
    UNICODE_STRING U;
    ULONG V = 0;

    RtlInitUnicodeString(&U, Name);
    if (NT_SUCCESS(WdfRegistryQueryULong(Key, &U, &V))) {
        *Value = V;
    }
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG Config;
    WDFDRIVER Driver;
    WDFKEY Key;
    ULONG Value = 0, Budget = 128;
    NTSTATUS Status;
    DECLARE_CONST_UNICODE_STRING(DirName, L"FirmwareDir");

    WDF_DRIVER_CONFIG_INIT(&Config, ModemDeviceAdd);
    Status = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &Config, &Driver);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    M.DirU.Buffer = M.Dir;
    M.DirU.Length = 0;
    M.DirU.MaximumLength = sizeof(M.Dir);
    (void)RtlAppendUnicodeToString(&M.DirU, FILES_DIR);
    M.ListenS = 5;
    M.SaveNv = 1;
    M.UseParts = 1;
    M.PreferSaved = 1;
    M.Token = 0x100;
    if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(Driver, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &Key))) {
        QueryUlong(Key, L"MonitorTrace", &Value);
        gTrace = Value == 1;
        QueryUlong(Key, L"TraceBudget", &Budget);
        gTraceLeft = (LONG)(Budget > 4096 ? 4096 : Budget);
        QueryUlong(Key, L"Steps", &M.Steps);
        if (M.Steps > STEPS_MOST) {
            M.Steps = STEPS_MOST;
        }
        QueryUlong(Key, L"DelaySeconds", &M.DelayS);
        if (M.DelayS > 600) {
            M.DelayS = 600;
        }
        QueryUlong(Key, L"ListenSeconds", &M.ListenS);
        if (M.ListenS > 600) {
            M.ListenS = 600;
        }
        QueryUlong(Key, L"HandoverInPlace", &M.HandoverInPlace);
        QueryUlong(Key, L"SaveNv", &M.SaveNv);
        QueryUlong(Key, L"AndroidPartitions", &M.UseParts);
        QueryUlong(Key, L"PreferSavedNv", &M.PreferSaved);
        /* the directory of the files, ending in a backslash (absent or too long: the default stays) */
        {
            WCHAR Buffer[200];
            UNICODE_STRING Dir;
            USHORT Length = 0;

            Dir.Buffer = Buffer;
            Dir.Length = 0;
            Dir.MaximumLength = sizeof(Buffer) - sizeof(WCHAR);
            if (NT_SUCCESS(WdfRegistryQueryUnicodeString(Key, &DirName, &Length, &Dir))) {
                while (Dir.Length >= sizeof(WCHAR) && Dir.Buffer[Dir.Length / sizeof(WCHAR) - 1] == 0) {
                    Dir.Length -= sizeof(WCHAR);
                }
                if (Dir.Length >= 2 * sizeof(WCHAR) && Dir.Buffer[Dir.Length / sizeof(WCHAR) - 1] == L'\\') {
                    M.DirU.Length = 0;
                    RtlCopyUnicodeString(&M.DirU, &Dir);
                }
            }
        }
        WdfRegistryClose(Key);
    }
    TRACE("MDRV", M.Steps, gTraceLeft);
    return STATUS_SUCCESS;
}

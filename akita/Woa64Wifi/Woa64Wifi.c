/*
 * Woa64Wifi: the Pixel 8a's (akita) Wi-Fi chip, stage 1: the PCIe link brought up and the chip's firmware started.
 *
 * The chip is a Broadcom BCM4383 (rev a3; 14e4:4449) on zuma's PCIe channel 1, a Samsung-wrapped DesignWare root
 * complex at 0x13120000 (one lane, Gen2). Windows has no PCI bus on this phone (no MCFG, no root bridge in the DSDT:
 * the root complex is not ECAM and its interrupts are not something pci.sys knows), so this driver owns the whole
 * path the way AkIOS does (xnu/bsd/dev/hakios.akita_pcie.c and hakios.akita_bcm.c, which work on this phone): the
 * pins and the chip's power, the PHY, the root complex and link training, the address translation for configuration
 * and memory accesses, the chip's BARs; then the chip itself: its cores, its ARM halted, the firmware and the board's
 * calibration written into its memory, the ARM started, and the firmware's answer awaited (the address of the area
 * it shares with the host, "pcie_shared", written at the top of its memory in place of the calibration's length
 * token). The message rings, the ioctls and the network interface are later stages.
 *
 * Parameters\Steps = N performs steps 1 to N and stops (absent or 0: nothing is touched); a step that does not find
 * what it needs ends the sequence. The steps run on a thread of their own (seconds of work).
 *
 *   1  reads   the PHYs' isolation bits in the PMU (through the secure monitor), the pins as the bootloader left them
 *   2  writes  the pins: PERST# (gph3-0) an output, low; CLKREQ# (gph3-1) its function; WL_DEV_WAKE (gph3-5) and
 *              WL_HOST_WAKE (gpa5-1) inputs; WL_REG_ON (gph3-4) high, the chip's power; 200 ms
 *   3  writes  the PHY: isolation off, powered down and up, HSI2's unused second PHY off, zuma's settings for this
 *              channel with a Broadcom chip on it; PLL, CDR and offset calibration awaited
 *   4  writes  the root complex, PERST# let go, link training (LTSSM in L0, Gen2 x1); ten tries
 *   5  reads   the chip through the address translation unit: its configuration space, the sizes of its BARs, the
 *              BARs placed (0x60200000, 0x60400000, 0x60800000), chipcommon's identity through BAR0 (0x4383)
 *   6  reads   the chip's cores from its enumeration ROM
 *   7  writes  the chip's completion timeout on, the ARM's backplane powered, the ARM halted, its memory sized
 *   8  writes  the firmware (fw_bcmdhd.bin_4383_a3) to the bottom of the chip's memory, read back; the calibration
 *              (bcmdhd.cal_4383_a3, as a list of NUL-ended "name=value") below the top with its length token in the
 *              last word; 128 random bytes below it; the firmware's first word (its reset vector) at address 0.
 *              The two files are the phone's own (its Android's /vendor/firmware), read from
 *              \SystemRoot\System32\drivers\Woa64Wifi\; without them the sequence ends here
 *   9  runs    the ARM let go; the top word awaited until it is no longer the token: the address of pcie_shared
 * After the last step everything is left as it is (the chip powered, the link up, the firmware running).
 *
 * The register values are the hardware's facts, taken over from AkIOS' two files, which name where each comes from
 * (Google's Android kernel for this phone and its bcmdhd, read for the facts; Linux's brcmfmac for the enumeration
 * ROM scan and the core reset).
 *
 * The device (ACPI\AKWP0009) needs no resources: every block is mapped by its fixed address, as Woa64Thermal does.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <ntddk.h>
#include <wdf.h>
#include <bcrypt.h>

/* ---- where things are (hakios.akita_pcie.c) ---- */

#define PCIE1_ELBI              0x13120000ULL   /* Samsung's wrapper: resets, LTSSM, link state */
#define PCIE1_SOC               0x13134000ULL   /* the PHY's input clock select */
#define PCIE1_UDBG              0x1315c000ULL   /* the external PLL */
#define PCIE1_PHY               0x13160000ULL   /* the PHY's PMA */
#define PCIE1_PCS               0x13140000ULL   /* the PHY's PCS */
#define PCIE1_DBI               0x13400000ULL   /* DesignWare: the root port's configuration space, port logic */
#define PCIE1_ATU               0x13700000ULL   /* the address translation unit */
#define PCIE1_CFG               0x60ffe000ULL   /* the window configuration accesses go out through */
#define PCIE1_CFG_SIZE          0x2000u
#define PCIE1_MEM               0x60000000ULL   /* the window memory accesses go out through, 1:1 */
#define PCIE1_MEM_LIMIT         0x60fdffffULL
#define PCIE2_PHY               0x131b0000ULL   /* HSI2's second PHY */
#define PCIE2_UDBG              0x131ac000ULL

#define PMU_BASE                0x15460000ULL
#define PMU_PCIE1_PHY           (PMU_BASE + 0x3ec8)     /* bit 0: 1 = isolation off; bit 10 set before training */
#define PMU_PCIE2_PHY           (PMU_BASE + 0x3ecc)
#define TENSOR_SMC_PMU_SEC_REG  0x82000504u
#define PMU_REG_READ            0
#define PMU_REG_RMW             2

#define PIN_HSI2                0x13040000ULL   /* gph3 at bank 0 */
#define PIN_FAR_ALIVE           0x154e0000ULL   /* gpa5 at bank 0 */
#define PIN_CON                 0x00            /* 4 bits a pin: 0 input, 1 output, 2.. a function */
#define PIN_DAT                 0x04
#define PIN_PUD                 0x08            /* 4 bits a pin: 0 none, 1 down, 3 up */
#define PIN_DRV                 0x0c
#define GPH3_PERST              0
#define GPH3_CLKREQ             1
#define GPH3_WL_REG_ON          4
#define GPH3_WL_DEV_WAKE        5
#define GPA5_WL_HOST_WAKE       1

#define ELBI_IRQ0               0x000
#define ELBI_IRQ1               0x004
#define ELBI_IRQ2               0x008
#define ELBI_LTSSM_ENABLE       0x054
#define ELBI_XFER_PENDING       0x074
#define ELBI_DEVICE_TYPE        0x080
#define ELBI_LINKUP             0x2c8           /* LTSSM state in bits 5:0 */
#define ELBI_PM_DSTATE          0x2e8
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
#define LTSSM_L1_IDLE           0x14

#define CFG_ID                  0x00
#define CFG_COMMAND             0x04
#define CFG_CLASS_REV           0x08
#define CFG_BAR(n)              (0x10 + 4 * (n))
#define CFG_BUSES               0x18
#define CFG_MEM_WINDOW          0x20
#define CFG_PREF_WINDOW         0x24
#define CFG_PREF_BASE_HI        0x28
#define CFG_PREF_LIMIT_HI       0x2c
#define CFG_INTERRUPT           0x3c
#define RC_PM_CAP               0x40
#define RC_EXP_CAP              0x70
#define EXP_LNKCAP              0x0c
#define EXP_LNKCTL_STA          0x10
#define EXP_DEVCTL2             0x28
#define EXP_LNKCTL2             0x30
#define DBI_PORT_LINK_CTRL      0x710
#define DBI_GEN2_CTRL           0x80c
#define DBI_GEN3_EQ_CTRL        0x890
#define DBI_MISC_CONTROL        0x8bc           /* bit 0: read-only registers writable */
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

#define BCM_VENDOR              0x14e4
#define EP_BAR0                 0x60200000ULL   /* where Android puts the BARs */
#define EP_BAR2                 0x60400000ULL
#define EP_BAR4                 0x60800000ULL

/* ---- the chip (hakios.akita_bcm.c) ---- */

#define FW_DIR                  L"\\SystemRoot\\System32\\drivers\\Woa64Wifi\\"
#define FW_PATH                 FW_DIR L"fw_bcmdhd.bin_4383_a3"
#define NVRAM_PATH              FW_DIR L"bcmdhd.cal_4383_a3"
#define FILE_MOST               0x400000u

#define BCM_CFG_BAR0_WIN        0x80            /* the backplane address BAR0's first 4 KB show */
#define BCM_CFG_BAR1_WIN        0x84            /* BAR2's window (4 MB aligned) */
#define BCM_CFG_INT_MASK        0x94
#define BCM_CFG_INT_MASK_CTO    (1u << 16)
#define BCM_CFG_INT_MASK_SERR   0x4u
#define BAR0_SIZE               0x4000u         /* what is mapped of BAR0: the window, the PCIe core at +0x2000 */
#define BAR0_PCIE_CORE          0x2000u
#define BAR2_SIZE               0x400000u

#define PCIE_CPL_TO_CTRL        0x3c
#define PCIE_CONFIG_IND_ADDR    0x120
#define PCIE_CONFIG_IND_DATA    0x124
#define PCIE_POWER_CONTROL      0x1e8
#define SRPWR_ARM_DOMAIN        0x2u
#define SRPWR_REQ_SHIFT         8
#define SRPWR_STATUS_SHIFT      16
#define CTO_CTRL_ANDROID        0x8a058000u

#define CC_BASE                 0x18000000u
#define CC_CHIPID               0x000
#define CC_BL_SCRATCH_TO_BL     0x0d0
#define CC_BL_SCRATCH_FROM_BL   0x0d4
#define CC_EROMPTR              0x0fc

#define DMP_DESC_TYPE_MSK       0x0000000fu
#define DMP_DESC_EMPTY          0x0u
#define DMP_DESC_VALID          0x1u
#define DMP_DESC_COMPONENT      0x1u
#define DMP_DESC_MASTER_PORT    0x3u
#define DMP_DESC_ADDRESS        0x5u
#define DMP_DESC_ADDRSIZE_GT32  0x8u
#define DMP_DESC_EOT            0xfu
#define DMP_COMP_PARTNUM(v)     (((v) >> 8) & 0xfffu)
#define DMP_COMP_REVISION(v)    (((v) >> 24) & 0xffu)
#define DMP_COMP_NUM_SWRAP(v)   (((v) >> 19) & 0x1fu)
#define DMP_COMP_NUM_MWRAP(v)   (((v) >> 14) & 0x1fu)
#define DMP_SLAVE_ADDR_BASE     0xfffff000u
#define DMP_SLAVE_TYPE(v)       (((v) >> 6) & 3u)
#define DMP_SLAVE_TYPE_SLAVE    0u
#define DMP_SLAVE_TYPE_SWRAP    2u
#define DMP_SLAVE_TYPE_MWRAP    3u
#define DMP_SLAVE_SIZE_TYPE(v)  (((v) >> 4) & 3u)
#define DMP_SLAVE_SIZE_4K       0u
#define DMP_SLAVE_SIZE_8K       1u
#define DMP_SLAVE_SIZE_DESC     3u

#define CORE_PMU                0x827
#define CORE_PCIE2              0x83c
#define CORE_ARM_CR4            0x83e
#define CORE_GCI                0x840

#define AI_IOCTRL               0x408
#define AI_IOSTATUS             0x500
#define AI_RESETCTRL            0x800
#define AI_RESETSTATUS          0x804
#define AIRC_RESET              1u
#define SICF_CLOCK_EN           0x1u
#define SICF_FGC                0x2u
#define SICF_CPUHALT            0x20u

#define CR4_CAP                 0x04
#define CR4_BANKIDX             0x40
#define CR4_BANKINFO            0x44

#define RAM_BASE_4383           0x6e0000u
#define RNG_TLV_TYPE            0xfeedc0deu
#define RNG_BYTES               128u

#define SHARED_FLAGS            0
#define SHARED_H2D_MB_ADDR      40
#define SHARED_D2H_MB_ADDR      44
#define SHARED_RING_INFO_ADDR   48

#define POOL_TAG                'iW46'
#define STEPS_MOST              9

/*
 * Bring-up tracing: with Parameters\MonitorTrace = 1 steps are reported to the EL2 monitor (HVC #0x415A). Never set
 * it without that monitor: HVC is undefined at EL1 when nothing runs at EL2. gTraceLeft caps this driver's share of the
 * monitor's per-boot trace budget.
 */
extern void Woa64WifiHvcTrace(ULONG Tag, ULONG64 A, ULONG64 B);
extern ULONG64 Woa64WifiSmc(ULONG64 Function, ULONG64 A1, ULONG64 A2, ULONG64 A3, ULONG64 A4);
static BOOLEAN gTrace;
static LONG gTraceLeft = 48;
#define TAG4(s) ((ULONG)(s)[0] | ((ULONG)(s)[1] << 8) | ((ULONG)(s)[2] << 16) | ((ULONG)(s)[3] << 24))
#define TRACE(t, a, b) do { if (gTrace && InterlockedDecrement(&gTraceLeft) >= 0) \
                                Woa64WifiHvcTrace(TAG4(t), (ULONG64)(a), (ULONG64)(b)); } while (0)

/*
 * Diagnostics block, always kept: the monitor finds it in the loaded image by its magic "W64DIAG1" and prints it at its
 * planned reset. Words: 1 step reached | failure << 32 (step * 100 + n, 0: none); 2 PHY locks (bit 0 PLL, 1 CDR,
 * 2 offset calibration, 3 external PLL) | PMU PHY control << 32; 3 link status | tries << 32; 4 the chip's
 * vendor:device | class/revision << 32; 5 chipcommon's identity | PCIe core revision << 32; 6 memory size |
 * memory base << 32; 7 pcie_shared's address | its flags << 32.
 */
static volatile ULONG64 gDiag[8] = { 0x3147414944343657ULL, 0, 0, 0, 0, 0, 0, 0 };

typedef struct _CORE {
    USHORT Id;
    UCHAR  Rev;
    ULONG  Base, Wrap;
} CORE;
#define CORES_MOST 32

/* one chip in the phone: its state is the driver's */
static struct {
    volatile UCHAR *PinHsi2, *PinFar, *Elbi, *Soc, *Udbg, *Phy, *Pcs, *Dbi, *Atu, *Phy2, *Udbg2, *Cfg, *Bar0, *Bar2;
    ULONG   Bar0Win, Bar2Win;
    CORE    Cores[CORES_MOST];
    ULONG   CoreCount;
    ULONG   RamBase, RamSize, Shared;
    ULONG   Steps, Step;
    PVOID   Thread;
    volatile LONG Stop;
} W;

DRIVER_INITIALIZE DriverEntry;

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

static volatile UCHAR *MapIo(ULONG64 Phys, ULONG Size)
{
    PHYSICAL_ADDRESS Pa;

    Pa.QuadPart = (LONGLONG)Phys;
    return (volatile UCHAR *)MmMapIoSpace(Pa, Size, MmNonCached);
}

static void UnmapIo(volatile UCHAR **Va, ULONG Size)
{
    if (*Va != NULL) {
        MmUnmapIoSpace((PVOID)*Va, Size);
        *Va = NULL;
    }
}

/* the step N begun if the Steps value reaches it */
static BOOLEAN Announce(ULONG N)
{
    if (N > W.Steps || W.Stop) {
        return FALSE;
    }
    W.Step = N;
    gDiag[1] = (gDiag[1] & 0xffffffff00000000ULL) | N;
    TRACE("WSTP", N, W.Steps);
    return TRUE;
}

static void Failed(ULONG Code, ULONG64 A, ULONG64 B)
{
    gDiag[1] = (gDiag[1] & 0xffffffffULL) | ((ULONG64)(W.Step * 100 + Code) << 32);
    TRACE("WERR", W.Step * 100 + Code, A);
    UNREFERENCED_PARAMETER(B);
}

/* ---- the PMU's PHY isolation, through the secure monitor ---- */

static ULONG PmuRead(ULONG64 Address)
{
    return (ULONG)Woa64WifiSmc(TENSOR_SMC_PMU_SEC_REG, Address, PMU_REG_READ, 0, 0);
}

static void PmuUpdate(ULONG64 Address, ULONG Mask, ULONG Value)
{
    ULONG64 R = Woa64WifiSmc(TENSOR_SMC_PMU_SEC_REG, Address, PMU_REG_RMW, Mask, Value);

    if (R != 0) {
        TRACE("WPMX", Address, R);                  /* the secure monitor refused */
    }
}

/* ---- pins ---- */

static void PinSet(volatile UCHAR *Bank, ULONG Pin, ULONG Function, LONG Pud, LONG Level)
{
    ULONG V;

    if (Level >= 0) {                               /* the level first, so that an output starts at it */
        V = Rd(Bank, PIN_DAT) & ~(1u << Pin);
        Wr(Bank, PIN_DAT, V | ((ULONG)Level << Pin));
    }
    if (Pud >= 0) {
        V = Rd(Bank, PIN_PUD) & ~(0xfu << (4 * Pin));
        Wr(Bank, PIN_PUD, V | ((ULONG)Pud << (4 * Pin)));
    }
    V = Rd(Bank, PIN_CON) & ~(0xfu << (4 * Pin));
    Wr(Bank, PIN_CON, V | (Function << (4 * Pin)));
}

static void PinsSay(const char *Tag)
{
    TRACE(Tag, ((ULONG64)Rd(W.PinHsi2, PIN_CON) << 32) | Rd(W.PinHsi2, PIN_DAT),
          ((ULONG64)Rd(W.PinFar, PIN_CON) << 32) | Rd(W.PinFar, PIN_DAT));
}

/* ---- the PHY (zuma, channel 1; a Broadcom chip on it) ---- */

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

static void PhyPowerDownAt(volatile UCHAR *Phy, volatile UCHAR *Udbg)
{
    ClearBits(Phy, 0x204, 0x3u << 2);
    Wr(Phy, 0x1044, 0x2a);
    Wr(Phy, 0x1048, 0xaa);
    Wr(Phy, 0x104c, 0xa8);
    Wr(Phy, 0x1050, 0x80);
    Wr(Phy, 0x185c, 0x0a);
    StallUs(1);
    Wr(Phy, 0x0208, 0xff);
    StallUs(1);
    Wr(Phy, 0x0580, 0x0a);
    Wr(Phy, 0x0928, 0xaa);
    Wr(Phy, 0x000c, 0x0a);                          /* common bias, PLL off */
    StallUs(50);
    ClearBits(Udbg, 0x700, 1u << 0);                /* the external PLL gated */
    StallUs(10);
}

static void PhyPowerUp(void)
{
    SetBits(W.Udbg, 0x700, 1u << 0);                /* the external PLL ungated */
    StallUs(100);
    Wr(W.Phy, 0x000c, 0x00);
    Wr(W.Phy, 0x0928, 0x55);
    Wr(W.Phy, 0x0580, 0x02);
    Wr(W.Phy, 0x0208, 0x00);
    Wr(W.Phy, 0x1044, 0x00);
    Wr(W.Phy, 0x1048, 0x00);
    Wr(W.Phy, 0x104c, 0x00);
    Wr(W.Phy, 0x1050, 0x00);
    Wr(W.Phy, 0x185c, 0x00);
    StallUs(10);
}

static const struct { USHORT Off; UCHAR Value; } PhyCommon[] = {
    { 0x0000, 0x88 }, { 0x001c, 0x66 }, { 0x01f4, 0x00 }, { 0x0514, 0x59 }, { 0x051c, 0x11 }, { 0x062c, 0x0e },
    { 0x0644, 0x22 }, { 0x0688, 0x03 }, { 0x06d4, 0x28 }, { 0x0788, 0x64 }, { 0x078c, 0x64 }, { 0x0790, 0x50 },
    { 0x0794, 0x50 }, { 0x0944, 0x05 }, { 0x0948, 0x05 }, { 0x094c, 0x05 }, { 0x0950, 0x05 },
    /* the 38.4 MHz reference clock to the external PLL */
    { 0x0590, 0x02 }, { 0x07f8, 0xb0 }, { 0x0730, 0x08 },
    { 0x0344, 0xc0 },                               /* delay in L1.2: 7.68 us */
    { 0x0040, 0x04 }, { 0x0204, 0x03 }, { 0x02d4, 0x1f }, { 0x0358, 0x10 },  /* CLKREQ# not followed in L1.2 */
    { 0x0018, 0x01 },                               /* ERIO on */
    { 0x0514, 0x5b }, { 0x0608, 0x0c }, { 0x060c, 0x0f }, { 0x0610, 0x0f }, { 0x0614, 0x0f }, { 0x0618, 0x0f },
    { 0x0510, 0x80 }, { 0x0688, 0x03 }, { 0x0644, 0x23 }, { 0x0624, 0x11 },
    { 0x0630, 0x0f }, { 0x06d0, 0x53 },             /* PLL margin for ERIO (Gen1, Gen2) */
    /* the lane */
    { 0x1140, 0x04 }, { 0x1144, 0x04 }, { 0x1148, 0x04 }, { 0x114c, 0x02 }, { 0x1150, 0x00 }, { 0x1154, 0x00 },
    { 0x1158, 0x00 }, { 0x115c, 0x00 }, { 0x12cc, 0x1c }, { 0x12dc, 0x6c }, { 0x130c, 0x29 }, { 0x13b4, 0x2f },
    { 0x1a64, 0x05 }, { 0x1a68, 0x05 }, { 0x1a84, 0x05 }, { 0x1a88, 0x05 }, { 0x1a98, 0x00 }, { 0x1a9c, 0x00 },
    { 0x1aa8, 0x07 }, { 0x1ab8, 0x00 }, { 0x1abc, 0x00 }, { 0x1af8, 0x90 }, { 0x1b34, 0x03 }, { 0x1bb0, 0x03 },
    { 0x1bb4, 0x03 }, { 0x1bc0, 0x06 }, { 0x1bc4, 0x06 }, { 0x1be8, 0x01 }, { 0x1bf8, 0x04 }, { 0x1c98, 0x00 },
    { 0x1ca4, 0x81 },
    /* a Broadcom chip: the link going down on leaving L1 substates */
    { 0x1b20, 0x02 }, { 0x1340, 0x23 }, { 0x002c, 0x3c },
};

/* the PHY set; what locked: bit 0 PLL (the one that has to), 1 CDR, 2 offset calibration, 3 the external PLL */
static ULONG PhyConfig(void)
{
    ULONG i, Locks = 0;

    Wr(W.Phy, 0x032c, 0x3);                         /* the PHY's input clock ungated */
    SetBits(W.Udbg, 0x700, 1u << 0);                /* the external PLL out of its init */
    ClearBits(W.Udbg, 0x700, 1u << 1);              /* ... and its RESETB overridden */
    Locks |= WaitBit(W.Udbg, 0x734, 2) ? 8 : 0;
    ClearBits(W.Soc, 0x4, 1u << 2);                 /* the PHY's input clock: the external PLL, not TCXO */
    SetBits(W.Soc, 0x4, 0x3u << 4);
    Wr(W.Elbi, ELBI_DEVICE_TYPE, 0x4);              /* root port */
    Wr(W.Elbi, ELBI_SOFT_RESET, 0xf);               /* soft power reset */
    Wr(W.Elbi, ELBI_SOFT_RESET, 0xd);
    StallUs(10);
    Wr(W.Elbi, ELBI_SOFT_RESET, 0xf);
    StallUs(10);
    Wr(W.Elbi, ELBI_PMA_RST1, 1);                   /* the PMA's resets asserted */
    Wr(W.Elbi, ELBI_PMA_RST2, 1);
    Wr(W.Elbi, ELBI_PMA_RST0, 1);
    Wr(W.Elbi, ELBI_PMA_RST1, 0);
    Wr(W.Elbi, ELBI_PMA_RST2, 0);
    Wr(W.Elbi, ELBI_PMA_RST0, 0);
    Wr(W.Elbi, ELBI_SLV_PEND_SEL_NAK, 1);           /* a pending slave access is answered (NAK), not left hanging */

    for (i = 0; i < ARRAYSIZE(PhyCommon); i++) {
        Wr(W.Phy, PhyCommon[i].Off, PhyCommon[i].Value);
    }
    SetBits(W.Phy, 0x1350, 0x1);

    Wr(W.Pcs, 0x190, 0x100b0604);
    Wr(W.Pcs, 0x154, 0x000700d5);
    Wr(W.Pcs, 0x100, 0x16400000);
    Wr(W.Pcs, 0x104, 0x08600000);
    Wr(W.Pcs, 0x114, 0x18500000);
    Wr(W.Pcs, 0x124, 0x60700000);
    Wr(W.Pcs, 0x174, 0x00000007);
    Wr(W.Pcs, 0x178, 0x00000100);
    Wr(W.Pcs, 0x17c, 0x00000700);                   /* (a Broadcom chip) */
    Wr(W.Pcs, 0x110, 0x01600202);                   /* (a Broadcom chip) */

    Wr(W.Elbi, ELBI_PMA_RST1, 1);                   /* the PMA's resets let go */
    StallUs(10);
    Wr(W.Elbi, ELBI_PMA_RST2, 1);
    Wr(W.Elbi, ELBI_PMA_RST0, 1);

    /* (Android waits for all three and only logs what it found: the PLL is what has to lock) */
    Locks |= WaitBit(W.Phy, 0x0a80, 0) ? 1 : 0;
    Locks |= WaitBit(W.Phy, 0x15c0, 4) ? 2 : 0;
    Locks |= WaitBit(W.Phy, 0x140c, 7) ? 4 : 0;

    Wr(W.Phy, 0x032c, 0x0);
    Wr(W.Elbi, ELBI_DBI_L1_EXIT_DIS, 1);            /* L1 exit off by DBI */
    return Locks;
}

/* ---- the root complex ---- */

static void SetupRc(void)
{
    volatile UCHAR *Dbi = W.Dbi;
    ULONG V;

    /* DesignWare's */
    SetBits(Dbi, DBI_MISC_CONTROL, 1);              /* read-only registers writable */
    V = Rd(Dbi, RC_EXP_CAP + EXP_LNKCTL2) & ~0xfu;
    Wr(Dbi, RC_EXP_CAP + EXP_LNKCTL2, V | 2);       /* max-link-speed 2: 5 GT/s */
    V = Rd(Dbi, DBI_PORT_LINK_CTRL);
    V &= ~(1u << 7);                                /* no fast link mode */
    V |= 1u << 5;                                   /* DLL link enable */
    V = (V & ~(0x3fu << 16)) | (0x1u << 16);        /* one lane */
    Wr(Dbi, DBI_PORT_LINK_CTRL, V);
    V = Rd(Dbi, DBI_GEN2_CTRL);
    Wr(Dbi, DBI_GEN2_CTRL, (V & ~(0x1fu << 8)) | (0x1u << 8));
    Wr(Dbi, CFG_BAR(0), 0x00000004);
    Wr(Dbi, CFG_BAR(1), 0x00000000);
    V = Rd(Dbi, CFG_INTERRUPT);
    Wr(Dbi, CFG_INTERRUPT, (V & 0xffff00ffu) | 0x00000100u);
    V = Rd(Dbi, CFG_BUSES);
    Wr(Dbi, CFG_BUSES, (V & 0xff000000u) | 0x00ff0100u);    /* primary 0, secondary 1, subordinate 0xff */
    V = Rd(Dbi, CFG_COMMAND);
    Wr(Dbi, CFG_COMMAND, (V & 0xffff0000u) | 0x1u | 0x2u | 0x4u | 0x100u);  /* I/O, memory, bus master, SERR */
    Wr(Dbi, CFG_BAR(0), 0);
    V = Rd(Dbi, CFG_CLASS_REV);
    Wr(Dbi, CFG_CLASS_REV, (V & 0xffffu) | (0x0604u << 16));        /* a PCI-to-PCI bridge */
    SetBits(Dbi, DBI_GEN2_CTRL, 1u << 17);          /* speed change */
    ClearBits(Dbi, DBI_MISC_CONTROL, 1);

    /* Samsung's */
    Wr(Dbi, DBI_MISC_CONTROL, 1);
    Wr(Dbi, CFG_ID, 0x144du | ((0xececu + 1) << 16));       /* Samsung, 0xeced (channel 1) */
    V = Rd(Dbi, RC_EXP_CAP + EXP_LNKCAP);
    V &= ~((0x7u << 15) | 0xfu);
    V |= (0x7u << 15) | 3;                          /* L1 exit latency 64 us; speeds to 8 GT/s */
    Wr(Dbi, RC_EXP_CAP + EXP_LNKCAP, V);
    Wr(Dbi, DBI_AUX_CLK_FREQ, 0x1a);                /* 26 MHz */
    Wr(Dbi, DBI_L1_SUBSTATES, 0xea);
    Wr(Dbi, RC_PM_CAP + 4, 0);                      /* power management control and status */
    V = Rd(Dbi, RC_EXP_CAP + EXP_LNKCTL2) & ~0xfu;
    Wr(Dbi, RC_EXP_CAP + EXP_LNKCTL2, V | 2);       /* the target speed: Gen2 */
    V = Rd(Dbi, RC_EXP_CAP + EXP_DEVCTL2) & ~0xfu;
    Wr(Dbi, RC_EXP_CAP + EXP_DEVCTL2, V | 5);       /* completion timeout 16-55 ms */
}

static BOOLEAN EstablishLink(void)
{
    ULONG Attempt;

    for (Attempt = 1; Attempt <= 10 && !W.Stop; Attempt++) {
        ULONG State = 0, Speed, V, Count;

        if (Attempt > 1) {
            (void)PhyConfig();
        }
        PmuUpdate(PMU_PCIE1_PHY, 0x400, 0x400);
        Wr(W.Udbg, 0x800, 0x421);
        Wr(W.Phy, 0x032c, 0x0);
        Wr(W.Dbi, DBI_GEN3_EQ_CTRL, 0x12000);       /* equalisation off */

        PinSet(W.PinHsi2, GPH3_PERST, 1, -1, 1);    /* PERST# let go */
        SleepMs(16);                                /* perst-delay-us 15000 */

        SetBits(W.Elbi, ELBI_REQ_EXIT_L1_MODE, 0x1u | (0x1u << 4));
        Wr(W.Elbi, ELBI_LINKDOWN_RST_CTRL, 0x2);
        Wr(W.Elbi, ELBI_XFER_PENDING, 0x1);
        ClearBits(W.Elbi, ELBI_QCH_SEL, 0xfffu);    /* no clock gating (ip-ver 0x986500) */
        Wr(W.Elbi, ELBI_MSTR_PEND_SEL_NAK, 1);
        Wr(W.Elbi, ELBI_DBI_L1_EXIT_DIS, 1);

        SetupRc();

        ClearBits(W.Elbi, ELBI_HISTORY_CHECK, 1u << 2);
        Wr(W.Elbi, ELBI_STATE_POWER_S, 0xffffffffu);
        Wr(W.Elbi, ELBI_STATE_POWER_M, 0xffffffffu);
        SetBits(W.Elbi, ELBI_HISTORY_CHECK, 0x3);

        Wr(W.Elbi, ELBI_LTSSM_ENABLE, 1);
        for (Count = 0; Count < 4800; Count++) {
            State = Rd(W.Elbi, ELBI_LINKUP) & 0x3f;
            if (State == LTSSM_L0) {
                break;
            }
            StallUs(10);
        }
        if (State != LTSSM_L0) {
            if (Attempt <= 2 || Attempt == 10) {
                TRACE("W4NO", Attempt, State);      /* no link this try */
            }
            PinSet(W.PinHsi2, GPH3_PERST, 1, -1, 0);
            Wr(W.Elbi, ELBI_LTSSM_ENABLE, 0);
            continue;
        }
        SleepMs(3);                                 /* from Gen1 to the target speed */
        V = Rd(W.Dbi, RC_EXP_CAP + EXP_LNKCTL_STA);
        Speed = (V >> 16) & 0xf;
        gDiag[3] = V | ((ULONG64)Attempt << 32);
        TRACE("W4LK", V, ((ULONG64)Attempt << 32) | (Count * 10));  /* link status (speed 19:16, width 25:20) */
        if (Speed < 2) {                            /* below Gen2: again */
            PinSet(W.PinHsi2, GPH3_PERST, 1, -1, 0);
            Wr(W.Elbi, ELBI_LTSSM_ENABLE, 0);
            continue;
        }
        for (Count = 0; Count < 4800; Count++) {
            State = Rd(W.Elbi, ELBI_LINKUP) & 0x3f;
            if (State >= LTSSM_L0 && State <= LTSSM_L1_IDLE) {
                break;
            }
            StallUs(10);
        }
        Wr(W.Elbi, ELBI_IRQ0, Rd(W.Elbi, ELBI_IRQ0));
        Wr(W.Elbi, ELBI_IRQ1, Rd(W.Elbi, ELBI_IRQ1));
        Wr(W.Elbi, ELBI_IRQ2, Rd(W.Elbi, ELBI_IRQ2));
        return TRUE;
    }
    return FALSE;
}

/* ---- the chip, from the root complex's side ---- */

static void AtuRegion(ULONG N, ULONG Type, ULONG64 Base, ULONG64 Limit, ULONG64 Target)
{
    volatile UCHAR *R = W.Atu + 0x200 * N;

    Wr(R, ATU_CR1, Type);
    Wr(R, ATU_BASE_LO, (ULONG)Base);
    Wr(R, ATU_BASE_HI, (ULONG)(Base >> 32));
    Wr(R, ATU_LIMIT, (ULONG)Limit);
    Wr(R, ATU_TARGET_LO, (ULONG)Target);
    Wr(R, ATU_TARGET_HI, (ULONG)(Target >> 32));
    Wr(R, ATU_CR2, 1u << 31);
}

/* the size a BAR asks for: all ones written, read back, the old value put back */
static ULONG64 BarSize(ULONG N, BOOLEAN *Is64)
{
    ULONG Old = Rd(W.Cfg, CFG_BAR(N)), Lo, Hi = 0xffffffffu, OldHi;

    *Is64 = ((Old >> 1) & 3) == 2;
    Wr(W.Cfg, CFG_BAR(N), 0xffffffffu);
    Lo = Rd(W.Cfg, CFG_BAR(N)) & ~0xfu;
    Wr(W.Cfg, CFG_BAR(N), Old);
    if (*Is64) {
        OldHi = Rd(W.Cfg, CFG_BAR(N + 1));
        Wr(W.Cfg, CFG_BAR(N + 1), 0xffffffffu);
        Hi = Rd(W.Cfg, CFG_BAR(N + 1));
        Wr(W.Cfg, CFG_BAR(N + 1), OldHi);
    }
    if (Lo == 0 && (!*Is64 || Hi == 0)) {
        return 0;
    }
    return ~(((ULONG64)Hi << 32) | Lo) + 1;
}

static void BarPlace(ULONG N, ULONG64 Address)
{
    Wr(W.Cfg, CFG_BAR(N), (ULONG)Address | (Rd(W.Cfg, CFG_BAR(N)) & 0xfu));
    if (((Rd(W.Cfg, CFG_BAR(N)) >> 1) & 3) == 2) {
        Wr(W.Cfg, CFG_BAR(N + 1), (ULONG)(Address >> 32));
    }
}

static BOOLEAN ChipFound(void)
{
    ULONG Id, Class, V, N;
    ULONG64 Sizes[3] = { 0, 0, 0 };

    /* region 0: configuration accesses to bus 1, device 0; region 1: memory, 1:1 */
    AtuRegion(0, ATU_TYPE_CFG0, PCIE1_CFG, PCIE1_CFG + PCIE1_CFG_SIZE - 1, 1u << 24);
    AtuRegion(1, ATU_TYPE_MEM, PCIE1_MEM, PCIE1_MEM_LIMIT, PCIE1_MEM);
    Wr(W.Elbi, ELBI_XFER_PENDING, 0x0);

    Id = Rd(W.Cfg, CFG_ID);
    Class = Rd(W.Cfg, CFG_CLASS_REV);
    gDiag[4] = Id | ((ULONG64)Class << 32);
    TRACE("W5ID", Id, ((ULONG64)Class << 32) | Rd(W.Cfg, CFG_COMMAND));
    if ((Id & 0xffff) != BCM_VENDOR) {
        Failed(1, Id, 0);                           /* not Broadcom's */
        return FALSE;
    }
    for (N = 0; N < 6; N++) {
        BOOLEAN Is64;
        ULONG64 Size = BarSize(N, &Is64);

        if ((N & 1) == 0) {
            Sizes[N / 2] = Size;
        }
        if (Is64) {
            N++;
        }
    }
    TRACE("W5SZ", (Sizes[0] << 32) | (ULONG)Sizes[1], Sizes[2]);    /* Android: 64 KB, 4 MB, 1 MB */

    /* the root port's windows, then the chip's BARs, as Android had them */
    Wr(W.Dbi, CFG_MEM_WINDOW, 0x6020u | (0x6070u << 16));   /* 0x60200000 - 0x607fffff */
    Wr(W.Dbi, CFG_PREF_WINDOW, 0x6081u | (0x6081u << 16));  /* 0x60800000 - 0x608fffff, 64-bit */
    Wr(W.Dbi, CFG_PREF_BASE_HI, 0);
    Wr(W.Dbi, CFG_PREF_LIMIT_HI, 0);
    BarPlace(0, EP_BAR0);
    BarPlace(2, EP_BAR2);
    BarPlace(4, EP_BAR4);
    V = Rd(W.Cfg, CFG_COMMAND);
    Wr(W.Cfg, CFG_COMMAND, (V & 0xffff0000u) | 0x2u | 0x4u);        /* memory, bus master */
    TRACE("W5BA", ((ULONG64)Rd(W.Cfg, CFG_BAR(0)) << 32) | Rd(W.Cfg, CFG_BAR(2)),
          ((ULONG64)Rd(W.Cfg, CFG_BAR(4)) << 32) | (Rd(W.Cfg, CFG_COMMAND) & 0xffff));

    /* BAR0's first 4 KB on chipcommon: its identity register */
    Wr(W.Cfg, BCM_CFG_BAR0_WIN, CC_BASE);
    W.Bar0Win = CC_BASE;
    if (W.Bar0 == NULL) {
        W.Bar0 = MapIo(EP_BAR0, BAR0_SIZE);
    }
    if (W.Bar0 == NULL) {
        Failed(2, 0, 0);
        return FALSE;
    }
    Id = Rd(W.Bar0, 0);
    gDiag[5] = Id;
    TRACE("W5CC", Id, Rd(W.Cfg, BCM_CFG_BAR0_WIN));         /* chip 15:0 (0x4383), revision 19:16 (2 = a3) */
    if ((Id & 0xffff) != 0x4383) {
        Failed(3, Id, 0);
        return FALSE;
    }
    return TRUE;
}

/* ---- the chip's own registers and memory ---- */

/* any backplane address through BAR0's 4 KB window */
static ULONG BpRd(ULONG Address)
{
    ULONG Win = Address & ~0xfffu;

    if (Win != W.Bar0Win) {
        Wr(W.Cfg, BCM_CFG_BAR0_WIN, Win);
        W.Bar0Win = Win;
    }
    return Rd(W.Bar0, Address & 0xfff);
}

static void BpWr(ULONG Address, ULONG Value)
{
    ULONG Win = Address & ~0xfffu;

    if (Win != W.Bar0Win) {
        Wr(W.Cfg, BCM_CFG_BAR0_WIN, Win);
        W.Bar0Win = Win;
    }
    Wr(W.Bar0, Address & 0xfff, Value);
}

static __inline ULONG PcieRd(ULONG Off)
{
    return Rd(W.Bar0, BAR0_PCIE_CORE + Off);
}

static __inline void PcieWr(ULONG Off, ULONG Value)
{
    Wr(W.Bar0, BAR0_PCIE_CORE + Off, Value);
}

/* the chip's memory (any backplane address) through BAR2's 4 MB window */
static volatile UCHAR *MemAt(ULONG Address)
{
    ULONG Win = Address & ~(BAR2_SIZE - 1);

    if (Win != W.Bar2Win) {
        Wr(W.Cfg, BCM_CFG_BAR1_WIN, Win);
        W.Bar2Win = Win;
    }
    return W.Bar2 + (Address - Win);
}

static ULONG MemRd(ULONG Address)
{
    return READ_REGISTER_ULONG((volatile ULONG *)MemAt(Address));
}

static void MemWr(ULONG Address, ULONG Value)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)MemAt(Address), Value);
}

static ULONG WordOf(const UCHAR *Data, ULONG Length, ULONG At)
{
    ULONG V = 0;

    RtlCopyMemory(&V, Data + At, Length - At >= 4 ? 4 : Length - At);
    return V;
}

/* Length bytes (rounded up to words, the tail zero-filled) from Data to the chip's Address */
static void MemWrite(ULONG Address, const UCHAR *Data, ULONG Length)
{
    ULONG i;

    for (i = 0; i < Length; i += 4) {
        MemWr(Address + i, WordOf(Data, Length, i));
    }
}

/* how many words differ between Data and the chip's Address */
static ULONG MemCompare(ULONG Address, const UCHAR *Data, ULONG Length)
{
    ULONG i, Bad = 0;

    for (i = 0; i < Length; i += 4) {
        if (MemRd(Address + i) != WordOf(Data, Length, i)) {
            Bad++;
        }
    }
    return Bad;
}

/* ---- the cores (the enumeration ROM, brcmfmac's way) ---- */

static CORE *CoreFind(USHORT Id)
{
    ULONG i;

    for (i = 0; i < W.CoreCount; i++) {
        if (W.Cores[i].Id == Id) {
            return &W.Cores[i];
        }
    }
    return NULL;
}

static ULONG EromNext(ULONG *At, ULONG *Type)
{
    ULONG V = BpRd(*At);

    *At += 4;
    if (Type != NULL) {
        *Type = V & DMP_DESC_TYPE_MSK;
        if ((*Type & ~DMP_DESC_ADDRSIZE_GT32) == DMP_DESC_ADDRESS) {
            *Type = DMP_DESC_ADDRESS;
        }
    }
    return V;
}

/* a component's register and wrapper addresses */
static BOOLEAN EromRegAddr(ULONG *At, ULONG *Base, ULONG *Wrap)
{
    ULONG Type, V, WrapType, Guard = 0;

    *Base = 0;
    *Wrap = 0;
    V = EromNext(At, &Type);
    if (Type == DMP_DESC_MASTER_PORT) {
        WrapType = DMP_SLAVE_TYPE_MWRAP;
    } else if (Type == DMP_DESC_ADDRESS) {
        *At -= 4;
        WrapType = DMP_SLAVE_TYPE_SWRAP;
    } else {
        *At -= 4;
        return FALSE;
    }
    do {
        ULONG SzType, SType;

        do {
            V = EromNext(At, &Type);
            if (Type == DMP_DESC_EOT || ++Guard > 0x400) {
                *At -= 4;
                return FALSE;
            }
        } while (Type != DMP_DESC_ADDRESS && Type != DMP_DESC_COMPONENT);
        if (Type == DMP_DESC_COMPONENT) {
            *At -= 4;
            return TRUE;
        }
        if (V & DMP_DESC_ADDRSIZE_GT32) {
            (void)EromNext(At, NULL);
        }
        SzType = DMP_SLAVE_SIZE_TYPE(V);
        if (SzType == DMP_SLAVE_SIZE_DESC) {
            ULONG Sz = EromNext(At, NULL);

            if (Sz & DMP_DESC_ADDRSIZE_GT32) {
                (void)EromNext(At, NULL);
            }
        }
        if (SzType != DMP_SLAVE_SIZE_4K && SzType != DMP_SLAVE_SIZE_8K) {
            continue;
        }
        SType = DMP_SLAVE_TYPE(V);
        if (*Base == 0 && SType == DMP_SLAVE_TYPE_SLAVE) {
            *Base = V & DMP_SLAVE_ADDR_BASE;
        }
        if (*Wrap == 0 && SType == WrapType) {
            *Wrap = V & DMP_SLAVE_ADDR_BASE;
        }
    } while (*Base == 0 || *Wrap == 0);
    return TRUE;
}

static BOOLEAN EromScan(void)
{
    ULONG At = BpRd(CC_BASE + CC_EROMPTR), Start = At, Type = 0;

    W.CoreCount = 0;
    while (Type != DMP_DESC_EOT && At - Start < 0x1000) {
        ULONG V = EromNext(&At, &Type), Base, Wrap, Nmw, Nsw;
        USHORT Id;
        UCHAR Rev;

        if (!(V & DMP_DESC_VALID) || Type == DMP_DESC_EMPTY || Type != DMP_DESC_COMPONENT) {
            continue;
        }
        Id = (USHORT)DMP_COMP_PARTNUM(V);
        V = EromNext(&At, &Type);
        if ((V & DMP_DESC_TYPE_MSK) != DMP_DESC_COMPONENT) {
            Failed(1, V, At);                       /* the ROM's second component word is not one */
            return FALSE;
        }
        Nmw = DMP_COMP_NUM_MWRAP(V);
        Nsw = DMP_COMP_NUM_SWRAP(V);
        Rev = (UCHAR)DMP_COMP_REVISION(V);
        if (Nmw + Nsw == 0 && Id != CORE_PMU && Id != CORE_GCI) {
            continue;
        }
        if (!EromRegAddr(&At, &Base, &Wrap)) {
            continue;
        }
        if (W.CoreCount < CORES_MOST) {
            W.Cores[W.CoreCount].Id = Id;
            W.Cores[W.CoreCount].Rev = Rev;
            W.Cores[W.CoreCount].Base = Base;
            W.Cores[W.CoreCount].Wrap = Wrap;
            W.CoreCount++;
        }
    }
    TRACE("W6ER", Start, W.CoreCount);
    return W.CoreCount > 0;
}

/* (aiutils' core reset: Google's driver resets the ARM this way) */
static void CoreReset(const CORE *C, ULONG Bits, ULONG ResetBits)
{
    ULONG i, j;

    for (i = 0; i < 300 && BpRd(C->Wrap + AI_RESETSTATUS) != 0; i++) {
        StallUs(1);
    }
    BpWr(C->Wrap + AI_RESETCTRL, AIRC_RESET);
    StallUs(10);
    for (i = 0; i < 300 && BpRd(C->Wrap + AI_RESETSTATUS) != 0; i++) {
        StallUs(1);
    }
    BpWr(C->Wrap + AI_IOCTRL, Bits | ResetBits | SICF_FGC | SICF_CLOCK_EN);
    (void)BpRd(C->Wrap + AI_IOCTRL);
    for (i = 0; i < 300 && BpRd(C->Wrap + AI_RESETSTATUS) != 0; i++) {
        StallUs(1);
    }
    for (i = 0; i < 10 && BpRd(C->Wrap + AI_RESETCTRL) != 0; i++) {
        BpWr(C->Wrap + AI_RESETCTRL, 0);
        for (j = 0; j < 300 && BpRd(C->Wrap + AI_RESETSTATUS) != 0; j++) {
            StallUs(1);
        }
    }
    BpWr(C->Wrap + AI_IOCTRL, Bits | SICF_CLOCK_EN);
    (void)BpRd(C->Wrap + AI_IOCTRL);
}

static void CoreSay(const CORE *C, const char *Tag)
{
    TRACE(Tag, ((ULONG64)BpRd(C->Wrap + AI_IOCTRL) << 32) | BpRd(C->Wrap + AI_IOSTATUS),
          ((ULONG64)BpRd(C->Wrap + AI_RESETCTRL) << 32) | BpRd(C->Wrap + AI_RESETSTATUS));
}

/* the CR4's memory: the sum of its banks */
static ULONG Cr4RamSize(const CORE *Arm)
{
    ULONG Cap = BpRd(Arm->Base + CR4_CAP), Nab = Cap & 0xf, Nbb = (Cap >> 4) & 0xf, Size = 0, i;

    for (i = 0; i < Nab + Nbb; i++) {
        ULONG Info;

        BpWr(Arm->Base + CR4_BANKIDX, i);
        Info = BpRd(Arm->Base + CR4_BANKINFO);
        Size += ((Info & 0x7f) + 1) * ((Info & 0x200) ? 1024 : 8192);
    }
    return Size;
}

/* ---- the files ---- */

static NTSTATUS ReadWholeFile(PCWSTR Path, UCHAR **Data, ULONG *Size)
{
    UNICODE_STRING Name;
    OBJECT_ATTRIBUTES Oa;
    IO_STATUS_BLOCK Io;
    FILE_STANDARD_INFORMATION Info;
    LARGE_INTEGER Offset;
    HANDLE File;
    NTSTATUS Status;
    UCHAR *Buffer;

    *Data = NULL;
    *Size = 0;
    RtlInitUnicodeString(&Name, Path);
    InitializeObjectAttributes(&Oa, &Name, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    Status = ZwCreateFile(&File, GENERIC_READ | SYNCHRONIZE, &Oa, &Io, NULL, FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ,
                          FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Status = ZwQueryInformationFile(File, &Io, &Info, sizeof(Info), FileStandardInformation);
    if (NT_SUCCESS(Status) && (Info.EndOfFile.QuadPart < 64 || Info.EndOfFile.QuadPart > FILE_MOST)) {
        Status = STATUS_FILE_INVALID;
    }
    if (NT_SUCCESS(Status)) {
        Buffer = (UCHAR *)ExAllocatePool2 (POOL_FLAG_PAGED, (SIZE_T)Info.EndOfFile.QuadPart + 8, POOL_TAG);
        if (Buffer == NULL) {
            Status = STATUS_INSUFFICIENT_RESOURCES;
        } else {
            Offset.QuadPart = 0;
            Status = ZwReadFile(File, NULL, NULL, NULL, &Io, Buffer, (ULONG)Info.EndOfFile.QuadPart, &Offset, NULL);
            if (NT_SUCCESS(Status) && Io.Information != (ULONG_PTR)Info.EndOfFile.QuadPart) {
                Status = STATUS_END_OF_FILE;
            }
            if (NT_SUCCESS(Status)) {
                *Data = Buffer;
                *Size = (ULONG)Info.EndOfFile.QuadPart;
            } else {
                ExFreePoolWithTag(Buffer, POOL_TAG);
            }
        }
    }
    ZwClose(File);
    return Status;
}

/*
 * The board's calibration as the firmware wants it (as Google's driver makes it): '\r' dropped, '#' to the end of the
 * line dropped, empty lines dropped, each line ended by a NUL; padded to a word with NULs, then one more NUL (the
 * list's end), the whole rounded up to a word. Done in place in a zeroed buffer of Length + 8; returns the length.
 */
static ULONG NvramVars(const UCHAR *Text, ULONG Length, UCHAR *Out)
{
    ULONG i, N = 0, Column = 0;
    BOOLEAN Comment = FALSE;

    for (i = 0; i < Length; i++) {
        UCHAR C = Text[i];

        if (C == '\r') {
            continue;
        }
        if (Comment && C != '\n') {
            continue;
        }
        Comment = FALSE;
        if (C == '#') {
            Comment = TRUE;
            continue;
        }
        if (C == '\n') {
            if (Column == 0) {
                continue;
            }
            Out[N++] = 0;
            Column = 0;
            continue;
        }
        Out[N++] = C;
        Column++;
    }
    if (Column != 0) {
        Out[N++] = 0;                               /* a last line with no newline */
    }
    N = (N + 3) & ~3u;
    N += 1;                                         /* the list's end */
    N = (N + 3) & ~3u;
    return N;
}

/* ---- the sequence ---- */

static void PcieSteps(void)
{
    ULONG Locks, Pmu;

    if (!Announce(1)) {
        return;
    }
    W.PinHsi2 = MapIo(PIN_HSI2, 0x1000);
    W.PinFar = MapIo(PIN_FAR_ALIVE, 0x1000);
    if (W.PinHsi2 == NULL || W.PinFar == NULL) {
        Failed(1, 0, 0);
        return;
    }
    TRACE("W1PM", PmuRead(PMU_PCIE1_PHY), PmuRead(PMU_PCIE2_PHY));  /* bit 0: 1 = isolation off */
    PinsSay("W1PN");                                /* gph3 CON | DAT, gpa5 CON | DAT */

    if (!Announce(2)) {
        return;
    }
    PinSet(W.PinHsi2, GPH3_PERST, 1, -1, 0);
    PinSet(W.PinHsi2, GPH3_CLKREQ, 2, 3, -1);
    PinSet(W.PinHsi2, GPH3_WL_DEV_WAKE, 0, 1, -1);
    PinSet(W.PinFar, GPA5_WL_HOST_WAKE, 0, 1, -1);  /* an input for now (Android: its interrupt) */
    PinSet(W.PinHsi2, GPH3_WL_REG_ON, 1, 0, 1);
    SleepMs(200);
    PinsSay("W2PN");

    if (!Announce(3)) {
        return;
    }
    W.Elbi = MapIo(PCIE1_ELBI, 0x2000);
    W.Soc = MapIo(PCIE1_SOC, 0x1000);
    W.Udbg = MapIo(PCIE1_UDBG, 0x1000);
    W.Phy = MapIo(PCIE1_PHY, 0x3000);
    W.Pcs = MapIo(PCIE1_PCS, 0x1000);
    W.Dbi = MapIo(PCIE1_DBI, 0x1000);
    W.Atu = MapIo(PCIE1_ATU, 0x1000);
    W.Phy2 = MapIo(PCIE2_PHY, 0x2000);
    W.Udbg2 = MapIo(PCIE2_UDBG, 0x1000);
    if (W.Elbi == NULL || W.Soc == NULL || W.Udbg == NULL || W.Phy == NULL || W.Pcs == NULL || W.Dbi == NULL ||
        W.Atu == NULL || W.Phy2 == NULL || W.Udbg2 == NULL) {
        Failed(1, 0, 0);
        return;
    }
    PmuUpdate(PMU_PCIE1_PHY, 1, 1);
    /*
     * The DBI is NOT read here: the controller's core clock comes from the PHY, which is powered down or in the
     * bootloader's state now (AkIOS: a DBI read before the PHY locks was the likely source of an SError one boot in
     * twenty). The first DBI access is after the PHY's configuration (SetupRc).
     */
    Pmu = PmuRead(PMU_PCIE1_PHY);
    TRACE("W3IS", Pmu, ((ULONG64)(Rd(W.Elbi, ELBI_LINKUP) & 0x3f) << 32) | (Rd(W.Elbi, ELBI_SOFT_RESET) << 8) |
          (Rd(W.Elbi, ELBI_PM_DSTATE) & 3));
    PhyPowerDownAt(W.Phy, W.Udbg);
    /* HSI2's other PHY off, isolated again (Android's probe of channel 1 does this) */
    PmuUpdate(PMU_PCIE2_PHY, 1, 1);
    PhyPowerDownAt(W.Phy2, W.Udbg2);
    PmuUpdate(PMU_PCIE2_PHY, 1, 0);
    Wr(W.Soc, 0x0, 0x15);
    PhyPowerUp();
    Locks = PhyConfig();
    gDiag[2] = Locks | ((ULONG64)Pmu << 32);
    TRACE("W3PL", Locks, 0);                        /* bit 0 PLL, 1 CDR, 2 offset calibration, 3 external PLL */
    if (!(Locks & 1)) {
        Failed(2, Locks, 0);                        /* the PHY's PLL did not lock */
        return;
    }

    if (!Announce(4)) {
        return;
    }
    if (!EstablishLink()) {
        Failed(1, Rd(W.Elbi, ELBI_LINKUP) & 0x3f, 0);       /* no link after ten tries */
        return;
    }

    if (!Announce(5)) {
        return;
    }
    W.Cfg = MapIo(PCIE1_CFG, PCIE1_CFG_SIZE);
    if (W.Cfg == NULL) {
        Failed(4, 0, 0);
        return;
    }
    if (!ChipFound()) {
        return;
    }
    W.Step = 105;                                   /* (for ChipSteps: the BCM4383 answers) */
}

static void ChipSteps(void)
{
    CORE *Arm, *Pcie;
    UCHAR *Fw = NULL, *Nv = NULL, *Vars = NULL;
    ULONG FwSize = 0, NvSize = 0, VarsLen, Token, Top, Shared, R, i, Bad, Vector, Before, V;
    ULONG64 T0;
    NTSTATUS Status;
    UCHAR Rnd[RNG_BYTES];

    if (!Announce(6)) {
        return;
    }
    TRACE("W6PC", BpRd(CC_BASE + CC_CHIPID), ((ULONG64)PcieRd(PCIE_POWER_CONTROL) << 32) | PcieRd(PCIE_CPL_TO_CTRL));
    if (!EromScan()) {
        Failed(2, 0, 0);
        return;
    }
    Arm = CoreFind(CORE_ARM_CR4);
    Pcie = CoreFind(CORE_PCIE2);
    if (Arm == NULL || Pcie == NULL) {
        Failed(3, Arm != NULL, Pcie != NULL);       /* no ARM CR4 or PCIe2 core */
        return;
    }
    gDiag[5] |= (ULONG64)Pcie->Rev << 32;
    TRACE("W6AR", ((ULONG64)Arm->Rev << 32) | Arm->Base, Arm->Wrap);
    TRACE("W6PE", ((ULONG64)Pcie->Rev << 32) | Pcie->Base, Pcie->Wrap);     /* Android: revision 77 */

    /* (the ARM's registers only after its domain is powered and the completion timeout is on) */
    if (!Announce(7)) {
        return;
    }
    Wr(W.Cfg, BCM_CFG_INT_MASK, BCM_CFG_INT_MASK_CTO | BCM_CFG_INT_MASK_SERR);
    PcieWr(PCIE_CPL_TO_CTRL, CTO_CTRL_ANDROID);
    R = PcieRd(PCIE_POWER_CONTROL);
    if ((R & (SRPWR_ARM_DOMAIN << SRPWR_REQ_SHIFT)) == 0) {
        PcieWr(PCIE_POWER_CONTROL, R | (SRPWR_ARM_DOMAIN << SRPWR_REQ_SHIFT));
    }
    for (i = 0; i < 1000 && !(PcieRd(PCIE_POWER_CONTROL) & (SRPWR_ARM_DOMAIN << SRPWR_STATUS_SHIFT)); i++) {
        StallUs(10);
    }
    TRACE("W7PW", ((ULONG64)R << 32) | PcieRd(PCIE_POWER_CONTROL), ((ULONG64)i << 32) | PcieRd(PCIE_CPL_TO_CTRL));
    if (i == 1000) {
        Failed(1, PcieRd(PCIE_POWER_CONTROL), 0);   /* the ARM's domain did not come on */
        return;
    }
    BpWr(CC_BASE + CC_BL_SCRATCH_TO_BL, 0);
    BpWr(CC_BASE + CC_BL_SCRATCH_FROM_BL, 0);
    PcieWr(PCIE_CONFIG_IND_ADDR, 0x4e0);            /* (Google's attach writes this word of the core's config back) */
    PcieWr(PCIE_CONFIG_IND_DATA, PcieRd(PCIE_CONFIG_IND_DATA));

    if (W.Bar2 == NULL) {
        W.Bar2 = MapIo(EP_BAR2, BAR2_SIZE);
    }
    if (W.Bar2 == NULL) {
        Failed(2, 0, 0);
        return;
    }
    Wr(W.Cfg, BCM_CFG_BAR1_WIN, 0);
    W.Bar2Win = 0;
    CoreSay(Arm, "W7A0");                           /* as found: ioctrl | iostatus, resetctrl | resetstatus */
    CoreReset(Arm, SICF_CPUHALT, SICF_CPUHALT);
    CoreSay(Arm, "W7A1");                           /* halted */
    W.RamBase = RAM_BASE_4383;
    W.RamSize = Cr4RamSize(Arm);
    gDiag[6] = W.RamSize | ((ULONG64)W.RamBase << 32);
    if (W.RamSize == 0 || W.RamSize > 0x800000) {
        Failed(3, W.RamSize, 0);
        return;
    }
    Top = W.RamBase + W.RamSize - 4;
    MemWr(Top, 0);
    TRACE("W7RM", ((ULONG64)W.RamBase << 32) | W.RamSize,   /* Android: 2228224 bytes at 0x6e0000 */
          ((ULONG64)MemRd(Top) << 32) | MemRd(0));

    if (!Announce(8)) {
        return;
    }
    Status = ReadWholeFile(FW_PATH, &Fw, &FwSize);
    if (NT_SUCCESS(Status)) {
        Status = ReadWholeFile(NVRAM_PATH, &Nv, &NvSize);
    }
    TRACE("W8FL", ((ULONG64)(ULONG)Status << 32) | FwSize, NvSize);
    if (!NT_SUCCESS(Status)) {
        Failed(1, (ULONG)Status, 0);                /* the firmware or the calibration is not in the image */
        goto Done;
    }
    if (FwSize + NvSize + 0x10000 > W.RamSize) {
        Failed(2, FwSize, NvSize);
        goto Done;
    }
    T0 = NowUs();
    MemWrite(W.RamBase, Fw, FwSize);
    Bad = MemCompare(W.RamBase, Fw, FwSize);
    TRACE("W8FW", Bad, NowUs() - T0);               /* words that differ, microseconds for both passes */
    if (Bad) {
        Failed(3, Bad, 0);
        goto Done;
    }
    Vars = (UCHAR *)ExAllocatePool2 (POOL_FLAG_PAGED, NvSize + 8, POOL_TAG);
    if (Vars == NULL) {
        Failed(4, 0, 0);
        goto Done;
    }
    RtlZeroMemory(Vars, NvSize + 8);
    VarsLen = NvramVars(Nv, NvSize, Vars);
    if (VarsLen == 0 || VarsLen > 0x10000) {
        Failed(5, VarsLen, 0);
        goto Done;
    }
    {
        ULONG VarAddr = Top - VarsLen, Words = VarsLen / 4, RndAddr;

        MemWrite(VarAddr, Vars, VarsLen);
        Bad = MemCompare(VarAddr, Vars, VarsLen);
        Token = (~Words << 16) | (Words & 0xffff);
        MemWr(Top, Token);
        TRACE("W8NV", ((ULONG64)VarsLen << 32) | Token,     /* Android: 11716 bytes, token 0xf48e0b71 */
              ((ULONG64)Bad << 32) | MemRd(Top));
        if (Bad) {
            Failed(6, Bad, 0);
            goto Done;
        }
        /* 128 random bytes below it, a reversed TLV: the firmware's heap randomisation */
        Status = BCryptGenRandom(NULL, Rnd, sizeof(Rnd), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
        if (!NT_SUCCESS(Status)) {
            Failed(7, (ULONG)Status, 0);
            goto Done;
        }
        RndAddr = VarAddr - 8 - RNG_BYTES;
        MemWrite(RndAddr, Rnd, RNG_BYTES);
        MemWr(RndAddr + RNG_BYTES, RNG_BYTES);
        MemWr(RndAddr + RNG_BYTES + 4, RNG_TLV_TYPE);
        RtlSecureZeroMemory(Rnd, sizeof(Rnd));
    }
    Vector = WordOf(Fw, FwSize, 0);
    Before = MemRd(0);
    if (Before == 0xffffffffu) {
        Failed(8, Before, 0);                       /* the reset vector is locked */
        goto Done;
    }
    MemWr(0, Vector);
    TRACE("W8RV", ((ULONG64)Vector << 32) | Before, MemRd(0));

    if (!Announce(9)) {
        goto Done;
    }
    T0 = NowUs();
    V = Token;
    CoreReset(Arm, 0, 0);
    while (NowUs() - T0 < 5000000 && !W.Stop) {
        V = MemRd(Top);
        if (V != Token) {
            break;
        }
        SleepMs(10);
    }
    CoreSay(Arm, "W9A2");                           /* running */
    TRACE("W9TP", V, (NowUs() - T0) / 1000);        /* the top word, after so many ms (Android: 0x8d7a98, ~770) */
    if (V == Token) {
        Failed(1, V, 0);                            /* the firmware did not come up */
        goto Done;
    }
    if (V < W.RamBase || V >= W.RamBase + W.RamSize) {
        Failed(2, V, 0);                            /* not an address in the chip's memory */
        goto Done;
    }
    Shared = V;
    W.Shared = Shared;
    V = MemRd(Shared + SHARED_FLAGS);
    gDiag[7] = Shared | ((ULONG64)V << 32);
    TRACE("W9SH", ((ULONG64)Shared << 32) | V,      /* flags: protocol version 7:0, DMA indices bit 16 */
          ((ULONG64)MemRd(Shared + SHARED_H2D_MB_ADDR) << 32) | MemRd(Shared + SHARED_D2H_MB_ADDR));
    TRACE("W9OK", MemRd(Shared + SHARED_RING_INFO_ADDR), 0);        /* the BCM4383's firmware runs */
    W.Step = 109;

Done:
    if (Fw != NULL) {
        ExFreePoolWithTag(Fw, POOL_TAG);
    }
    if (Nv != NULL) {
        ExFreePoolWithTag(Nv, POOL_TAG);
    }
    if (Vars != NULL) {
        ExFreePoolWithTag(Vars, POOL_TAG);
    }
}

static KSTART_ROUTINE WifiThread;
static void WifiThread(PVOID Context)
{
    UNREFERENCED_PARAMETER(Context);
    PcieSteps();
    if (W.Step == 105) {
        W.Step = 5;
        ChipSteps();
    }
    TRACE("WEND", gDiag[1], W.Shared);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* ---- the device ---- */

NTSTATUS WifiPrepareHardware(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated)
{
    OBJECT_ATTRIBUTES Oa;
    HANDLE Thread;
    NTSTATUS Status;

    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(Raw);
    UNREFERENCED_PARAMETER(Translated);
    TRACE("WPRP", W.Steps, 0);
    if (W.Steps == 0) {
        return STATUS_SUCCESS;                      /* nothing is touched */
    }
    W.Stop = 0;
    W.Bar0Win = W.Bar2Win = ~0u;
    InitializeObjectAttributes(&Oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    Status = PsCreateSystemThread(&Thread, THREAD_ALL_ACCESS, &Oa, NULL, NULL, WifiThread, NULL);
    if (NT_SUCCESS(Status)) {
        Status = ObReferenceObjectByHandle(Thread, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, &W.Thread, NULL);
        ZwClose(Thread);
    }
    return STATUS_SUCCESS;                          /* (a thread that could not start: the device does nothing) */
}

NTSTATUS WifiReleaseHardware(WDFDEVICE Device, WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(Translated);
    W.Stop = 1;
    if (W.Thread != NULL) {
        KeWaitForSingleObject(W.Thread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(W.Thread);
        W.Thread = NULL;
    }
    /* the chip stays powered and the link up; only the mappings go */
    UnmapIo(&W.Bar2, BAR2_SIZE);
    UnmapIo(&W.Bar0, BAR0_SIZE);
    UnmapIo(&W.Cfg, PCIE1_CFG_SIZE);
    UnmapIo(&W.Udbg2, 0x1000);
    UnmapIo(&W.Phy2, 0x2000);
    UnmapIo(&W.Atu, 0x1000);
    UnmapIo(&W.Dbi, 0x1000);
    UnmapIo(&W.Pcs, 0x1000);
    UnmapIo(&W.Phy, 0x3000);
    UnmapIo(&W.Udbg, 0x1000);
    UnmapIo(&W.Soc, 0x1000);
    UnmapIo(&W.Elbi, 0x2000);
    UnmapIo(&W.PinFar, 0x1000);
    UnmapIo(&W.PinHsi2, 0x1000);
    return STATUS_SUCCESS;
}

NTSTATUS WifiDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT Init)
{
    WDF_PNPPOWER_EVENT_CALLBACKS Pnp;
    WDFDEVICE Device;
    NTSTATUS Status;

    UNREFERENCED_PARAMETER(Driver);
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&Pnp);
    Pnp.EvtDevicePrepareHardware = WifiPrepareHardware;
    Pnp.EvtDeviceReleaseHardware = WifiReleaseHardware;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &Pnp);
    Status = WdfDeviceCreate(&Init, WDF_NO_OBJECT_ATTRIBUTES, &Device);
    TRACE("WADD", Status, 0);
    return Status;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG Config;
    WDFDRIVER Driver;
    WDFKEY Key;
    ULONG Value = 0;
    NTSTATUS Status;
    DECLARE_CONST_UNICODE_STRING(TraceName, L"MonitorTrace");
    DECLARE_CONST_UNICODE_STRING(StepsName, L"Steps");

    WDF_DRIVER_CONFIG_INIT(&Config, WifiDeviceAdd);
    Status = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &Config, &Driver);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(Driver, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &Key))) {
        if (NT_SUCCESS(WdfRegistryQueryULong(Key, &TraceName, &Value))) {
            gTrace = Value == 1;
        }
        Value = 0;
        if (NT_SUCCESS(WdfRegistryQueryULong(Key, &StepsName, &Value))) {
            W.Steps = Value > STEPS_MOST ? STEPS_MOST : Value;
        }
        WdfRegistryClose(Key);
    }
    TRACE("WDRV", W.Steps, 0);
    return STATUS_SUCCESS;
}

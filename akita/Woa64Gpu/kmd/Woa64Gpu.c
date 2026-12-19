/*
 * Woa64Gpu: the Pixel 8a's (akita) GPU, zuma's Mali-G715 (arch 11.8, r1p2, 7 shader cores, command-stream front end),
 * looked at from Windows for the first time. Stage 1 of the GPU bring-up: a probe, not a display or render driver.
 * Nothing in Windows uses the GPU through it.
 *
 * A port of the first steps of AkIOS' hakios.akita_mali.c (mali_run, its steps 1 to 3, and its probe_page), which
 * work on this phone. Each step says what it is about to touch before it does and what it found after; a step that
 * does not find what it needs ends the sequence. Parameters\Steps (the INF sets 1) is the last step taken:
 *
 *   1  reads   the power domains' status in the PMU (0x15461a84 G3D, 0x15461c84 embedded G3D; bit 0 = on). Only when
 *              both are on: the GPU's identity (GPU_ID, CSF_ID, the feature and present registers), its state (ready,
 *              status, faults, the job and MMU blocks' raw interrupt status, the MCU's and address space 0's status)
 *              and its clock (the cycle counter over a millisecond). Reads only.
 *   2  writes  a soft reset of the GPU, waited for; coherency "none"; the L2's slice hash (zuma's values, without
 *              which four pages in five are a bus fault for the GPU) and its enable bit in L2_CONFIG
 *   3  writes  the L2 cache's power on, waited for
 *   4  writes  can the GPU read our memory? A zeroed page of ours is made address space 0's level-0 table and the MCU
 *              started with no firmware: a readable table ends in a translation fault at level 0 (0xc0), one the bus
 *              refuses (the S2MPU in front of the GPU's memory accesses) in a GPU bus fault (0x80) at its address. One
 *              page below 4 GiB and one above. This is the GPU's own MMU and job/MCU front end answering.
 *   5  reads   (no GPU register) the CSF firmware, /vendor/firmware/mali_csffw-r54p2.bin, out of Android's vendor
 *              partition on the phone, as a file (Woa64AndroidVol + Woa64Ext4, read only). Never part of an image.
 *   6  writes  the GPU up again (reset, L2); the firmware's interface sections into memory of ours and the GPU's page
 *              tables for them; address space 0 at those tables
 *   7  writes  the MCU started (auto); the firmware fills in its global interface (GLB_VERSION) at 0x04000000
 *   8  writes  the global interface: a ping, the shader cores allowed, the progress and power-off timers
 *   9  writes  a command stream group (slot 0) with one queue (stream 0): its ring, user pages and suspend buffer
 *              mapped for the GPU, address space 1 at the same tables, the queue and the group started
 *  10  runs    the first job: command-stream instructions storing two words into a page of ours, checked
 *  11  runs    the first compute job: a four-instruction shader (assembled with Mesa's Valhall assembler) on the
 *              shader cores storing a word, then a marker stored by the command stream after a wait, both checked
 * Steps 5 to 11 are hakios.akita_mali.c's steps 4 to 9 (load_firmware, the MCU's start, global_setup, group_start,
 * first_job, compute_job). The group's address space (1) has tables of its own with only its ring, code, descriptors,
 * target and data buffer; the queue's user pages and the suspend buffer are the MCU's (address space 0), as in AkIOS'
 * kept mode.
 *
 * Parameters\Keep = 1: after step 11 the GPU stays on (the MCU running, group 0 started; the firmware turns the shader
 * cores off when idle) and \\.\Woa64Gpu takes jobs (w64gpu.h: a caller's shader on a data buffer; SYSTEM and
 * administrators only). It is stopped when the device leaves D0 (shutdown, removal). A job that does not finish in its
 * time leaves the GPU taking no more. Parameters\SelfTest = 1: then the driver's own thread opens \\.\Woa64Gpu and
 * runs the step-11 shader through it twelve times over three grids (traces GIO*). Kernel-mode drivers get a table of
 * direct calls instead (w64csf.h, IOCTL_W64GPU_KERNEL_INTERFACE; traces GKIF the table given, GKSB their first eight
 * submissions: status << 32 | the job's, microseconds << 32 | fault word): address spaces of their own with buffer
 * objects mapped in the kernel, run on the same kept group as every other client's jobs.
 * From step 2 on the GPU is stopped and reset again at the end: nothing outlives the run (the MCU off, the GPU reset,
 * then its memory given back).
 *
 * Power: AkIOS does not switch the GPU's power domains or clocks on. Google's bootloader leaves both domains on and
 * the clocks running, and its driver only checks the PMU's status before the first read (a read of the GPU with its
 * domain off does not return). This driver does the same, and does not go on if GPU_ID is not a Mali of
 * architecture 11. It does not use ACPM: Woa64Thermal's DVFS governor owns ACPM's channel 0 (the GPU's clocks are its
 * domains 8 and 7) and the two drivers share no lock for that channel; the clock is read from the cycle counter.
 *
 * Never touched: the S2MPU at 0x1ee70000 (the secure world's: reads of most of it end in an SError), the display's
 * SysMMU at 0x19840000 (a read restarts the phone), and any GPU register AkIOS does not read itself.
 *
 * Traces (Parameters\MonitorTrace = 1, to the EL2 monitor, at most 64): GDRV steps; GADD; GPMU about to read the
 * PMU, GPWR its two status words; GOFF a domain off (the end); GMAP about to read the GPU; GID0 GPU_ID, CSF_ID <<
 * 32 | L2_FEATURES; GID1 CORE_FEATURES << 32 | MMU_FEATURES, AS_PRESENT << 32 | COHERENCY_FEATURES; GPRS shaders <<
 * 32 | tiler present, L2 present << 32 | L2_CONFIG; GRDY the same three ready, COHERENCY_ENABLE; GSTA GPU_STATUS <<
 * 32 | GPU_IRQ_RAWSTAT, GPU_FAULTSTATUS << 32 | MCU_STATUS; GIRQ MMU << 32 | JOB raw interrupt status, AS0's status <<
 * 32 | fault status; GCLK the clock in kHz, microseconds measured over; GNOT not the GPU expected (the end); GRST /
 * GRSD the reset; GL2O / GL2R the L2; GPRB a probed page's address, result (1 read, 0 refused, 2 neither, negative: a
 * step of the probe did not complete) << 32 | AS0's fault status, GPRF the GPU's fault status and address after it;
 * GSTP stopped; GEND the last step done, 0 or the line that gave up. Steps 5 to 10: see Stage2a and Stage2b.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <ntifs.h>
#include <wdf.h>
#include "w64csf.h"

/* the PMU (the power domains' status, read only): hakios.akita_mali.c PMU_G3D_STATUS, PMU_EMBEDDED_G3D_STATUS */
#define PMU_PAGE_PHYS           0x15461000ULL
#define PMU_G3D_STATUS          0xa84
#define PMU_EMBEDDED_G3D_STATUS 0xc84

/* the GPU's registers (0x1f000000; control, job and MMU blocks are all below 0x10000) */
#define GPU_PHYS                0x1f000000ULL
#define GPU_SIZE                0x10000
#define GPU_ID                  0x000
#define L2_FEATURES             0x004
#define CORE_FEATURES           0x008
#define MMU_FEATURES            0x014
#define AS_PRESENT              0x018
#define CSF_ID                  0x01c
#define GPU_IRQ_RAWSTAT         0x020
#define GPU_IRQ_CLEAR           0x024
#define GPU_IRQ_MASK            0x028
#define GPU_COMMAND             0x030
#define GPU_STATUS              0x034
#define GPU_FAULTSTATUS         0x03c
#define GPU_FAULTADDRESS        0x040           /* 64 bits */
#define L2_CONFIG               0x048
#define CYCLE_COUNT             0x090
#define SHADER_PRESENT          0x100
#define TILER_PRESENT           0x110
#define L2_PRESENT              0x120
#define SHADER_READY            0x140
#define TILER_READY             0x150
#define L2_READY                0x160
#define L2_PWRON                0x1a0
#define L2_PWRTRANS             0x220
#define ASN_HASH(n)             (0x2c0 + 4 * (n))
#define COHERENCY_FEATURES      0x300
#define COHERENCY_ENABLE        0x304
#define MCU_CONTROL             0x700
#define MCU_STATUS              0x704
#define JOB_IRQ_RAWSTAT         0x1000
#define MMU_IRQ_RAWSTAT         0x2000
#define MMU_IRQ_CLEAR           0x2004
#define AS0                     0x2400          /* address space 0: the MCU's */
#define AS_TRANSTAB             0x00            /* 64 bits */
#define AS_MEMATTR              0x08            /* 64 bits */
#define AS_COMMAND              0x18
#define AS_FAULTSTATUS          0x1c
#define AS_FAULTADDRESS         0x20            /* 64 bits */
#define AS_STATUS               0x28
#define AS_TRANSCFG             0x30            /* 64 bits */
#define AS_LOCKADDR             0x10            /* 64 bits: a region's base | log2(its size) - 1 */
#define AS_CMD_LOCK             2
#define AS_CMD_UNLOCK           3

#define GPU_ID_EXPECTED         0xb8a21020u     /* arch 11.8, product 2, r1p2: this phone's */
#define L2_HASH_ENABLE          (1u << 24)
#define CMD_SOFT_RESET          0x101
#define IRQ_RESET_COMPLETED     (1u << 8)
#define COHERENCY_NONE          31
#define AS_CMD_UPDATE           1
#define AS_STATUS_ACTIVE        1u
#define MCU_REQ_DISABLE         0
#define MCU_REQ_AUTO            2
#define MEMATTR_TABLE           0x00084c8d888d8f88ULL
#define TRANSCFG_VALUE          (6ULL | 2ULL << 24 | 1ULL << 30)
#define WAIT_US                 100000

static const ULONG gL2Hash[3] = { 0x36db6d, 0x5b6db6, 0x0 };

/*
 * Bring-up tracing: with Parameters\MonitorTrace = 1 steps are reported to the EL2 monitor (HVC #0x415A). Never set
 * it without that monitor: HVC is undefined at EL1 when nothing runs at EL2. gTraceLeft caps this driver's share of
 * the monitor's per-boot trace budget (200 for all drivers).
 */
extern void Woa64GpuHvcTrace(ULONG Tag, ULONG64 A, ULONG64 B);
extern void Woa64GpuCacheClean(PVOID Va, SIZE_T Bytes);    /* Woa64GpuHvc.asm: DC CIVAC over the range, DSB */
static BOOLEAN gTrace;
static LONG gTraceLeft = 128;
static BOOLEAN gKeep, gSelfTest;
static BOOLEAN gAgain;              /* GpuRun is a restart's (the lock held, no self-test) */
static BOOLEAN gTestHang;           /* (self-test) the next job's stream waits for ever */
static ULONG gSteps = 1;
#define TAG4(s) ((ULONG)(s)[0] | ((ULONG)(s)[1] << 8) | ((ULONG)(s)[2] << 16) | ((ULONG)(s)[3] << 24))
#define TRACE(t, a, b) do { if (gTrace && InterlockedDecrement(&gTraceLeft) >= 0) \
                                Woa64GpuHvcTrace(TAG4(t), (ULONG64)(a), (ULONG64)(b)); } while (0)
#define PACK(hi, lo) (((ULONG64)(ULONG)(hi) << 32) | (ULONG)(lo))

/*
 * Diagnostics block, always kept: the monitor finds it in the loaded image by its magic "W64DIAG1" and prints it at its
 * planned reset. Words: the last step done, the PMU's G3D << 32 | embedded G3D status, GPU_ID, CSF_ID << 32 | the
 * clock in kHz, the line that gave up (0: none), the probes' results (low page | high page << 8; 0xff: not run) | the firmware's size in 4 KiB pages << 16 |
 * GLB_VERSION << 32,
 * shaders << 32 | L2 present.
 */
static volatile ULONG64 gDiag[8] = { 0x3147414944343657ULL, 0, 0, 0, 0, 0, 0xffff, 0 };

typedef struct _DEVICE_CONTEXT {
    volatile UCHAR *Pmu, *Gpu;
    BOOLEAN         Ran;
    KEVENT          RunDone;        /* set when GpuRun's thread has finished (or never started) */
    BOOLEAN         Kept;           /* the GPU left on after the run (Parameters\Keep): jobs through \\.\Woa64Gpu */
    BOOLEAN         Broken;         /* a job did not finish and the restart after it failed: no more are given */
    ULONG           Jobs, Restarts, UserJobs;
    WDFINTERRUPT    Irq;            /* the JOB interrupt, if the ACPI device has it */
    BOOLEAN         IrqOn;          /* ... connected: a job's wait sleeps on JobEvent, not polling */
    KEVENT          JobEvent;
    volatile LONG   Irqs;
    ULONG           Woken, Polled;  /* a job's waits ended by the interrupt / by their millisecond */
    KMUTEX          Lock;           /* the kept GPU: jobs, and its stop (a mutex that leaves special kernel APCs on:
                                     * a restart reads the firmware file under it) */
} DEVICE_CONTEXT, *PDEVICE_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEVICE_CONTEXT, GetContext)

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD GpuDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE GpuPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE GpuReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY GpuD0Entry;
EVT_WDF_DEVICE_D0_EXIT GpuD0Exit;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL GpuIoctl;

static ULONG Rd(PDEVICE_CONTEXT Ctx, ULONG Off)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(Ctx->Gpu + Off));
}

static VOID Wr(PDEVICE_CONTEXT Ctx, ULONG Off, ULONG V)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->Gpu + Off), V);
    __dsb(_ARM64_BARRIER_SY);
}

static ULONG64 Rd64(PDEVICE_CONTEXT Ctx, ULONG Off)
{
    return (ULONG64)Rd(Ctx, Off) | ((ULONG64)Rd(Ctx, Off + 4) << 32);
}

static VOID Wr64(PDEVICE_CONTEXT Ctx, ULONG Off, ULONG64 V)
{
    Wr(Ctx, Off, (ULONG)V);
    Wr(Ctx, Off + 4, (ULONG)(V >> 32));
}

/* waits up to MaxUs for (register & Mask) == Want; TRUE if it came */
static BOOLEAN WaitFor(PDEVICE_CONTEXT Ctx, ULONG Off, ULONG Mask, ULONG Want, ULONG MaxUs)
{
    ULONG T;

    for (T = 0; T < MaxUs; T += 10) {
        if ((Rd(Ctx, Off) & Mask) == Want) {
            return TRUE;
        }
        KeStallExecutionProcessor(10);
    }
    return (Rd(Ctx, Off) & Mask) == Want;
}

/* after a reset, before the L2's power: coherency none, and the L2's slice hash (hakios.akita_mali.c configure) */
static VOID Configure(PDEVICE_CONTEXT Ctx)
{
    ULONG i;

    Wr(Ctx, COHERENCY_ENABLE, COHERENCY_NONE);
    for (i = 0; i < 3; i++) {
        Wr(Ctx, ASN_HASH(i), gL2Hash[i]);
    }
    Wr(Ctx, L2_CONFIG, Rd(Ctx, L2_CONFIG) | L2_HASH_ENABLE);
}

static BOOLEAN SoftReset(PDEVICE_CONTEXT Ctx)
{
    BOOLEAN Done;

    Wr(Ctx, GPU_IRQ_CLEAR, 0xffffffff);
    Wr(Ctx, GPU_COMMAND, CMD_SOFT_RESET);
    Done = WaitFor(Ctx, GPU_IRQ_RAWSTAT, IRQ_RESET_COMPLETED, IRQ_RESET_COMPLETED, WAIT_US);
    Wr(Ctx, GPU_IRQ_CLEAR, 0xffffffff);
    return Done;
}

/* the MCU off if it runs, the GPU reset: as AkIOS leaves it after its steps (stop) */
static VOID Stop(PDEVICE_CONTEXT Ctx)
{
    BOOLEAN McuOff = TRUE, Reset;

    if (Rd(Ctx, MCU_STATUS) != 0) {
        Wr(Ctx, MCU_CONTROL, MCU_REQ_DISABLE);
        McuOff = WaitFor(Ctx, MCU_STATUS, 3, 0, WAIT_US);
    }
    Reset = SoftReset(Ctx);
    TRACE("GSTP", PACK(McuOff, Reset), Rd(Ctx, GPU_STATUS));
}

/*
 * Can the GPU read the page at Phys (zeroed, ours)? hakios.akita_mali.c probe_page: reset, the L2 on, the page as
 * address space 0's level-0 table, the MCU started with no firmware. 1: read (a translation fault at level 0: its
 * entry is invalid), 0: refused (a GPU bus fault at the page), 2: neither; negative: a step did not complete.
 */
static LONG ProbePage(PDEVICE_CONTEXT Ctx, ULONG64 Phys)
{
    LONG Result;
    ULONG T, L2;

    if (Rd(Ctx, MCU_STATUS) != 0) {
        Wr(Ctx, MCU_CONTROL, MCU_REQ_DISABLE);
    }
    if (!SoftReset(Ctx)) {
        return -1;
    }
    Configure(Ctx);
    L2 = (ULONG)Rd64(Ctx, L2_PRESENT);
    Wr64(Ctx, L2_PWRON, L2);
    if (!WaitFor(Ctx, L2_READY, L2, L2, WAIT_US)) {
        return -2;
    }
    Wr64(Ctx, AS0 + AS_TRANSCFG, TRANSCFG_VALUE);
    Wr64(Ctx, AS0 + AS_TRANSTAB, Phys);
    Wr64(Ctx, AS0 + AS_MEMATTR, MEMATTR_TABLE);
    Wr(Ctx, AS0 + AS_COMMAND, AS_CMD_UPDATE);
    if (!WaitFor(Ctx, AS0 + AS_STATUS, AS_STATUS_ACTIVE, 0, WAIT_US)) {
        return -3;
    }
    Wr(Ctx, MMU_IRQ_CLEAR, 0xffffffff);
    Wr(Ctx, MCU_CONTROL, MCU_REQ_AUTO);
    for (T = 0; T < 200 && Rd(Ctx, MMU_IRQ_RAWSTAT) == 0 && !(Rd(Ctx, GPU_IRQ_RAWSTAT) & 1); T++) {
        KeStallExecutionProcessor(10);
    }
    if ((Rd(Ctx, GPU_FAULTSTATUS) & 0xff) == 0x80 && (Rd64(Ctx, GPU_FAULTADDRESS) & ~0xfffULL) == Phys) {
        Result = 0;
    } else if ((Rd(Ctx, AS0 + AS_FAULTSTATUS) & 0xff) == 0xc0) {
        Result = 1;
    } else {
        Result = 2;
    }
    Wr(Ctx, MCU_CONTROL, MCU_REQ_DISABLE);
    return Result;
}

/* one page of ours between Lowest and Highest, mapped uncached (the GPU does not snoop the processors' caches) and
 * zeroed, probed and given back; 0xff: none to be had there */
static UCHAR ProbeIn(PDEVICE_CONTEXT Ctx, ULONG64 Lowest, ULONG64 Highest)
{
    PHYSICAL_ADDRESS Lo, Hi, Boundary;
    volatile ULONG64 *Page;
    LONG Result;
    ULONG64 Phys;
    ULONG i;

    Lo.QuadPart = (LONGLONG)Lowest;
    Hi.QuadPart = (LONGLONG)Highest;
    Boundary.QuadPart = 0;
    Page = (volatile ULONG64 *)MmAllocateContiguousMemorySpecifyCache(PAGE_SIZE, Lo, Hi, Boundary, MmNonCached);
    if (Page == NULL) {
        TRACE("GPRB", Lowest, PACK(0xff, 0));
        return 0xff;
    }
    for (i = 0; i < PAGE_SIZE / sizeof(ULONG64); i++) {
        Page[i] = 0;
    }
    __dsb(_ARM64_BARRIER_SY);
    Phys = (ULONG64)MmGetPhysicalAddress((PVOID)Page).QuadPart;
    Result = ProbePage(Ctx, Phys);
    TRACE("GPRB", Phys, PACK(Result, Rd(Ctx, AS0 + AS_FAULTSTATUS)));
    if (Result != 1) {
        TRACE("GPRF", PACK(Rd(Ctx, GPU_FAULTSTATUS), Rd(Ctx, MMU_IRQ_RAWSTAT)), Rd64(Ctx, GPU_FAULTADDRESS));
    }
    Stop(Ctx);                          /* the GPU no longer reads the page */
    MmFreeContiguousMemorySpecifyCache((PVOID)Page, PAGE_SIZE, MmNonCached);
    return (UCHAR)Result;
}

/*
 * ---- Stage 2a (steps 5 to 8): the CSF firmware, the MCU, the firmware's global interface ----
 *
 * A port of hakios.akita_mali.c's steps 4 to 6 (load_firmware, load_section, the MCU's start, global_setup), with
 * Windows' memory instead of XNU's: every block the GPU reads (the firmware's sections, the page tables) is physically
 * contiguous memory of ours mapped non-cached for the processors, so nothing needs the caches cleaned or invalidated
 * by hand (the GPU does not snoop them: coherency "none"). The GPU's own mappings are AkIOS' exactly (attributes per
 * section as the firmware's flags say; index 0 for our regions).
 *
 * The firmware file is not part of any image: step 5 reads the phone's own /vendor/firmware/mali_csffw-r54p2.bin as a
 * file, \??\Android_vendor_a\firmware\... (else vendor_b): Android's vendor partition as Woa64AndroidVol presents it,
 * read by Woa64Ext4 (both read only). At boot those may not be up yet: the open is retried for up to 30 s.
 */
#define FW_MAGIC                0xc3f13a6eu
#define FW_MOST                 (2u * 1024 * 1024)
#define POOL_TAG                'pG46'
#define FW_WAIT_TRIES           60u             /* every 500 ms */

/* the firmware's entries (Google's loader: magic, header 0.3, entries of a type, a size, and words) */
#define ENTRY_INTERFACE         0
#define IF_READ                 (1u << 0)
#define IF_WRITE                (1u << 1)
#define IF_EXECUTE              (1u << 2)
#define IF_CACHE(f)             (((f) >> 3) & 3)
#define IF_PROTECTED            (1u << 5)
#define SHARED_IFACE_VA         0x04000000u     /* fixed by the firmware's specification */

/* the GPU's page tables: AArch64 format, 4 KiB pages, four levels for 48 bits (hakios.akita_mali.c) */
#define GPU_PAGE                4096u
#define PTE_VALID_TABLE         3ULL
#define PTE_AF                  (1ULL << 10)
#define PTE_RW                  (1ULL << 6)
#define PTE_RO                  (3ULL << 6)
#define PTE_NX                  (1ULL << 54)
#define PTE_SH_OS               (2ULL << 8)     /* outer shareable, as Linux maps a Mali's pages: the tiler and the
                                                 * shader cores then see each other's writes (AkIOS found) */
#define PTE_ADDR                0x000000fffffff000ULL
#define ATTR_CACHED             0
#define ATTR_NON_CACHEABLE      5
#define ATTR_SHARED             6

#define JOB_IRQ_CLEAR           0x1004
#define JOB_IRQ_MASK            0x1008
#define JOB_IRQ_STATUS          0x100c
#define MCU_ENABLED             1
#define DOORBELL_PHYS           (GPU_PHYS + 0x80000)    /* doorbell 0: the kernel's */
/* global control (at 0x04000000), input and output blocks */
#define GLB_VERSION_W           0
#define GLB_FEATURES_W          1
#define GLB_INPUT_VA_W          2
#define GLB_OUTPUT_VA_W         3
#define GLB_GROUP_NUM_W         4
#define GLB_GROUP_STRIDE_W      5
#define GLB_REQ                 0x00
#define GLB_ACK_IRQ_MASK        0x04
#define GLB_ALLOC_EN_LO         0x18
#define GLB_ALLOC_EN_HI         0x1c
#define GLB_PROGRESS_TIMER      0x10
#define GLB_PWROFF_TIMER        0x14
#define GLB_ACK                 0x00
#define GLB_FATAL_STATUS        0x10
#define GLB_REQ_PROGRESS_TIMER  (1u << 1)
#define GLB_REQ_CFG_ALLOC_EN    (1u << 2)
#define GLB_REQ_PWROFF_TIMER    (1u << 3)
#define GLB_REQ_PING            (1u << 8)
#define PWROFF_US               10000           /* the shader cores off after 10 ms idle (panthor's, AkIOS') */
#define GLB_DB_REQ              0x08
#define GLB_DB_ACK              0x08
#define GROUP_CONTROL_0         0x1000
/* group control, input, output */
#define GROUP_FEATURES          0x00
#define GROUP_INPUT_VA          0x04
#define GROUP_OUTPUT_VA         0x08
#define GROUP_SUSPEND_SIZE      0x0c
#define GROUP_STREAM_NUM        0x14
#define GROUP_STREAM_STRIDE     0x18
#define STREAM_CONTROL_0        0x40
#define CSG_REQ                 0x00
#define CSG_ACK_IRQ_MASK        0x04
#define CSG_DB_REQ              0x08
#define CSG_ALLOW_COMPUTE_LO    0x20
#define CSG_ALLOW_COMPUTE_HI    0x24
#define CSG_ALLOW_FRAGMENT_LO   0x28
#define CSG_ALLOW_FRAGMENT_HI   0x2c
#define CSG_ALLOW_OTHER         0x30
#define CSG_EP_REQ_LO           0x34
#define CSG_EP_REQ_HI           0x38
#define CSG_SUSPEND_BUF_LO      0x40
#define CSG_SUSPEND_BUF_HI      0x44
#define CSG_CONFIG              0x50
#define CSG_ACK                 0x00
#define CSG_DB_ACK              0x08
#define CSG_STATE_START         1
#define CSG_REQ_EP_CFG          (1u << 4)
#define CSG_REQ_STATUS_UPDATE   (1u << 5)
#define CSG_REQ_SYNC_UPDATE     (1u << 28)      /* (an event of the firmware's: a stream's SYNC_ADD/SET ran) */
#define CSG_REQ_IDLE            (1u << 29)
#define CSG_IRQ_ACK             0x0c            /* (input) */
#define CSG_IRQ_REQ             0x0c            /* (output) */
#define CSG_EP_CURRENT          0x10            /* (output) */
#define CSG_EP_REQ_OUT          0x14            /* (output) */
/* stream control, input, output */
#define STREAM_FEATURES         0x00
#define STREAM_INPUT_VA         0x04
#define STREAM_OUTPUT_VA        0x08
#define CS_REQ                  0x00
#define CS_CONFIG               0x04
#define CS_ACK_IRQ_MASK         0x0c
#define CS_BASE_LO              0x10
#define CS_BASE_HI              0x14
#define CS_SIZE                 0x18
#define CS_USER_INPUT_LO        0x30
#define CS_USER_INPUT_HI        0x34
#define CS_USER_OUTPUT_LO       0x38
#define CS_USER_OUTPUT_HI       0x3c
#define CS_ACK                  0x00
#define CS_STATUS_CMD_PTR_LO    0x40
#define CS_STATUS_WAIT          0x48
#define CS_STATUS_BLOCKED       0x60
#define CS_HEAP_START           0x20            /* (input) a chunk for a heap that ran out: address | size >> 12 */
#define CS_HEAP_END             0x28
#define CS_HEAP_ADDRESS         0xd0            /* (output) the heap context that ran out */
#define CS_EVENT_TILER_OOM      (1u << 26)      /* CS_REQ ^ CS_ACK */
#define CS_EVENT_FAULT          (1u << 30)
#define CS_EVENT_FATAL          (1u << 31)
#define CS_FAULT                0x80
#define CS_FATAL                0x84
#define CS_STATE_START          1
#define CS_REQ_IDLE_BITS        ((1u << 8) | (1u << 10) | (1u << 12))
#define CS_INSERT               0x00            /* the queue's user input page */
#define CS_EXTRACT              0x00            /* its user output page */
#define CS_ACTIVE               0x08
#define USER_DOORBELL           1               /* doorbell 1 (+ 0x10000): the queue's */
#define AS1                     0x2440
/*
 * Our own region of the GPU's address space, within the MCU's 28 bits and above the firmware's sections (AkIOS':
 * higher up, the firmware got addresses cut to 32 bits, or 28): the ring, a target page, the queue's user pages, the
 * group's suspend buffer. Mapped with the GPU's cached attribute (index 0) as the firmware's own sections are -- in
 * AkIOS, index 5 (non-cacheable) and 6 (shared) ended the group's start in an AS1 bus error and the MCU fatal -- so what
 * the GPU writes is read after its caches are flushed (FlushGpu). On the processors' side it is non-cached memory.
 */
#define OURS_VA                 0x05000000ULL
#define RING_VA                 (OURS_VA + 0x00000)
#define RING_SIZE               0x10000u
#define TARGET_VA               (OURS_VA + 0x10000)
#define USER_IO_VA              (OURS_VA + 0x20000)     /* input page, then output page */
#define SUSPEND_VA              (OURS_VA + 0x100000)
#define SUSPEND_SIZE            0x10000u
#define CODE_VA                 (OURS_VA + 0x30000)     /* shaders: executable, read only for the GPU (16 KiB) */
#define DESC_VA                 (OURS_VA + 0x40000)     /* a compute job's descriptors and push constants */
#define DATA_VA                 (OURS_VA + 0x80000)     /* a caller's data buffer (w64gpu.h) */
#define SEQ_OFF                 0x40                    /* the target page's word the queue stores its numbers in */
#define CMD_FLUSH_L2_LSC        0x23304         /* clean+invalidate L2 and LSC, invalidate the other caches (the
                                                 * command stream's own fetches among them) */
#define IRQ_CLEAN_CACHES_DONE   (1u << 17)

/* -- the firmware file -- */

static UCHAR *gFw;                  /* the firmware file, whole */
static ULONG gFwSize;

static ULONG Le32(const UCHAR *P)
{
    return (ULONG)P[0] | ((ULONG)P[1] << 8) | ((ULONG)P[2] << 16) | ((ULONG)P[3] << 24);
}

static NTSTATUS FwOpen(PCWSTR Name, HANDLE *File, ULONG64 *Size)
{
    FILE_STANDARD_INFORMATION Info;
    UNICODE_STRING Path;
    OBJECT_ATTRIBUTES Oa;
    IO_STATUS_BLOCK Io;
    NTSTATUS Status;

    RtlInitUnicodeString(&Path, Name);
    InitializeObjectAttributes(&Oa, &Path, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    Status = ZwCreateFile(File, GENERIC_READ | SYNCHRONIZE, &Oa, &Io, NULL, 0, FILE_SHARE_READ, FILE_OPEN,
                          FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0);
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

/*
 * Step 5: the firmware, whole, into gFw. Traces: GFW0 which path opened (0 vendor_a, 1 vendor_b; 0xff none) << 32 |
 * the tries, the open's status; GFW1 the file's size and the read's status; GFW2 its magic, header version, hash
 * word, end of entries.
 */
static BOOLEAN FwFromVendor(VOID)
{
    static const PCWSTR Paths[2] = {
        L"\\??\\Android_vendor_a\\firmware\\mali_csffw-r54p2.bin",
        L"\\??\\Android_vendor_b\\firmware\\mali_csffw-r54p2.bin",
    };
    NTSTATUS Status = STATUS_OBJECT_PATH_NOT_FOUND;
    HANDLE File = NULL;
    ULONG64 Size = 0;
    ULONG Try, i = 0;

    for (Try = 0; Try < FW_WAIT_TRIES && File == NULL; Try++) {
        BOOLEAN Missing = TRUE;             /* both partitions not there (yet) */

        for (i = 0; i < 2 && File == NULL; i++) {
            Status = FwOpen(Paths[i], &File, &Size);
            if (Status != STATUS_OBJECT_PATH_NOT_FOUND && Status != STATUS_OBJECT_NAME_NOT_FOUND) {
                Missing = FALSE;
            }
        }
        if (File == NULL) {
            LARGE_INTEGER Wait;

            if (!Missing) {
                break;
            }
            Wait.QuadPart = -500 * 10000LL;
            (void)KeDelayExecutionThread(KernelMode, FALSE, &Wait);
        }
    }
    TRACE("GFW0", PACK(File != NULL ? i - 1 : 0xff, Try), (ULONG)Status);
    if (File == NULL) {
        return FALSE;
    }
    if (Size >= 0x14 && Size <= FW_MOST) {
        gFwSize = (ULONG)Size;
        gFw = (UCHAR *)ExAllocatePool2 (POOL_FLAG_NON_PAGED, gFwSize, POOL_TAG);
        if (gFw != NULL) {
            IO_STATUS_BLOCK Io;
            LARGE_INTEGER At;

            At.QuadPart = 0;
            Status = ZwReadFile(File, NULL, NULL, NULL, &Io, gFw, gFwSize, &At, NULL);
            if (NT_SUCCESS(Status) && Io.Information != gFwSize) {
                Status = STATUS_END_OF_FILE;
            }
            if (!NT_SUCCESS(Status)) {
                ExFreePoolWithTag(gFw, POOL_TAG);
                gFw = NULL;
            }
        }
    }
    TRACE("GFW1", Size, (ULONG)Status);
    ZwClose(File);
    if (gFw == NULL) {
        return FALSE;
    }
    TRACE("GFW2", PACK(Le32(gFw), (ULONG)gFw[5] << 8 | gFw[4]), PACK(Le32(gFw + 8), Le32(gFw + 0x10)));
    if (Le32(gFw) != FW_MAGIC || gFw[5] != 0 || gFw[4] != 3 || Le32(gFw + 0x10) > gFwSize) {
        ExFreePoolWithTag(gFw, POOL_TAG);
        gFw = NULL;
        return FALSE;
    }
    return TRUE;
}

/* -- memory the GPU reads: contiguous, non-cached for the processors, remembered by GPU address and by physical -- */

#define GMEM_MOST               64u
#define NO_GPU_VA               (~0ULL)
static struct { volatile UCHAR *Va; ULONG Size; ULONG64 GpuVa, Phys; } gMem[GMEM_MOST];
static ULONG gMemCount, gTables, gSections;
static ULONG64 *gLevel0, *gLevel1;          /* address space 0 (the MCU's), 1 (group 0's) */
static volatile ULONG *gIface;                  /* the shared interface's global control block (0x04000000) */
static volatile UCHAR *gDoorbell;
static volatile UCHAR *gUserDoorbell;           /* doorbell 1 */
static volatile ULONG *gRing, *gTarget, *gDesc;
static volatile UCHAR *gCode, *gData;
static ULONG64 gRingUsed;                       /* the ring's bytes written ever (the 64-bit insert) */
static ULONG gSeq;                              /* the last job's number */
static volatile ULONG *gGlbIn, *gGlbOut;

static volatile UCHAR *GpuMem(ULONG Size, ULONG64 GpuVa)
{
    PHYSICAL_ADDRESS Lo, Hi, Boundary;
    volatile ULONG64 *P;
    ULONG i;

    if (gMemCount == GMEM_MOST) {
        return NULL;
    }
    Size = (Size + PAGE_SIZE - 1) & ~(ULONG)(PAGE_SIZE - 1);
    Lo.QuadPart = 0;
    Hi.QuadPart = 0xffffffffffLL;
    Boundary.QuadPart = 0;
    P = (volatile ULONG64 *)MmAllocateContiguousMemorySpecifyCache(Size, Lo, Hi, Boundary, MmNonCached);
    if (P == NULL) {
        return NULL;
    }
    for (i = 0; i < Size / sizeof(ULONG64); i++) {
        P[i] = 0;
    }
    gMem[gMemCount].Va = (volatile UCHAR *)P;
    gMem[gMemCount].Size = Size;
    gMem[gMemCount].GpuVa = GpuVa;
    gMem[gMemCount].Phys = (ULONG64)MmGetPhysicalAddress((PVOID)P).QuadPart;
    gMemCount++;
    return (volatile UCHAR *)P;
}

static VOID GpuMemFreeAll(VOID)
{
    while (gMemCount != 0) {
        gMemCount--;
        MmFreeContiguousMemorySpecifyCache((PVOID)gMem[gMemCount].Va, gMem[gMemCount].Size, MmNonCached);
    }
    gLevel0 = gLevel1 = NULL;
    gIface = NULL;
    gTables = gSections = 0;
}

/* the processors' address of a GPU address of ours (the firmware's interface blocks name GPU addresses) */
static volatile UCHAR *KernelAddress(ULONG64 GpuVa)
{
    ULONG i;

    for (i = 0; i < gMemCount; i++) {
        if (gMem[i].GpuVa != NO_GPU_VA && GpuVa >= gMem[i].GpuVa && GpuVa - gMem[i].GpuVa < gMem[i].Size) {
            return gMem[i].Va + (GpuVa - gMem[i].GpuVa);
        }
    }
    return NULL;
}

static ULONG64 *TableAt(ULONG64 Phys)
{
    ULONG i;

    for (i = 0; i < gMemCount; i++) {
        if (gMem[i].GpuVa == NO_GPU_VA && gMem[i].Phys == Phys) {
            return (ULONG64 *)gMem[i].Va;
        }
    }
    return NULL;
}

static ULONG64 *NewTable(VOID)
{
    volatile UCHAR *T = GpuMem(GPU_PAGE, NO_GPU_VA);

    if (T != NULL) {
        gTables++;
    }
    return (ULONG64 *)T;
}

/* one 4 KiB page of the GPU's address space at physical Phys (hakios.akita_mali.c map_page) */
static BOOLEAN MapPageIn(ULONG64 *Root, ULONG64 Va, ULONG64 Phys, ULONG64 Attributes)
{
    volatile ULONG64 *Table = Root;
    int Level;

    for (Level = 0; Level < 3; Level++) {
        volatile ULONG64 *Entry = &Table[(Va >> (39 - 9 * Level)) & 511];

        if ((*Entry & 3) == 0) {
            ULONG64 *Next = NewTable();

            if (Next == NULL) {
                return FALSE;
            }
            *Entry = (ULONG64)MmGetPhysicalAddress(Next).QuadPart | PTE_VALID_TABLE;
        }
        Table = TableAt(*Entry & PTE_ADDR);
        if (Table == NULL) {
            return FALSE;
        }
    }
    Table[(Va >> 12) & 511] = (Phys & PTE_ADDR) | Attributes | PTE_AF | PTE_VALID_TABLE;
    return TRUE;
}

static BOOLEAN MapPage(ULONG64 Va, ULONG64 Phys, ULONG64 Attributes)
{
    return MapPageIn(gLevel0, Va, Phys, Attributes);
}

/* the file's bytes into non-cached memory, a word at a time (no block copies on non-cached mappings) */
static VOID CopyToGpu(volatile UCHAR *Dst, const UCHAR *Src, ULONG Length)
{
    ULONG i;

    for (i = 0; i + 4 <= Length; i += 4) {
        *(volatile ULONG *)(Dst + i) = Le32(Src + i);
    }
    for (; i < Length; i++) {
        Dst[i] = Src[i];
    }
}

/* one interface section of the firmware (hakios.akita_mali.c load_section): 0, or the line that gave up */
static ULONG LoadSection(const ULONG W[5])
{
    ULONG Flags = W[0], Va = W[1], VaEnd = W[2], Data = W[3], DataEnd = W[4], Cache = IF_CACHE(Flags), Size, Off;
    volatile UCHAR *Memory;
    ULONG64 Attributes;

    if (VaEnd < Va || DataEnd < Data || DataEnd > gFwSize || ((Va | VaEnd) & (GPU_PAGE - 1))) {
        return __LINE__;
    }
    if (Flags & IF_PROTECTED) {
        return 0;                       /* protected: left out (no protected memory here, as AkIOS) */
    }
    Size = VaEnd - Va;
    if (Size == 0 || DataEnd - Data > Size) {
        return __LINE__;
    }
    Memory = GpuMem(Size, Va);
    if (Memory == NULL) {
        return __LINE__;
    }
    CopyToGpu(Memory, gFw + Data, DataEnd - Data);
    Attributes = (Flags & IF_WRITE) ? PTE_RW : PTE_RO;
    if (!(Flags & IF_EXECUTE)) {
        Attributes |= PTE_NX;
    }
    /* the cache mode: 0 none, 1 cached, 2 uncached coherent, 3 cached coherent (the shared interface) */
    Attributes |= (ULONG64)(Cache == 1 ? ATTR_CACHED : Cache == 3 ? ATTR_SHARED : ATTR_NON_CACHEABLE) << 2;
    for (Off = 0; Off < Size; Off += GPU_PAGE) {
        if (!MapPage(Va + Off, (ULONG64)MmGetPhysicalAddress((PVOID)(Memory + Off)).QuadPart, Attributes)) {
            return __LINE__;
        }
    }
    if (Va == SHARED_IFACE_VA) {
        gIface = (volatile ULONG *)Memory;
    }
    gSections++;
    if (gSections <= 8) {
        TRACE("GSEC", PACK(Va, VaEnd), PACK(Flags, DataEnd - Data));
    }
    return 0;
}

/* step 6's sections and tables: 0, or the line that gave up */
static ULONG LoadFirmware(VOID)
{
    ULONG Off, End = Le32(gFw + 0x10), Line;

    gLevel0 = NewTable();
    if (gLevel0 == NULL) {
        return __LINE__;
    }
    for (Off = 0x14; Off < End;) {
        ULONG Header = Le32(gFw + Off), Size = (Header >> 8) & 0xff, W[5], i;

        if (Size < 4 || Off + Size > End) {
            return __LINE__;
        }
        if ((Header & 0xff) == ENTRY_INTERFACE) {
            if (Size < 4 + sizeof(W)) {
                return __LINE__;
            }
            for (i = 0; i < 5; i++) {
                W[i] = Le32(gFw + Off + 4 + 4 * i);
            }
            Line = LoadSection(W);
            if (Line != 0) {
                return Line;
            }
        }
        Off += Size;
    }
    return gIface != NULL ? 0 : __LINE__;
}

/* the GPU from reset to its L2 on (steps 2 and 3 again: step 4's probes leave it reset) */
static BOOLEAN GpuUp(PDEVICE_CONTEXT Ctx)
{
    ULONG L2 = (ULONG)Rd64(Ctx, L2_PRESENT);

    if (Rd(Ctx, MCU_STATUS) != 0) {
        Wr(Ctx, MCU_CONTROL, MCU_REQ_DISABLE);
        (void)WaitFor(Ctx, MCU_STATUS, 3, 0, WAIT_US);
    }
    Wr(Ctx, GPU_IRQ_MASK, 0);
    if (!SoftReset(Ctx)) {
        return FALSE;
    }
    Configure(Ctx);
    Wr64(Ctx, L2_PWRON, L2);
    return WaitFor(Ctx, L2_READY, L2, L2, WAIT_US);
}

/* a request to the firmware: the input word's bits toggled, doorbell 0, the output word's bits waited for (100 ms) */
static BOOLEAN GlbRequest(volatile ULONG *In, volatile ULONG *Out, ULONG Bits)
{
    ULONG T;

    In[GLB_REQ / 4] ^= Bits;
    __dsb(_ARM64_BARRIER_SY);
    WRITE_REGISTER_ULONG((volatile ULONG *)gDoorbell, 1);
    __dsb(_ARM64_BARRIER_SY);
    for (T = 0; T < 100; T++) {
        if ((Out[GLB_ACK / 4] & Bits) == (In[GLB_REQ / 4] & Bits)) {
            return TRUE;
        }
        KeStallExecutionProcessor(1000);
    }
    return (Out[GLB_ACK / 4] & Bits) == (In[GLB_REQ / 4] & Bits);
}

static VOID Faults(PDEVICE_CONTEXT Ctx, const char *Tag)
{
    TRACE(Tag, PACK(Rd(Ctx, GPU_STATUS), Rd(Ctx, GPU_FAULTSTATUS)),
          PACK(Rd(Ctx, MCU_STATUS), Rd(Ctx, AS0 + AS_FAULTSTATUS)));
}

/*
 * Steps 5 to 8. Returns the last step done (4 if none). Traces: GFW* (step 5), GSEC (the first sections: va | end,
 * flags | bytes of the file), GLD6 (sections, tables, level 0's address) or GLDX (the line that gave up), GAS0 the
 * address space's status; GMCU the MCU's status after the start and the firmware's GLB_VERSION / FEATURES, GIFC its
 * input and output blocks and group count; GPNG the ping answered (1/0) and GLB_FATAL_STATUS; GALC the shader cores
 * allowed; GTMR the timers; GFLT faults where something did not come.
 */
static ULONG Stage2a(PDEVICE_CONTEXT Ctx)
{
    volatile ULONG *In, *Out;
    PHYSICAL_ADDRESS Pa;
    ULONG Line, T, Done = 4;
    ULONG64 Shaders, Ticks;

    /* step 5: the firmware, from Android's vendor partition (no GPU register touched) */
    if (!FwFromVendor()) {
        return Done;
    }
    Done = 5;
    gDiag[6] |= (ULONG64)(gFwSize >> 12) << 16;
    if (gSteps < 6) {
        return Done;
    }

    /* step 6: the GPU up again, the firmware's sections and the page tables, address space 0 at them */
    if (!GpuUp(Ctx)) {
        Faults(Ctx, "GFLT");
        return Done;
    }
    Line = LoadFirmware();
    if (Line != 0) {
        TRACE("GLDX", Line, PACK(gSections, gTables));
        return Done;
    }
    __dsb(_ARM64_BARRIER_SY);
    if (!WaitFor(Ctx, AS0 + AS_STATUS, AS_STATUS_ACTIVE, 0, WAIT_US)) {
        Faults(Ctx, "GFLT");
        return Done;
    }
    Wr64(Ctx, AS0 + AS_TRANSCFG, TRANSCFG_VALUE);
    Wr64(Ctx, AS0 + AS_TRANSTAB, (ULONG64)MmGetPhysicalAddress(gLevel0).QuadPart);
    Wr64(Ctx, AS0 + AS_MEMATTR, MEMATTR_TABLE);
    Wr(Ctx, AS0 + AS_COMMAND, AS_CMD_UPDATE);
    if (!WaitFor(Ctx, AS0 + AS_STATUS, AS_STATUS_ACTIVE, 0, WAIT_US)) {
        Faults(Ctx, "GFLT");
        return Done;
    }
    TRACE("GLD6", PACK(gSections, gTables), Rd64(Ctx, AS0 + AS_TRANSTAB));
    Done = 6;
    if (gSteps < 7) {
        return Done;
    }

    /* step 7: the MCU started; up to a second for the firmware to fill in its global interface */
    Wr(Ctx, JOB_IRQ_CLEAR, 0xffffffff);
    Wr(Ctx, MMU_IRQ_CLEAR, 0xffffffff);
    Wr(Ctx, MCU_CONTROL, MCU_REQ_AUTO);
    if (!WaitFor(Ctx, MCU_STATUS, 3, MCU_ENABLED, 1000000)) {
        Faults(Ctx, "GFLT");
        return Done;
    }
    for (T = 0; T < 100 && gIface[GLB_VERSION_W] == 0; T++) {
        LARGE_INTEGER Wait;

        Wait.QuadPart = -10 * 10000LL;              /* 10 ms */
        KeDelayExecutionThread(KernelMode, FALSE, &Wait);
    }
    gDiag[6] |= (ULONG64)gIface[GLB_VERSION_W] << 32;
    TRACE("GMCU", PACK(Rd(Ctx, MCU_STATUS), T), PACK(gIface[GLB_VERSION_W], gIface[GLB_FEATURES_W]));
    if (gIface[GLB_VERSION_W] == 0) {
        Faults(Ctx, "GFLT");
        return Done;
    }
    Done = 7;
    if (gSteps < 8) {
        return Done;
    }

    /* step 8: the global interface: a ping, the shader cores allowed, the progress and power-off timers */
    In = (volatile ULONG *)KernelAddress(gIface[GLB_INPUT_VA_W]);
    Out = (volatile ULONG *)KernelAddress(gIface[GLB_OUTPUT_VA_W]);
    TRACE("GIFC", PACK(gIface[GLB_INPUT_VA_W], gIface[GLB_OUTPUT_VA_W]),
          PACK(gIface[GLB_GROUP_NUM_W], gIface[GLB_GROUP_STRIDE_W]));
    Pa.QuadPart = DOORBELL_PHYS;
    gDoorbell = (volatile UCHAR *)MmMapIoSpace(Pa, PAGE_SIZE, MmNonCached);
    if (In == NULL || Out == NULL || gDoorbell == NULL) {
        return Done;
    }
    gGlbIn = In;
    gGlbOut = Out;
    In[GLB_ACK_IRQ_MASK / 4] = 0xffffffff;
    T = GlbRequest(In, Out, GLB_REQ_PING);
    TRACE("GPNG", T, Out[GLB_FATAL_STATUS / 4]);
    if (!T) {
        Faults(Ctx, "GFLT");
        return Done;
    }
    Shaders = Rd64(Ctx, SHADER_PRESENT);
    In[GLB_ALLOC_EN_LO / 4] = (ULONG)Shaders;
    In[GLB_ALLOC_EN_HI / 4] = (ULONG)(Shaders >> 32);
    T = GlbRequest(In, Out, GLB_REQ_CFG_ALLOC_EN);
    TRACE("GALC", T, Shaders);
    if (!T) {
        return Done;
    }
    /* the progress timer (Google's default 2.5e9 cycles, in units of 1024); the power-off timer: the shader cores off
     * after PWROFF_US idle, in units of 1024 system timer ticks (24.576 MHz), as AkIOS (panthor_fw_conv_timeout) */
    In[GLB_PROGRESS_TIMER / 4] = (ULONG)(2500000000ULL / 1024);
    T = GlbRequest(In, Out, GLB_REQ_PROGRESS_TIMER);
    Ticks = ((ULONG64)PWROFF_US * 24576 / 1000 + 1023) >> 10;
    In[GLB_PWROFF_TIMER / 4] = (ULONG)(Ticks != 0 ? Ticks : 1);
    T |= GlbRequest(In, Out, GLB_REQ_PWROFF_TIMER) << 1;
    TRACE("GTMR", T, PACK(Rd64(Ctx, SHADER_READY), Out[GLB_FATAL_STATUS / 4]));
    if (T != 3) {
        return Done;
    }
    Done = 8;
    return Done;
}


static BOOLEAN FlushGpu(PDEVICE_CONTEXT Ctx);

/* a region of ours for the GPU: zeroed, mapped at GpuVa (read/write and never executed, or read only and executed;
 * the GPU's cached attribute) */
static volatile UCHAR *MapRegionX(ULONG64 *Root, ULONG64 GpuVa, ULONG Size, BOOLEAN Execute)
{
    volatile UCHAR *Memory = GpuMem(Size, GpuVa);
    ULONG Off;

    if (Memory == NULL) {
        return NULL;
    }
    for (Off = 0; Off < Size; Off += GPU_PAGE) {
        if (!MapPageIn(Root, GpuVa + Off, (ULONG64)MmGetPhysicalAddress((PVOID)(Memory + Off)).QuadPart,
                       (Execute ? PTE_RO : PTE_RW | PTE_NX) | (ULONG64)ATTR_CACHED << 2)) {
            return NULL;
        }
    }
    return Memory;
}

static volatile UCHAR *MapRegion(ULONG64 *Root, ULONG64 GpuVa, ULONG Size)
{
    return MapRegionX(Root, GpuVa, Size, FALSE);
}

/* an address space's registers at a table tree, and the MMU's cached walks of it dropped: UPDATE, then LOCK the whole
 * 48-bit space, the caches flushed, UNLOCK (AkIOS' as_program, after kbase: UPDATE alone kept stale walks) */
static BOOLEAN AsProgram(PDEVICE_CONTEXT Ctx, ULONG Base, ULONG64 *Root)
{
    BOOLEAN Ok;

    (void)FlushGpu(Ctx);
    Ok = WaitFor(Ctx, Base + AS_STATUS, AS_STATUS_ACTIVE, 0, WAIT_US);
    Wr64(Ctx, Base + AS_TRANSCFG, TRANSCFG_VALUE);
    Wr64(Ctx, Base + AS_TRANSTAB, (ULONG64)MmGetPhysicalAddress(Root).QuadPart);
    Wr64(Ctx, Base + AS_MEMATTR, MEMATTR_TABLE);
    Wr(Ctx, Base + AS_COMMAND, AS_CMD_UPDATE);
    Ok &= WaitFor(Ctx, Base + AS_STATUS, AS_STATUS_ACTIVE, 0, WAIT_US);
    Wr64(Ctx, Base + AS_LOCKADDR, 47);
    Wr(Ctx, Base + AS_COMMAND, AS_CMD_LOCK);
    Ok &= WaitFor(Ctx, Base + AS_STATUS, AS_STATUS_ACTIVE, 0, WAIT_US);
    (void)FlushGpu(Ctx);
    Wr(Ctx, Base + AS_COMMAND, AS_CMD_UNLOCK);
    Ok &= WaitFor(Ctx, Base + AS_STATUS, AS_STATUS_ACTIVE, 0, WAIT_US);
    return Ok;
}

/* the GPU's L2 and load/store caches cleaned and invalidated, waited for (what it wrote is in memory after) */
static BOOLEAN FlushGpu(PDEVICE_CONTEXT Ctx)
{
    BOOLEAN Done;

    Wr(Ctx, GPU_IRQ_CLEAR, IRQ_CLEAN_CACHES_DONE);
    Wr(Ctx, GPU_COMMAND, CMD_FLUSH_L2_LSC);
    Done = WaitFor(Ctx, GPU_IRQ_RAWSTAT, IRQ_CLEAN_CACHES_DONE, IRQ_CLEAN_CACHES_DONE, WAIT_US);
    Wr(Ctx, GPU_IRQ_CLEAR, IRQ_CLEAN_CACHES_DONE);
    return Done;
}

static VOID RingDoorbell(volatile UCHAR *Doorbell)
{
    __dsb(_ARM64_BARRIER_SY);
    WRITE_REGISTER_ULONG((volatile ULONG *)Doorbell, 1);
    __dsb(_ARM64_BARRIER_SY);
}

/* the output word's bits under Mask equal to the input word's, up to Ms milliseconds */
static BOOLEAN Acked(volatile ULONG *In, volatile ULONG *Out, ULONG Mask, ULONG Ms)
{
    ULONG T;

    for (T = 0; T <= Ms; T++) {
        if ((*Out & Mask) == (*In & Mask)) {
            return TRUE;
        }
        KeStallExecutionProcessor(1000);
    }
    return FALSE;
}

/* the firmware's view when something did not come: global, group and stream request / acknowledge words, the stream's
 * command pointer and its wait, blocked, fault and fatal words (tags GST0..GST3) */
static volatile ULONG *gCsgIn, *gCsgOut, *gCsIn, *gCsOut, *gUserIn, *gUserOut;
static VOID FwState(PDEVICE_CONTEXT Ctx)
{
    TRACE("GST0", PACK(gGlbIn[GLB_REQ / 4], gGlbOut[GLB_ACK / 4]),
          PACK(gGlbOut[GLB_DB_ACK / 4], gGlbOut[GLB_FATAL_STATUS / 4]));
    if (gCsgOut != NULL) {
        TRACE("GST1", PACK(gCsgIn[CSG_REQ / 4], gCsgOut[CSG_ACK / 4]),
              PACK(gCsgIn[CSG_DB_REQ / 4], gCsgOut[CSG_DB_ACK / 4]));
    }
    if (gCsOut != NULL) {
        TRACE("GST2", PACK(gCsIn[CS_REQ / 4], gCsOut[CS_ACK / 4]),
              PACK(gCsOut[CS_STATUS_CMD_PTR_LO / 4], gCsOut[CS_STATUS_WAIT / 4]));
        TRACE("GST3", PACK(gCsOut[CS_STATUS_BLOCKED / 4], gCsOut[CS_FAULT / 4]), gCsOut[CS_FATAL / 4]);
    }
    TRACE("GST4", PACK(Rd(Ctx, GPU_STATUS), Rd(Ctx, MCU_STATUS)),
          PACK(Rd(Ctx, AS1 + AS_FAULTSTATUS), Rd(Ctx, AS0 + AS_FAULTSTATUS)));
    TRACE("GST5", PACK((ULONG)Rd64(Ctx, TILER_READY), (ULONG)Rd64(Ctx, SHADER_READY)), Rd(Ctx, MMU_IRQ_RAWSTAT));
}

/*
 * Steps 9 and 10 (AkIOS' group_start and first_job). Returns the last step done (8 if none). Traces: GCSG group 0's
 * features | stream count, stream stride | suspend size; GRGN our regions mapped; GAS1 address space 1 at the tables;
 * GGRP the group and the queue started (1/1); GJOB the queue's extract | active, the target's two words; GST* the
 * firmware's state where something did not come.
 */
static ULONG Stage2b(PDEVICE_CONTEXT Ctx)
{
    volatile ULONG *Gc, *Sc, *Ring, *Target, *Desc;
    volatile UCHAR *UserIo, *Code;
    PHYSICAL_ADDRESS Pa;
    ULONG Done = 8, SuspendSize, Stride, Compute = 0, N = 0, T, Started;
    ULONG64 Shaders = Rd64(Ctx, SHADER_PRESENT), M;
    volatile ULONG64 *Cmd;

    /* step 9: group 0 and its stream 0 */
    Gc = gIface + (GROUP_CONTROL_0 + 0 * gIface[GLB_GROUP_STRIDE_W]) / 4;
    SuspendSize = Gc[GROUP_SUSPEND_SIZE / 4];
    Stride = Gc[GROUP_STREAM_STRIDE / 4];
    Sc = Gc + (STREAM_CONTROL_0 + 0 * Stride) / 4;
    gCsgIn = (volatile ULONG *)KernelAddress(Gc[GROUP_INPUT_VA / 4]);
    gCsgOut = (volatile ULONG *)KernelAddress(Gc[GROUP_OUTPUT_VA / 4]);
    gCsIn = (volatile ULONG *)KernelAddress(Sc[STREAM_INPUT_VA / 4]);
    gCsOut = (volatile ULONG *)KernelAddress(Sc[STREAM_OUTPUT_VA / 4]);
    TRACE("GCSG", PACK(Gc[GROUP_FEATURES / 4], Gc[GROUP_STREAM_NUM / 4]), PACK(Stride, SuspendSize));
    if (gCsgIn == NULL || gCsgOut == NULL || gCsIn == NULL || gCsOut == NULL || SuspendSize > SUSPEND_SIZE) {
        TRACE("GCSX", PACK(Gc[GROUP_INPUT_VA / 4], Gc[GROUP_OUTPUT_VA / 4]),
              PACK(Sc[STREAM_INPUT_VA / 4], Sc[STREAM_OUTPUT_VA / 4]));
        gCsgIn = gCsgOut = gCsIn = gCsOut = NULL;
        return Done;
    }
    /* the group's own space (1): ring, target, code, descriptors, data; the MCU's (0): the queue's user pages and the
     * group's suspend buffer, which the firmware reaches */
    gLevel1 = NewTable();
    T = gLevel1 != NULL;
    Ring = T ? (volatile ULONG *)MapRegion(gLevel1, RING_VA, RING_SIZE) : NULL;
    Target = T ? (volatile ULONG *)MapRegion(gLevel1, TARGET_VA, GPU_PAGE) : NULL;
    Code = T ? MapRegionX(gLevel1, CODE_VA, W64GPU_SHADER_MOST, TRUE) : NULL;
    Desc = T ? (volatile ULONG *)MapRegion(gLevel1, DESC_VA, GPU_PAGE) : NULL;
    gData = T ? MapRegion(gLevel1, DATA_VA, W64GPU_DATA_MOST) : NULL;
    UserIo = MapRegion(gLevel0, USER_IO_VA, 2 * GPU_PAGE);
    Pa.QuadPart = DOORBELL_PHYS + USER_DOORBELL * 0x10000;
    gUserDoorbell = (volatile UCHAR *)MmMapIoSpace(Pa, PAGE_SIZE, MmNonCached);
    T = Ring != NULL && Target != NULL && UserIo != NULL && MapRegion(gLevel0, SUSPEND_VA, SUSPEND_SIZE) != NULL &&
        Code != NULL && Desc != NULL && gData != NULL;
    TRACE("GRGN", PACK(T, gUserDoorbell != NULL), PACK(gMemCount, gTables));
    if (!T || gUserDoorbell == NULL) {
        return Done;
    }
    gRing = Ring;
    gTarget = Target;
    gCode = Code;
    gDesc = Desc;
    gUserIn = (volatile ULONG *)UserIo;
    gUserOut = (volatile ULONG *)(UserIo + GPU_PAGE);

    /* address space 0 again (the pages just mapped into it), and 1 at the group's own tables */
    T = AsProgram(Ctx, AS0, gLevel0);
    T |= (ULONG)AsProgram(Ctx, AS1, gLevel1) << 1;
    TRACE("GAS1", T, PACK(Rd64(Ctx, AS0 + AS_TRANSTAB), Rd64(Ctx, AS1 + AS_TRANSTAB)));
    if (T != 3) {
        FwState(Ctx);
        return Done;
    }

    /* the queue: ring, user pages, doorbell 1, priority 1 (Google's program_cs, as AkIOS) */
    gCsIn[CS_BASE_LO / 4] = (ULONG)RING_VA;
    gCsIn[CS_BASE_HI / 4] = (ULONG)(RING_VA >> 32);
    gCsIn[CS_SIZE / 4] = RING_SIZE;
    gCsIn[CS_USER_INPUT_LO / 4] = (ULONG)USER_IO_VA;
    gCsIn[CS_USER_INPUT_HI / 4] = (ULONG)(USER_IO_VA >> 32);
    gCsIn[CS_USER_OUTPUT_LO / 4] = (ULONG)(USER_IO_VA + GPU_PAGE);
    gCsIn[CS_USER_OUTPUT_HI / 4] = (ULONG)((USER_IO_VA + GPU_PAGE) >> 32);
    gCsIn[CS_CONFIG / 4] = USER_DOORBELL << 8 | 1;
    gCsIn[CS_ACK_IRQ_MASK / 4] = 0xffffffff;
    gCsIn[CS_REQ / 4] = (gCsOut[CS_ACK / 4] & 0xc0000000u) | CS_REQ_IDLE_BITS | CS_STATE_START;
    gCsgIn[CSG_DB_REQ / 4] = gCsgOut[CSG_DB_ACK / 4] ^ 1u;     /* stream 0's kernel doorbell */

    /* the group: endpoints, address space 1, suspend buffer, started (Google's program_csg_slot, as AkIOS) */
    for (M = Shaders; M != 0; M &= M - 1) {
        Compute++;
    }
    gCsgIn[CSG_ALLOW_COMPUTE_LO / 4] = (ULONG)Shaders;
    gCsgIn[CSG_ALLOW_COMPUTE_HI / 4] = (ULONG)(Shaders >> 32);
    gCsgIn[CSG_ALLOW_FRAGMENT_LO / 4] = (ULONG)Shaders;
    gCsgIn[CSG_ALLOW_FRAGMENT_HI / 4] = (ULONG)(Shaders >> 32);
    gCsgIn[CSG_ALLOW_OTHER / 4] = (ULONG)Rd64(Ctx, TILER_PRESENT);
    gCsgIn[CSG_EP_REQ_LO / 4] = Compute | Compute << 8 | 1u << 16 | 8u << 28;
    gCsgIn[CSG_EP_REQ_HI / 4] = 0;
    gCsgIn[CSG_CONFIG / 4] = 1;
    gCsgIn[CSG_SUSPEND_BUF_LO / 4] = (ULONG)SUSPEND_VA;
    gCsgIn[CSG_SUSPEND_BUF_HI / 4] = (ULONG)(SUSPEND_VA >> 32);
    gCsgIn[CSG_ACK_IRQ_MASK / 4] = 0xffffffff;
    gCsgIn[CSG_REQ / 4] = (gCsgIn[CSG_REQ / 4] & ~7u) | CSG_STATE_START;
    gGlbIn[GLB_DB_REQ / 4] = gGlbOut[GLB_DB_ACK / 4] ^ 1u;     /* group 0's doorbell */
    RingDoorbell(gDoorbell);
    Started = Acked(&gCsgIn[CSG_REQ / 4], &gCsgOut[CSG_ACK / 4], 7, 200);
    Started |= (ULONG)Acked(&gCsIn[CS_REQ / 4], &gCsOut[CS_ACK / 4], 7, 200) << 1;
    TRACE("GGRP", Started, PACK(gCsgOut[CSG_ACK / 4], gCsOut[CS_ACK / 4]));
    if (Started != 3) {
        FwState(Ctx);
        return Done;
    }
    Done = 9;
    if (gSteps < 10) {
        return Done;
    }

    /* step 10: the first job -- the compute request held from the start (as Google's and panvk's streams: one made
     * only after the group went idle never took effect, AkIOS), MOVE48 r0 <- the target, MOVE32 r4 and r5 <- two
     * words, STORE_MULTIPLE r4..r5 -> [r0] (Mesa's v10 genxml encodings, as AkIOS) */
    Target[0] = 0x11111111;
    Target[1] = 0x22222222;
    Cmd = (volatile ULONG64 *)Ring;
    Cmd[N++] = 34ULL << 56 | 1;
    Cmd[N++] = 1ULL << 56 | 0ULL << 48 | (TARGET_VA & 0xffffffffffffULL);
    Cmd[N++] = 2ULL << 56 | 4ULL << 48 | 0xc0ffee11ULL;
    Cmd[N++] = 2ULL << 56 | 5ULL << 48 | 0x5a5a1234ULL;
    Cmd[N++] = 21ULL << 56 | 4ULL << 48 | 0ULL << 40 | 0x3ULL << 16 | 0;
    FlushGpu(Ctx);                                  /* (no stale line of the ring or the target in the GPU) */
    __dsb(_ARM64_BARRIER_SY);
    gUserIn[CS_INSERT / 4] = N * 8;
    gUserIn[CS_INSERT / 4 + 1] = 0;
    RingDoorbell(gUserDoorbell);
    for (T = 0; T < 200; T++) {
        (void)FlushGpu(Ctx);
        if (gUserOut[CS_EXTRACT / 4] >= N * 8 && Target[0] != 0x11111111) {
            break;
        }
        KeStallExecutionProcessor(1000);
    }
    TRACE("GJOB", PACK(gUserOut[CS_EXTRACT / 4], gUserOut[CS_ACTIVE / 4]), PACK(Target[0], Target[1]));
    if (Target[0] != 0xc0ffee11 || Target[1] != 0x5a5a1234) {
        FwState(Ctx);
        return Done;
    }
    Done = 10;
    if (gSteps < 11) {
        return Done;
    }

    /*
     * step 11: the first compute job (AkIOS' compute_job). The shader (Mesa's Valhall assembler):
     *     MOV.i32 r2, u0.w0 / MOV.i32 r3, u0.w1      the target's address, push constant 0
     *     IADD_IMM.i32 r0, 0x0, #0x600DF00D          the value
     *     STORE.i32.slot0.end @r0, [r2^:r3^], offset:0
     * Descriptors as Mesa's v10 genxml: the shader program (type 8, stage compute, the binary's address), local storage
     * (no thread or workgroup memory), one push constant. The stream: the compute resource, v11's scoreboard state (as
     * panvk sets a queue up: without it RUN_COMPUTE waited for ever), the compute registers, RUN_COMPUTE, a WAIT on
     * every scoreboard, a marker stored after it.
     */
    {
        static const UCHAR Shader[32] = {
            0x80, 0x00, 0x00, 0x00, 0x00, 0xc2, 0x91, 0x00, 0x81, 0x00, 0x00, 0x00, 0x00, 0xc3, 0x91, 0x00,
            0xc0, 0x0d, 0xf0, 0x0d, 0x60, 0xc0, 0x10, 0x01, 0x42, 0x00, 0x00, 0x18, 0x02, 0x40, 0x61, 0x78,
        };
        const ULONG64 Spd = DESC_VA, Tsd = DESC_VA + 0x40, Fau = DESC_VA + 0x80;
        ULONG RingUsed = N * 8, R, Status;

        CopyToGpu(Code, Shader, sizeof(Shader));
        Desc[0] = 8 | 1 << 4;                       /* shader program: type shader, stage compute */
        Desc[2] = (ULONG)CODE_VA;
        Desc[3] = (ULONG)(CODE_VA >> 32);
        Desc[0x40 / 4 + 1] = 31;                    /* local storage: no workgroup memory */
        Desc[0x80 / 4] = (ULONG)(TARGET_VA + 0x10); /* push constant 0: where the shader stores */
        Desc[0x80 / 4 + 1] = (ULONG)((TARGET_VA + 0x10) >> 32);
        Target[4] = 0x33333333;                     /* the shader's word */
        Target[8] = 0x44444444;                     /* the marker after the wait */
        Cmd = (volatile ULONG64 *)((volatile UCHAR *)Ring + RingUsed);
        N = 0;
        Cmd[N++] = 34ULL << 56 | 1;                                     /* REQ_RESOURCE compute */
        Cmd[N++] = 28ULL << 56 | 0ULL << 32 | 3;                        /* SB_SEL_ENDPOINT 3 */
        Cmd[N++] = 28ULL << 56 | 9ULL << 32 | 0x8;                      /* SB_MASK_WAIT 0x8 */
        Cmd[N++] = 28ULL << 56 | 1ULL << 32 | 0;                        /* SB_SEL_OTHER 0 */
        Cmd[N++] = 28ULL << 56 | 2ULL << 32 | 1;                        /* SB_SEL_DEFERRED 1 */
        Cmd[N++] = 28ULL << 56 | 8ULL << 32 | 0xf0;                     /* SB_MASK_STREAM 0xf0 */
        Cmd[N++] = 2ULL << 56 | 62ULL << 48 | 0;                        /* iteration trace ids */
        Cmd[N++] = 2ULL << 56 | 63ULL << 48 | 0;
        Cmd[N++] = 1ULL << 56 | 16ULL << 48 | Spd;                      /* r16:r17 the shader program */
        Cmd[N++] = 1ULL << 56 | 24ULL << 48 | Tsd;                      /* r24:r25 the local storage */
        Cmd[N++] = 1ULL << 56 | 8ULL << 48 | Fau;                       /* r8:r9 the push constants ... */
        Cmd[N++] = 2ULL << 56 | 9ULL << 48 | (ULONG)(Fau >> 32) | 1u << 24;  /* ... one of them */
        Cmd[N++] = 1ULL << 56 | 0ULL << 48 | 0;                         /* r0:r1 no resource table */
        Cmd[N++] = 2ULL << 56 | 32ULL << 48 | 0;                        /* global attribute offset */
        Cmd[N++] = 2ULL << 56 | 33ULL << 48 | 0;                        /* workgroup size 1x1x1 */
        for (R = 34; R <= 36; R++) {
            Cmd[N++] = 2ULL << 56 | (ULONG64)R << 48 | 0;               /* job offset */
        }
        for (R = 37; R <= 39; R++) {
            Cmd[N++] = 2ULL << 56 | (ULONG64)R << 48 | 1;               /* job size: one workgroup */
        }
        Cmd[N++] = 4ULL << 56 | 1;                                      /* RUN_COMPUTE */
        Cmd[N++] = 3ULL << 56 | 0xffffULL << 16;                        /* WAIT on every scoreboard */
        Cmd[N++] = 1ULL << 56 | 0ULL << 48 | (TARGET_VA + 0x20);        /* the marker */
        Cmd[N++] = 2ULL << 56 | 4ULL << 48 | 0x9a55ed00u;
        Cmd[N++] = 21ULL << 56 | 4ULL << 48 | 0ULL << 40 | 0x1ULL << 16 | 0;
        RingUsed += N * 8;
        __dsb(_ARM64_BARRIER_SY);
        gUserIn[CS_INSERT / 4] = RingUsed;
        (void)FlushGpu(Ctx);                        /* (the GPU's L2 still holds the old insert word and ring lines) */
        /* the first job left the group idle: acknowledged (CSG_REQ's idle bit set to the ACK's), its endpoints asked
         * for again (EP_CFG toggled), its interrupts acked, then the group's kernel doorbell for the stream and
         * doorbell 0, and the queue's (Google's driver, as AkIOS) */
        gCsgIn[CSG_REQ / 4] = (gCsgIn[CSG_REQ / 4] & ~CSG_REQ_IDLE) | (gCsgOut[CSG_ACK / 4] & CSG_REQ_IDLE);
        gCsgIn[CSG_REQ / 4] = (gCsgIn[CSG_REQ / 4] & ~CSG_REQ_EP_CFG) |
                              ((gCsgOut[CSG_ACK / 4] ^ CSG_REQ_EP_CFG) & CSG_REQ_EP_CFG);
        gCsgIn[CSG_IRQ_ACK / 4] = gCsgOut[CSG_IRQ_REQ / 4];
        gCsgIn[CSG_DB_REQ / 4] = gCsgOut[CSG_DB_ACK / 4] ^ 1u;
        Wr(Ctx, JOB_IRQ_CLEAR, 0xffffffff);
        gGlbIn[GLB_DB_REQ / 4] = gGlbOut[GLB_DB_ACK / 4] ^ 1u;
        RingDoorbell(gDoorbell);
        RingDoorbell(gUserDoorbell);
        for (T = 0; T < 500; T++) {
            (void)FlushGpu(Ctx);
            if (Target[8] != 0x44444444) {
                break;
            }
            KeStallExecutionProcessor(1000);
        }
        /* the next job starts on a line of its own: the stream had fetched the rest of this one (as NOPs: the ring's
         * zeros), and instructions written into it later were lost -- r96's first job ran its WAIT and sequence store
         * but not its compute work (AkIOS saw the same and pads every submission to whole lines) */
        gRingUsed = ((ULONG64)RingUsed + 63) & ~63ULL;
        TRACE("GCMP", PACK(gUserOut[CS_EXTRACT / 4], RingUsed), PACK(Target[4], Target[8]));
        Status = Target[4] == 0x600df00d && Target[8] == 0x9a55ed00;
        /* the group's status words, filled in on request (STATUS_UPDATE toggled, doorbell 0) */
        gCsgIn[CSG_REQ / 4] = (gCsgIn[CSG_REQ / 4] & ~CSG_REQ_STATUS_UPDATE) |
                              ((gCsgOut[CSG_ACK / 4] ^ CSG_REQ_STATUS_UPDATE) & CSG_REQ_STATUS_UPDATE);
        gGlbIn[GLB_DB_REQ / 4] = gGlbOut[GLB_DB_ACK / 4] ^ 1u;
        RingDoorbell(gDoorbell);
        R = Acked(&gCsgIn[CSG_REQ / 4], &gCsgOut[CSG_ACK / 4], CSG_REQ_STATUS_UPDATE, 100);
        TRACE("GCEP", PACK(R, gCsgOut[CSG_EP_CURRENT / 4]), PACK(gCsgOut[CSG_EP_REQ_OUT / 4], T));
        if (!Status) {
            TRACE("GCRS", Rd64(Ctx, SHADER_READY), PACK(gCsOut[0x4c / 4], gCsOut[0x5c / 4]));
            FwState(Ctx);
            return Done;
        }
    }
    Done = 11;
    return Done;
}


/* -- clients: an open handle's GPU address space and buffer objects ------------------------------------------------- */

/*
 * A client's table tree is its own from the root down, except the first gigabyte: its level-1 entry 0 is the driver's
 * (the ring, the sync object, the first interface's regions), set each time the client is bound, since a restart of
 * the GPU makes those anew. Buffer objects are pages of the system's (not contiguous), write-combined for the
 * processors and never mapped in the kernel; the GPU's addresses for them only grow while the handle is open.
 * One address space register set (AS1) and one group serve all: before a job the registers are pointed at the job's
 * client (the group is idle between jobs; the MMU's walks and the caches are dropped by AsProgram).
 */
#define CLIENT_TABLES           192u     /* (a kernel client: about 128 MiB of objects and imports) */

typedef struct _GPU_BO {
    PMDL Mdl;
    PVOID UserVa;
    PVOID KernelVa;                 /* (BO_KMAP: a kernel client's) */
    ULONG64 GpuVa;
    ULONG Bytes, Flags;             /* (BO_IMPORT: no Mdl, the pages are not ours) */
} GPU_BO;
#define BO_USED(B)              ((B)->Mdl != NULL || ((B)->Flags & BO_IMPORT) != 0)

typedef struct _GPU_CLIENT {
    ULONG64 *Root, *Level1;
    struct { ULONG64 Phys; ULONG64 *Va; } Tables[CLIENT_TABLES];
    ULONG TableCount;
    GPU_BO Bos[W64GPU_BOS_MOST];
    ULONG Bytes;
    BOOLEAN Made;
    W64GPU_HEAP Heap;               /* (Chunks 0: none) */
} GPU_CLIENT, *PGPU_CLIENT;

#define BO_KERNEL               0x80000000u     /* the driver's in a client's space (a heap): not in its process */
#define BO_KMAP                 0x40000000u     /* (with BO_KERNEL) a kernel client's (w64csf.h): mapped in the kernel */
#define BO_IMPORT               0x20000000u     /* (with BO_KERNEL) a kernel client's import: pages not ours */
#define BO_CACHED               0x10000000u     /* (with BO_KMAP) the kernel's mapping cached */
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(GPU_CLIENT, GetClient)

static PGPU_CLIENT gBound;          /* whose tables AS1 has (NULL: the driver's own, gLevel1) */
static ULONG gClients, gBos, gBinds, gSubmits, gHeapGrows, gMmuNoFault;

static ULONG64 *ClientTable(PGPU_CLIENT C)
{
    PHYSICAL_ADDRESS Lo, Hi, Boundary;
    volatile ULONG64 *T;
    ULONG i;

    if (C->TableCount == CLIENT_TABLES) {
        return NULL;
    }
    Lo.QuadPart = 0;
    Hi.QuadPart = 0xffffffffffLL;
    Boundary.QuadPart = 0;
    T = (volatile ULONG64 *)MmAllocateContiguousMemorySpecifyCache(GPU_PAGE, Lo, Hi, Boundary, MmNonCached);
    if (T == NULL) {
        return NULL;
    }
    for (i = 0; i < GPU_PAGE / 8; i++) {
        T[i] = 0;
    }
    C->Tables[C->TableCount].Va = (ULONG64 *)T;
    C->Tables[C->TableCount].Phys = (ULONG64)MmGetPhysicalAddress((PVOID)T).QuadPart;
    C->TableCount++;
    return (ULONG64 *)T;
}

/* the level-3 entry of a client's address (tables made on the way if Make) */
static volatile ULONG64 *ClientEntry(PGPU_CLIENT C, ULONG64 Va, BOOLEAN Make)
{
    volatile ULONG64 *Table = C->Root;
    ULONG Level, i;

    for (Level = 0; Level < 3; Level++) {
        volatile ULONG64 *Entry = &Table[(Va >> (39 - 9 * Level)) & 511];

        if ((*Entry & 3) == 0) {
            ULONG64 *Next = Make ? ClientTable(C) : NULL;

            if (Next == NULL) {
                return NULL;
            }
            *Entry = C->Tables[C->TableCount - 1].Phys | PTE_VALID_TABLE;
        }
        Table = NULL;
        for (i = 0; i < C->TableCount; i++) {
            if (C->Tables[i].Phys == (*Entry & PTE_ADDR)) {
                Table = C->Tables[i].Va;
                break;
            }
        }
        if (Table == NULL) {
            return NULL;
        }
    }
    return &Table[(Va >> 12) & 511];
}

static BOOLEAN ClientMake(PGPU_CLIENT C)
{
    if (!C->Made) {
        C->Root = ClientTable(C);
        C->Level1 = C->Root ? ClientTable(C) : NULL;
        if (C->Level1 == NULL) {
            /* nothing kept: the next try starts from no tables again */
            while (C->TableCount != 0) {
                C->TableCount--;
                MmFreeContiguousMemorySpecifyCache((PVOID)C->Tables[C->TableCount].Va, GPU_PAGE, MmNonCached);
            }
            C->Root = NULL;
            return FALSE;
        }
        C->Root[0] = C->Tables[1].Phys | PTE_VALID_TABLE;
        C->Made = TRUE;
        gClients++;
    }
    return TRUE;
}

/* AS1 at a client's tables (NULL: the driver's own). Ctx->Lock held, the GPU kept. */
static BOOLEAN ClientBind(PDEVICE_CONTEXT Ctx, PGPU_CLIENT C, BOOLEAN Again)
{
    BOOLEAN Ok;

    if (gBound == C && !Again) {
        return TRUE;
    }
    if (C != NULL) {
        ULONG64 *Ours = TableAt(gLevel1[0] & PTE_ADDR);     /* the driver's level 1 */

        if (Ours == NULL) {
            return FALSE;
        }
        C->Level1[0] = Ours[0];
    }
    __dsb(_ARM64_BARRIER_SY);
    Ok = AsProgram(Ctx, AS1, C != NULL ? C->Root : gLevel1);
    gBound = C;
    gBinds++;
    return Ok;
}

static VOID BoRelease(GPU_BO *B)
{
    if (B->UserVa != NULL) {
        MmUnmapLockedPages(B->UserVa, B->Mdl);
    }
    if (B->KernelVa != NULL) {
        MmUnmapLockedPages(B->KernelVa, B->Mdl);
    }
    if (B->Mdl != NULL) {
        MmFreePagesFromMdl(B->Mdl);
        ExFreePool(B->Mdl);
    }
    RtlZeroMemory(B, sizeof(*B));
}

/* The lowest free address for a new buffer object: each at a 2 MiB boundary and owning whole 2 MiB steps, so a
 * freed object's addresses (and the tables under them) serve the next one. */
static ULONG64 ClientVa(const GPU_CLIENT *C, ULONG Bytes)
{
    ULONG64 Span = ((ULONG64)Bytes + 0x1fffff) & ~0x1fffffULL, Va = W64GPU_CLIENT_VA;
    ULONG i;

    for (i = 0; i < W64GPU_BOS_MOST; i++) {
        const GPU_BO *B = &C->Bos[i];
        ULONG64 End;

        if (!BO_USED(B) || B->Bytes == 0) {
            continue;
        }
        End = B->GpuVa + (((ULONG64)B->Bytes + 0x1fffff) & ~0x1fffffULL);
        if (Va < End && B->GpuVa < Va + Span) {
            Va = End;
            i = (ULONG)-1;              /* again from the first */
        }
    }
    return Va;
}

/* a buffer object: pages, the client's GPU mapping, the caller's mapping (in the caller's process) */
static NTSTATUS BoCreate(PDEVICE_CONTEXT Ctx, PGPU_CLIENT C, const W64GPU_BO_CREATE *In, W64GPU_BO *Out)
{
    PHYSICAL_ADDRESS Lo, Hi, Skip;
    ULONG Bytes = (In->Bytes + GPU_PAGE - 1) & ~(GPU_PAGE - 1), i, Slot;
    PPFN_NUMBER Pfn;
    GPU_BO *B;

    UNREFERENCED_PARAMETER(Ctx);
    if (!ClientMake(C)) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    for (Slot = 0; Slot < W64GPU_BOS_MOST && BO_USED(&C->Bos[Slot]); Slot++) {
    }
    if (Slot == W64GPU_BOS_MOST || C->Bytes + Bytes > W64GPU_CLIENT_MOST) {
        return STATUS_QUOTA_EXCEEDED;
    }
    B = &C->Bos[Slot];
    Lo.QuadPart = 0;
    Hi.QuadPart = 0xffffffffffLL;
    Skip.QuadPart = 0;
    B->Mdl = MmAllocatePagesForMdlEx(Lo, Hi, Skip, Bytes, (In->Flags & BO_CACHED) ? MmCached : MmWriteCombined,
                                     MM_ALLOCATE_FULLY_REQUIRED);
    if (B->Mdl == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    if (MmGetMdlByteCount(B->Mdl) != Bytes) {
        BoRelease(B);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    if (!(In->Flags & BO_KERNEL)) {
        __try {
            B->UserVa = MmMapLockedPagesSpecifyCache(B->Mdl, UserMode, MmWriteCombined, NULL, FALSE,
                                                     NormalPagePriority | MdlMappingNoExecute);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            B->UserVa = NULL;
        }
        if (B->UserVa == NULL) {
            BoRelease(B);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    } else if (In->Flags & BO_KMAP) {
        B->KernelVa = MmMapLockedPagesSpecifyCache(B->Mdl, KernelMode, (In->Flags & BO_CACHED) ? MmCached :
                                                   MmWriteCombined, NULL, FALSE,
                                                   NormalPagePriority | MdlMappingNoExecute);
        if (B->KernelVa == NULL) {
            BoRelease(B);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        if (In->Flags & BO_CACHED) {
            Woa64GpuCacheClean(B->KernelVa, Bytes);     /* (its zeroes in memory, no line of the pages' past) */
        }
    }
    B->GpuVa = ClientVa(C, Bytes);
    B->Bytes = Bytes;
    B->Flags = In->Flags;
    Pfn = MmGetMdlPfnArray(B->Mdl);
    for (i = 0; i < Bytes / GPU_PAGE; i++) {
        volatile ULONG64 *E = ClientEntry(C, B->GpuVa + (ULONG64)i * GPU_PAGE, TRUE);

        if (E == NULL) {
            /* (the pages' entries written so far are cleared here) */
            while (i-- != 0) {
                *ClientEntry(C, B->GpuVa + (ULONG64)i * GPU_PAGE, FALSE) = 0;
            }
            BoRelease(B);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        *E = ((ULONG64)Pfn[i] << 12 & PTE_ADDR) | ((In->Flags & W64GPU_BO_EXECUTE) ? PTE_RO : PTE_RW | PTE_NX) |
             (ULONG64)ATTR_CACHED << 2 | PTE_SH_OS | PTE_AF | PTE_VALID_TABLE;
    }
    __dsb(_ARM64_BARRIER_SY);
    C->Bytes += Bytes;
    gBos++;
    Out->GpuVa = B->GpuVa;
    Out->UserVa = (ULONG64)(ULONG_PTR)B->UserVa;
    Out->Bytes = Bytes;
    Out->Reserved = 0;
    return STATUS_SUCCESS;
}

/* the client's tiler heap (AkIOS' akita_mali_heap_new, after Linux's panthor_heap.c): a context page and Chunks
 * chunks, each at an address that is a multiple of its size (buffer objects are at 2 MiB boundaries), the newest
 * the list's head */
static NTSTATUS HeapCreate(PDEVICE_CONTEXT Ctx, PGPU_CLIENT C, const W64GPU_HEAP_CREATE *In, W64GPU_HEAP *Out)
{
    W64GPU_BO_CREATE Make;
    W64GPU_BO Bo;
    ULONG64 Last = 0;
    NTSTATUS Status;
    ULONG i, Slot;

    if (C->Heap.Chunks != 0) {
        return STATUS_OBJECT_NAME_COLLISION;
    }
    RtlZeroMemory(&Make, sizeof(Make));
    Make.Bytes = GPU_PAGE;
    Make.Flags = BO_KERNEL;
    Status = BoCreate(Ctx, C, &Make, &Bo);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    C->Heap.ContextVa = Bo.GpuVa;
    C->Heap.ChunkBytes = In->ChunkBytes;
    Make.Bytes = In->ChunkBytes;
    for (i = 0; i < In->Chunks; i++) {
        volatile ULONG64 *Header;

        Status = BoCreate(Ctx, C, &Make, &Bo);
        if (!NT_SUCCESS(Status)) {
            break;                                  /* (what was made stays the client's until it closes) */
        }
        for (Slot = 0; C->Bos[Slot].GpuVa != Bo.GpuVa || C->Bos[Slot].Mdl == NULL; Slot++) {
        }
        /* the chunk's header written through a mapping of its first page's */
        Header = (volatile ULONG64 *)MmMapLockedPagesSpecifyCache(C->Bos[Slot].Mdl, KernelMode, MmWriteCombined, NULL,
                                                                  FALSE, NormalPagePriority | MdlMappingNoExecute);
        if (Header == NULL) {
            Status = STATUS_INSUFFICIENT_RESOURCES;
            break;
        }
        Header[0] = Last == 0 ? 0 : (Last & ~0xfffULL) | (In->ChunkBytes >> 12);
        __dsb(_ARM64_BARRIER_SY);
        MmUnmapLockedPages((PVOID)Header, C->Bos[Slot].Mdl);
        Last = Bo.GpuVa;
        C->Heap.Chunks = i + 1;
    }
    if (C->Heap.Chunks == 0) {
        return Status;
    }
    C->Heap.FirstChunkVa = Last;
    if (gBound == C && Ctx->Kept) {
        (void)ClientBind(Ctx, C, TRUE);
    }
    *Out = C->Heap;
    return STATUS_SUCCESS;
}

/* a chunk more for a client's heap: its address | size >> 12 for the firmware, or 0. Ctx->Lock held, the client bound. */
static ULONG64 HeapGrow(PDEVICE_CONTEXT Ctx, PGPU_CLIENT C)
{
    W64GPU_BO_CREATE Make;
    W64GPU_BO Bo;

    if (C->Heap.Chunks == 0 || C->Heap.Chunks >= W64GPU_HEAP_CHUNKS_MOST) {
        return 0;
    }
    RtlZeroMemory(&Make, sizeof(Make));
    Make.Bytes = C->Heap.ChunkBytes;
    Make.Flags = BO_KERNEL;
    if (!NT_SUCCESS(BoCreate(Ctx, C, &Make, &Bo))) {    /* (zeroed pages: the header's next is 0) */
        return 0;
    }
    C->Heap.Chunks++;
    (void)ClientBind(Ctx, C, TRUE);                     /* (the new pages' table entries seen) */
    return (Bo.GpuVa & ~0xfffULL) | (C->Heap.ChunkBytes >> 12);
}

/* a buffer object gone from the GPU's view (its entries cleared, the MMU's walks dropped if the client is the bound
 * one) and from the caller's, its pages given back. Ctx->Lock held; in the process that made it. */
static VOID BoFree(PDEVICE_CONTEXT Ctx, PGPU_CLIENT C, GPU_BO *B)
{
    ULONG i;

    for (i = 0; i < B->Bytes / GPU_PAGE; i++) {
        volatile ULONG64 *E = ClientEntry(C, B->GpuVa + (ULONG64)i * GPU_PAGE, FALSE);

        if (E != NULL) {
            *E = 0;
        }
    }
    __dsb(_ARM64_BARRIER_SY);
    if (gBound == C && Ctx->Kept) {
        (void)ClientBind(Ctx, C, TRUE);
    }
    if (!(B->Flags & BO_IMPORT)) {
        C->Bytes -= B->Bytes;
    }
    BoRelease(B);
}

/* a client's buffer objects and tables freed (AS1 back at the driver's tables if it was the bound one). Ctx->Lock held;
 * a user-mode client's in its own process. */
static VOID ClientFree(PDEVICE_CONTEXT Ctx, PGPU_CLIENT C)
{
    ULONG i;

    if (C->Made) {
        if (gBound == C) {
            if (Ctx->Kept) {
                (void)ClientBind(Ctx, NULL, FALSE);
            }
            gBound = NULL;
        }
        for (i = 0; i < W64GPU_BOS_MOST; i++) {
            if (BO_USED(&C->Bos[i])) {
                BoRelease(&C->Bos[i]);
            }
        }
        while (C->TableCount != 0) {
            C->TableCount--;
            MmFreeContiguousMemorySpecifyCache((PVOID)C->Tables[C->TableCount].Va, GPU_PAGE, MmNonCached);
        }
        C->Made = FALSE;
        C->Bytes = 0;
        RtlZeroMemory(&C->Heap, sizeof(C->Heap));
    }
}

/* a handle closed (EvtFileCleanup, in the closing process): its buffer objects and tables freed */
VOID GpuFileCleanup(WDFFILEOBJECT File)
{
    PDEVICE_CONTEXT Ctx = GetContext(WdfFileObjectGetDevice(File));

    (void)KeWaitForSingleObject(&Ctx->Lock, Executive, KernelMode, FALSE, NULL);
    ClientFree(Ctx, GetClient(File));
    (void)KeReleaseMutex(&Ctx->Lock, FALSE);
}


/*
 * A job on the kept GPU (IOCTL_W64GPU_COMPUTE): the caller's shader into the code region, its push constants after the
 * data buffer's address, its input into the buffer; the stream as step 11's (compute resource, scoreboards, registers,
 * RUN_COMPUTE, WAIT), then the job's number stored into the target page; the group woken as step 11 found it must be.
 * Ctx->Lock held.
 */
static VOID GpuRestart(PDEVICE_CONTEXT Ctx);
static BOOLEAN GpuStream(PDEVICE_CONTEXT Ctx, ULONG64 *Cmd, ULONG N, ULONG Seq, ULONG TimeoutMs, W64GPU_RESULT *Result);
static ULONG64 HeapGrow(PDEVICE_CONTEXT Ctx, struct _GPU_CLIENT *C);

static NTSTATUS GpuJob(PDEVICE_CONTEXT Ctx, const W64GPU_COMPUTE *Job, const UCHAR *Shader, const ULONG64 *Push,
                       const UCHAR *In, UCHAR *Out, W64GPU_RESULT *Result)
{
    ULONG64 Spd, Tsd, Fau, Cmd[48];
    ULONG N = 0, i, R, Seq, Slot;
    volatile ULONG *D;

    RtlZeroMemory(Result, sizeof(*Result));
    if (!Ctx->Kept || Ctx->Broken) {
        return STATUS_DEVICE_NOT_READY;
    }
    if (!ClientBind(Ctx, NULL, FALSE)) {            /* (the driver's own regions, in its own tables) */
        return STATUS_DEVICE_NOT_READY;
    }
    Seq = ++gSeq;
    /* each job its own 256 bytes of the descriptor page (slots 1..15 in turn; step 11 had slot 0): the shader cores
     * keep what they read of a program's descriptors and push constants, as panvk gives every job fresh ones */
    Slot = 1 + (Seq - 1) % 15;
    D = gDesc + Slot * 0x40;
    Spd = DESC_VA + Slot * 0x100;
    Tsd = Spd + 0x40;
    Fau = Spd + 0x80;
    for (i = 0; i < Job->ShaderBytes; i++) {
        gCode[i] = Shader[i];
    }
    for (; i < W64GPU_SHADER_MOST && i < ((Job->ShaderBytes + 127) & ~127u); i++) {
        gCode[i] = 0;
    }
    for (i = 0; i < 0x100 / 4; i++) {
        D[i] = 0;
    }
    D[0] = 8 | 1 << 4;                              /* shader program: type shader, stage compute ... */
    if (Job->WorkRegisters != 0 && Job->WorkRegisters <= 32) {
        D[0] |= 2u << 30;                           /* ... register allocation: 32 a thread (0: 64) */
    }
    D[1] = Job->Preload;                            /* preloaded registers r48..r63 (r110: without it a shader
                                                     * reading its invocation id in r60 stored anywhere and hung) */
    D[2] = (ULONG)CODE_VA;
    D[3] = (ULONG)(CODE_VA >> 32);
    D[0x40 / 4 + 1] = 31;                           /* local storage: no workgroup memory */
    D[0x80 / 4] = (ULONG)DATA_VA;                   /* push constant 0: the data buffer */
    D[0x80 / 4 + 1] = (ULONG)(DATA_VA >> 32);
    for (i = 0; i < Job->PushQwords; i++) {
        D[0x88 / 4 + 2 * i] = (ULONG)Push[i];
        D[0x88 / 4 + 2 * i + 1] = (ULONG)(Push[i] >> 32);
    }
    gTarget[4] = 0x77777777;                        /* (step 11's shader word: a job storing there used old push
                                                     * constants -- traced at the end) */
    R = Job->InBytes > Job->OutBytes ? Job->InBytes : Job->OutBytes;
    for (i = 0; i < Job->InBytes; i++) {
        gData[i] = In[i];
    }
    for (; i < R; i++) {
        gData[i] = 0;
    }

    Cmd[N++] = 34ULL << 56 | 1;                                     /* REQ_RESOURCE compute */
    if (gTestHang) {
        /* (self-test) a stream that never ends: SYNC_WAIT32 until the word at the target's 0x60 is greater than 0
         * (Mesa's v11 genxml layout), and nothing ever writes it */
        gTarget[0x60 / 4] = 0;
        gTarget[0x60 / 4 + 1] = 0;
        Cmd[N++] = 1ULL << 56 | 0ULL << 48 | (TARGET_VA + 0x60);
        Cmd[N++] = 2ULL << 56 | 4ULL << 48 | 0;
        Cmd[N++] = 39ULL << 56 | 0ULL << 40 | 4ULL << 32 | 1ULL << 28;
    }
    Cmd[N++] = 28ULL << 56 | 0ULL << 32 | 3;                        /* SB_SEL_ENDPOINT 3 */
    Cmd[N++] = 28ULL << 56 | 9ULL << 32 | 0x8;                      /* SB_MASK_WAIT 0x8 */
    Cmd[N++] = 28ULL << 56 | 1ULL << 32 | 0;                        /* SB_SEL_OTHER 0 */
    Cmd[N++] = 28ULL << 56 | 2ULL << 32 | 1;                        /* SB_SEL_DEFERRED 1 */
    Cmd[N++] = 28ULL << 56 | 8ULL << 32 | 0xf0;                     /* SB_MASK_STREAM 0xf0 */
    Cmd[N++] = 2ULL << 56 | 62ULL << 48 | 0;                        /* iteration trace ids */
    Cmd[N++] = 2ULL << 56 | 63ULL << 48 | 0;
    Cmd[N++] = 1ULL << 56 | 16ULL << 48 | Spd;                      /* r16:r17 the shader program */
    Cmd[N++] = 1ULL << 56 | 24ULL << 48 | Tsd;                      /* r24:r25 the local storage */
    Cmd[N++] = 1ULL << 56 | 8ULL << 48 | Fau;                       /* r8:r9 the push constants ... */
    Cmd[N++] = 2ULL << 56 | 9ULL << 48 | (ULONG)(Fau >> 32) | (1u + Job->PushQwords) << 24;   /* ... how many */
    Cmd[N++] = 1ULL << 56 | 0ULL << 48 | 0;                         /* r0:r1 no resource table */
    Cmd[N++] = 2ULL << 56 | 32ULL << 48 | 0;                        /* global attribute offset */
    Cmd[N++] = 2ULL << 56 | 33ULL << 48 | 0;                        /* workgroup size 1x1x1 */
    for (R = 34; R <= 36; R++) {
        Cmd[N++] = 2ULL << 56 | (ULONG64)R << 48 | 0;               /* job offset */
    }
    for (R = 0; R < 3; R++) {
        Cmd[N++] = 2ULL << 56 | (ULONG64)(37 + R) << 48 | Job->Groups[R];   /* job size: workgroups */
    }
    Cmd[N++] = 4ULL << 56 | 1;                                      /* RUN_COMPUTE */
    Cmd[N++] = 3ULL << 56 | 0xffffULL << 16;                        /* WAIT on every scoreboard */
    if (!GpuStream(Ctx, Cmd, N, Seq, Job->TimeoutMs, Result)) {
        return STATUS_SUCCESS;                      /* (the result says it) */
    }
    {
        /* (diagnostic, self-test only) the data's first word as the sequence number was seen, and up to 3 ms later,
         * flushed: does the shader's store come after the queue's? (r98: it did, by up to 100 us, until the stream
         * flushed the caches itself.) Traced when it changed, or when it is still the input */
        ULONG First = *(volatile ULONG *)gData, Late = First, Us = 0;

        for (; gSelfTest && Us < 3000 && Job->InBytes >= 4 && Late == *(const ULONG *)In; Us += 100) {
            KeStallExecutionProcessor(100);
            (void)FlushGpu(Ctx);
            Late = *(volatile ULONG *)gData;
        }
        if (gSelfTest && (Late != First || (Job->InBytes >= 4 && Late == *(const ULONG *)In))) {
            gCsgIn[CSG_REQ / 4] = (gCsgIn[CSG_REQ / 4] & ~CSG_REQ_STATUS_UPDATE) |
                                  ((gCsgOut[CSG_ACK / 4] ^ CSG_REQ_STATUS_UPDATE) & CSG_REQ_STATUS_UPDATE);
            gGlbIn[GLB_DB_REQ / 4] = gGlbOut[GLB_DB_ACK / 4] ^ 1u;
            RingDoorbell(gDoorbell);
            (void)Acked(&gCsgIn[CSG_REQ / 4], &gCsgOut[CSG_ACK / 4], CSG_REQ_STATUS_UPDATE, 20);
            TRACE("GJLT", PACK(Seq, Us), PACK(First, Late));
            TRACE("GJLS", PACK(gCsgIn[CSG_REQ / 4], gCsgOut[CSG_ACK / 4]),
                  PACK(gCsgOut[CSG_EP_CURRENT / 4], (ULONG)Rd64(Ctx, SHADER_READY)));
        }
    }
    for (i = 0; i < Job->OutBytes; i++) {
        Out[i] = gData[i];
    }
    return STATUS_SUCCESS;
}

/*
 * A stream given to the queue and waited for: Cmd[0..N) (room for 12 more) followed by the caches' flush and the
 * job's number, padded to a ring line; the group woken; the wait for the number. FALSE: it did not come in TimeoutMs
 * (the GPU was restarted). Ctx->Lock held.
 */
static BOOLEAN GpuStream(PDEVICE_CONTEXT Ctx, ULONG64 *Cmd, ULONG N, ULONG Seq, ULONG TimeoutMs, W64GPU_RESULT *Result)
{
    volatile ULONG *SeqWord = gTarget + SEQ_OFF / 4;
    LARGE_INTEGER Freq, T0, T1;
    ULONG i, Mmu = 0, Fatal = 0, Events;

    SeqWord[0] = SeqWord[1] = SeqWord[2] = SeqWord[3] = 0;     /* the sync object: a 64-bit number, an error word */
    Wr(Ctx, MMU_IRQ_CLEAR, 0xffffffff);
    /* the shader cores' stores cleaned out of the LSC and L2 before the number is stored (panvk's way: MOVE32 a
     * flush id register 0; FLUSH_CACHE2 L2 clean, LSC clean, signalling scoreboard 4, one of the stream's; WAIT on
     * it; Mesa's v11 genxml layout) -- without it the number came first and the shader's word up to 100 us later */
    Cmd[N++] = 2ULL << 56 | 90ULL << 48 | 0;                        /* MOVE32 r90 <- 0 (flush id) */
    Cmd[N++] = 36ULL << 56 | 4ULL << 48 | 90ULL << 40 | 0ULL << 16 | 0ULL << 8 | 1ULL << 4 | 1;   /* FLUSH_CACHE2 */
    Cmd[N++] = 3ULL << 56 | 0x10ULL << 16;                          /* WAIT on scoreboard 4 */
    /* the job's number: SYNC_ADD64 [r92] += r94, scope CSG, on the zeroed sync object at the target's 0x40 (Mesa's
     * v11 genxml layout, as AkIOS ends a submission) -- the firmware's SYNC_UPDATE event, the JOB interrupt */
    Cmd[N++] = 1ULL << 56 | 92ULL << 48 | (TARGET_VA + SEQ_OFF);
    Cmd[N++] = 1ULL << 56 | 94ULL << 48 | Seq;
    Cmd[N++] = 51ULL << 56 | 92ULL << 40 | 94ULL << 32 | 2ULL << 1;
    while ((gRingUsed + N * 8) & 63) {
        Cmd[N++] = 0;                                               /* NOPs to the end of a 64-byte line */
    }
    for (i = 0; i < N; i++) {
        *(volatile ULONG64 *)((volatile UCHAR *)gRing + ((gRingUsed + i * 8) & (RING_SIZE - 1))) = Cmd[i];
    }
    gRingUsed += N * 8;
    __dsb(_ARM64_BARRIER_SY);
    gUserIn[CS_INSERT / 4] = (ULONG)gRingUsed;
    gUserIn[CS_INSERT / 4 + 1] = (ULONG)(gRingUsed >> 32);
    (void)FlushGpu(Ctx);
    /* (the last job's events acked: idle and sync update in CSG_REQ set to the ACK's, so the next raise the interrupt) */
    gCsgIn[CSG_REQ / 4] = (gCsgIn[CSG_REQ / 4] & ~(CSG_REQ_IDLE | CSG_REQ_SYNC_UPDATE)) |
                          (gCsgOut[CSG_ACK / 4] & (CSG_REQ_IDLE | CSG_REQ_SYNC_UPDATE));
    gCsgIn[CSG_REQ / 4] = (gCsgIn[CSG_REQ / 4] & ~CSG_REQ_EP_CFG) |
                          ((gCsgOut[CSG_ACK / 4] ^ CSG_REQ_EP_CFG) & CSG_REQ_EP_CFG);
    gCsgIn[CSG_IRQ_ACK / 4] = gCsgOut[CSG_IRQ_REQ / 4];
    gCsgIn[CSG_DB_REQ / 4] = gCsgOut[CSG_DB_ACK / 4] ^ 1u;
    Wr(Ctx, JOB_IRQ_CLEAR, 0xffffffff);
    KeClearEvent(&Ctx->JobEvent);
    gGlbIn[GLB_DB_REQ / 4] = gGlbOut[GLB_DB_ACK / 4] ^ 1u;
    T0 = KeQueryPerformanceCounter(&Freq);
    RingDoorbell(gDoorbell);
    RingDoorbell(gUserDoorbell);
    for (;;) {
        (void)FlushGpu(Ctx);
        T1 = KeQueryPerformanceCounter(NULL);
        if (*SeqWord == Seq) {
            break;
        }
        /* the job's address space faulted (page fault: bit 1; bus fault: bit 17 -- AS1's), or its stream stopped
         * with a fatal error: it will not finish */
        Mmu = Rd(Ctx, MMU_IRQ_RAWSTAT) & 0x00020002;
        if (Mmu != 0 && (Rd(Ctx, AS1 + AS_FAULTSTATUS) & 0xff) == 0) {
            /* (r115: the bit came up with no fault recorded, 0.3 ms after a heap chunk was mapped and the address
             * space programmed again under the running pass: not a fault -- cleared, the wait goes on) */
            if (gMmuNoFault++ < 4) {
                TRACE("GMNF", PACK(Seq, Mmu), Rd64(Ctx, AS1 + AS_FAULTADDRESS));
            }
            Wr(Ctx, MMU_IRQ_CLEAR, Mmu);
            Mmu = 0;
        }
        Events = gCsIn[CS_REQ / 4] ^ gCsOut[CS_ACK / 4];
        Fatal = (Events & CS_EVENT_FATAL) ? gCsOut[CS_FATAL / 4] | 0x80000000 : 0;
        if (Mmu != 0 || Fatal != 0) {
            break;
        }
        if (Events & CS_EVENT_FAULT) {
            /* a fault the stream goes on after: noted in the result, acknowledged */
            Result->Fault = gCsOut[CS_FAULT / 4];
            gCsIn[CS_REQ / 4] = (gCsIn[CS_REQ / 4] & ~CS_EVENT_FAULT) | (gCsOut[CS_ACK / 4] & CS_EVENT_FAULT);
            gCsgIn[CSG_DB_REQ / 4] = gCsgOut[CSG_DB_ACK / 4] ^ 1u;
            gGlbIn[GLB_DB_REQ / 4] = gGlbOut[GLB_DB_ACK / 4] ^ 1u;
            RingDoorbell(gDoorbell);
        }
        if (Events & CS_EVENT_TILER_OOM) {
            /* the pass's tiler heap ran out and the queue waits: a chunk more for the bound client's heap (AkIOS'
             * tiler_oom, after Linux's panthor), told in the queue's input block; the doorbell request toggled
             * from the firmware's ACK as it is now. With none to give the queue is left waiting (the timeout) */
            ULONG64 HeapVa = gCsOut[CS_HEAP_ADDRESS / 4] | (ULONG64)gCsOut[CS_HEAP_ADDRESS / 4 + 1] << 32;
            ULONG64 Chunk = gBound != NULL && gBound->Heap.ContextVa == HeapVa ? HeapGrow(Ctx, gBound) : 0;

            if (gHeapGrows < 4 || Chunk == 0) {
                TRACE("GHPG", HeapVa, Chunk);
            }
            if (Chunk != 0) {
                gHeapGrows++;
                gCsIn[CS_HEAP_START / 4] = (ULONG)Chunk;
                gCsIn[CS_HEAP_START / 4 + 1] = (ULONG)(Chunk >> 32);
                gCsIn[CS_HEAP_END / 4] = (ULONG)Chunk;
                gCsIn[CS_HEAP_END / 4 + 1] = (ULONG)(Chunk >> 32);
                gCsIn[CS_REQ / 4] = (gCsIn[CS_REQ / 4] & ~CS_EVENT_TILER_OOM) | (gCsOut[CS_ACK / 4] & CS_EVENT_TILER_OOM);
                __dsb(_ARM64_BARRIER_SY);
                (void)FlushGpu(Ctx);
                gCsgIn[CSG_DB_REQ / 4] = gCsgOut[CSG_DB_ACK / 4] ^ 1u;
                gCsgIn[CSG_IRQ_ACK / 4] = gCsgOut[CSG_IRQ_REQ / 4];
                gGlbIn[GLB_DB_REQ / 4] = gGlbOut[GLB_DB_ACK / 4] ^ 1u;
                RingDoorbell(gDoorbell);
                RingDoorbell(gUserDoorbell);
            } else {
                TimeoutMs = TimeoutMs > 50 ? 50 : TimeoutMs;    /* (nothing more will come of it) */
            }
        }
        if ((ULONG64)(T1.QuadPart - T0.QuadPart) * 1000 / (ULONG64)Freq.QuadPart >= TimeoutMs) {
            break;
        }
        if (Ctx->IrqOn && (ULONG64)(T1.QuadPart - T0.QuadPart) * 1000000 / (ULONG64)Freq.QuadPart >= 500) {
            /* a job not done in its first half millisecond (r103: short ones took 0.6-2.7 ms woken by the interrupt,
             * 0.4 ms polled): asleep until the JOB interrupt (any event of the group's: looked at again), a
             * millisecond at most */
            LARGE_INTEGER Wait;

            Wait.QuadPart = -10000;
            if (KeWaitForSingleObject(&Ctx->JobEvent, Executive, KernelMode, FALSE, &Wait) == STATUS_SUCCESS) {
                Ctx->Woken++;
            } else {
                Ctx->Polled++;
            }
        } else {
            KeStallExecutionProcessor(50);
        }
    }
    Result->Sequence = Seq;
    Result->Microseconds = (ULONG)((ULONG64)(T1.QuadPart - T0.QuadPart) * 1000000 / (ULONG64)Freq.QuadPart);
    Result->Extract = gUserOut[CS_EXTRACT / 4];
    Ctx->Jobs++;
    if (*SeqWord != Seq) {
        /* the job did not finish in its time: whatever holds the stream (a shader that loops, a wait never
         * answered) is not looked for -- the GPU is stopped and brought up again from its reset, as at boot */
        if (Mmu != 0) {
            Result->Status = STATUS_ACCESS_VIOLATION;
            Result->Fault = Rd(Ctx, AS1 + AS_FAULTSTATUS);
            Result->FaultAddress = Rd64(Ctx, AS1 + AS_FAULTADDRESS);
            TRACE("GJMF", PACK(Seq, Result->Fault), Result->FaultAddress);
        } else if (Fatal != 0) {
            Result->Status = STATUS_ILLEGAL_INSTRUCTION;
            Result->Fault = Fatal & 0x7fffffff;
            TRACE("GJFT", PACK(Seq, Fatal), PACK(gCsOut[CS_FAULT / 4], Result->Extract));
        } else {
            Result->Status = STATUS_IO_TIMEOUT;
            TRACE("GJTO", PACK(Seq, Result->Extract), PACK((ULONG)gRingUsed, *SeqWord));
            FwState(Ctx);
        }
        GpuRestart(Ctx);
        return FALSE;
    }
    return TRUE;
}

/* a client's stream (already checked to lie inside one of its buffer objects) called from the ring (CALL: address and
 * length registers; Mesa's genxml), then every scoreboard waited for and the stream's mask as the flush after it
 * needs. Ctx->Lock held. STATUS_DEVICE_NOT_READY: the GPU is not kept (or broken); else R says how the job ended. */
static NTSTATUS ClientCall(PDEVICE_CONTEXT Ctx, PGPU_CLIENT C, ULONG64 StreamVa, ULONG StreamBytes, ULONG TimeoutMs,
                           W64GPU_RESULT *R)
{
    ULONG64 Cmd[24];
    ULONG N = 0;

    if (!Ctx->Kept || Ctx->Broken || !ClientBind(Ctx, C, FALSE)) {
        return STATUS_DEVICE_NOT_READY;
    }
    Cmd[N++] = 1ULL << 56 | 86ULL << 48 | StreamVa;
    Cmd[N++] = 2ULL << 56 | 88ULL << 48 | StreamBytes;
    Cmd[N++] = 32ULL << 56 | 86ULL << 40 | 88ULL << 32;             /* CALL */
    Cmd[N++] = 3ULL << 56 | 0xffffULL << 16;                        /* WAIT on every scoreboard */
    Cmd[N++] = 28ULL << 56 | 8ULL << 32 | 0xf0;                     /* SB_MASK_STREAM 0xf0 */
    (void)GpuStream(Ctx, Cmd, N, ++gSeq, TimeoutMs, R);
    return STATUS_SUCCESS;
}


/* -- the kernel interface (w64csf.h): another driver's address spaces, buffer objects mapped in the kernel -------------- */

static ULONG gKernelVms, gKernelSubmits;

static NTSTATUS KiInfo(PVOID Device, W64GPU_INFO *I)
{
    PDEVICE_CONTEXT Ctx = (PDEVICE_CONTEXT)Device;

    (void)KeWaitForSingleObject(&Ctx->Lock, Executive, KernelMode, FALSE, NULL);
    RtlZeroMemory(I, sizeof(*I));
    I->Version = W64GPU_VERSION;
    I->Ready = Ctx->Kept && !Ctx->Broken;
    I->Jobs = Ctx->Jobs;
    I->Restarts = Ctx->Restarts;
    if (Ctx->Kept) {
        I->GpuId = Rd(Ctx, GPU_ID);
        I->TilerFeatures = Rd(Ctx, 0x0c);
        I->HeapGrows = gHeapGrows;
        I->CsfId = Rd(Ctx, CSF_ID);
        I->GlbVersion = gIface[GLB_VERSION_W];
        I->ShaderPresent = Rd64(Ctx, SHADER_PRESENT);
    }
    (void)KeReleaseMutex(&Ctx->Lock, FALSE);
    return STATUS_SUCCESS;
}

static NTSTATUS KiVmCreate(PVOID Device, W64CSF_VM **Vm)
{
    PGPU_CLIENT C;

    UNREFERENCED_PARAMETER(Device);
    *Vm = NULL;
    C = (PGPU_CLIENT)ExAllocatePool2 (POOL_FLAG_NON_PAGED, sizeof(GPU_CLIENT), POOL_TAG);
    if (C == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(C, sizeof(*C));
    *Vm = (W64CSF_VM *)C;
    gKernelVms++;
    return STATUS_SUCCESS;
}

static VOID KiVmDestroy(PVOID Device, W64CSF_VM *Vm)
{
    PDEVICE_CONTEXT Ctx = (PDEVICE_CONTEXT)Device;

    if (Vm == NULL) {
        return;
    }
    (void)KeWaitForSingleObject(&Ctx->Lock, Executive, KernelMode, FALSE, NULL);
    ClientFree(Ctx, (PGPU_CLIENT)Vm);
    (void)KeReleaseMutex(&Ctx->Lock, FALSE);
    ExFreePoolWithTag(Vm, POOL_TAG);
}

static NTSTATUS KiBoCreate(PVOID Device, W64CSF_VM *Vm, ULONG Bytes, ULONG Flags, W64CSF_BO *Out)
{
    PDEVICE_CONTEXT Ctx = (PDEVICE_CONTEXT)Device;
    PGPU_CLIENT C = (PGPU_CLIENT)Vm;
    W64GPU_BO_CREATE In;
    W64GPU_BO Bo;
    NTSTATUS Status;
    ULONG i;

    RtlZeroMemory(Out, sizeof(*Out));
    if (C == NULL || Bytes == 0 || Bytes > W64CSF_BO_MOST || (Flags & ~(W64CSF_BO_EXECUTE | W64CSF_BO_CACHED)) != 0) {
        return STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(&In, sizeof(In));
    In.Version = W64GPU_VERSION;
    In.Bytes = Bytes;
    In.Flags = (Flags & W64CSF_BO_EXECUTE) | BO_KERNEL | BO_KMAP | ((Flags & W64CSF_BO_CACHED) ? BO_CACHED : 0);
    (void)KeWaitForSingleObject(&Ctx->Lock, Executive, KernelMode, FALSE, NULL);
    Status = BoCreate(Ctx, C, &In, &Bo);
    if (NT_SUCCESS(Status)) {
        for (i = 0; i < W64GPU_BOS_MOST; i++) {
            if (BO_USED(&C->Bos[i]) && C->Bos[i].GpuVa == Bo.GpuVa) {
                Out->GpuVa = Bo.GpuVa;
                Out->Cpu = C->Bos[i].KernelVa;
                Out->Bytes = Bo.Bytes;
                Out->Flags = Flags;
                break;
            }
        }
        if (gBound == C && Ctx->Kept) {
            (void)ClientBind(Ctx, C, TRUE);         /* (the new pages' table entries seen) */
        }
    }
    (void)KeReleaseMutex(&Ctx->Lock, FALSE);
    return Status;
}

static NTSTATUS KiHeapCreate(PVOID Device, W64CSF_VM *Vm, ULONG ChunkBytes, ULONG Chunks, W64GPU_HEAP *Out)
{
    PDEVICE_CONTEXT Ctx = (PDEVICE_CONTEXT)Device;
    W64GPU_HEAP_CREATE In;
    NTSTATUS Status;

    RtlZeroMemory(Out, sizeof(*Out));
    if (Vm == NULL || ChunkBytes < 0x20000 || ChunkBytes > 0x200000 || (ChunkBytes & (ChunkBytes - 1)) != 0 ||
        Chunks == 0 || Chunks > W64GPU_HEAP_CHUNKS_MOST) {
        return STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(&In, sizeof(In));
    In.Version = W64GPU_VERSION;
    In.ChunkBytes = ChunkBytes;
    In.Chunks = Chunks;
    (void)KeWaitForSingleObject(&Ctx->Lock, Executive, KernelMode, FALSE, NULL);
    Status = HeapCreate(Ctx, (PGPU_CLIENT)Vm, &In, Out);
    (void)KeReleaseMutex(&Ctx->Lock, FALSE);
    return Status;
}

static NTSTATUS KiSubmit(PVOID Device, W64CSF_VM *Vm, ULONG64 StreamVa, ULONG StreamBytes, ULONG TimeoutMs,
                         W64GPU_RESULT *R)
{
    PDEVICE_CONTEXT Ctx = (PDEVICE_CONTEXT)Device;
    PGPU_CLIENT C = (PGPU_CLIENT)Vm;
    NTSTATUS Status = STATUS_INVALID_PARAMETER;
    ULONG i;

    RtlZeroMemory(R, sizeof(*R));
    if (C == NULL || StreamBytes == 0 || (StreamBytes & 7) != 0 || StreamBytes > W64GPU_STREAM_MOST ||
        (StreamVa & 7) != 0 || TimeoutMs == 0 || TimeoutMs > 5000) {
        return Status;
    }
    (void)KeWaitForSingleObject(&Ctx->Lock, Executive, KernelMode, FALSE, NULL);
    for (i = 0; i < W64GPU_BOS_MOST; i++) {
        const GPU_BO *B = &C->Bos[i];

        /* (the stream inside one of the caller's own objects: not a heap chunk) */
        if (B->Mdl != NULL && (B->Flags & BO_KMAP) && StreamVa >= B->GpuVa && StreamBytes <= B->Bytes &&
            StreamVa - B->GpuVa <= B->Bytes - StreamBytes) {
            Status = STATUS_SUCCESS;
            break;
        }
    }
    if (NT_SUCCESS(Status)) {
        Status = ClientCall(Ctx, C, StreamVa, StreamBytes, TimeoutMs, R);
        if (gKernelSubmits++ < 8) {
            TRACE("GKSB", PACK(Status, R->Status), PACK(R->Microseconds, R->Fault));
        }
    }
    (void)KeReleaseMutex(&Ctx->Lock, FALSE);
    return Status;
}

/* version 2: pages not ours mapped for the GPU (an allocation's, a carve-out's): a slot, an address, the entries */
static NTSTATUS KiBoImport(PVOID Device, W64CSF_VM *Vm, const PFN_NUMBER *Pfn, ULONG Pages, ULONG Flags,
                           W64CSF_BO *Out)
{
    PDEVICE_CONTEXT Ctx = (PDEVICE_CONTEXT)Device;
    PGPU_CLIENT C = (PGPU_CLIENT)Vm;
    NTSTATUS Status = STATUS_SUCCESS;
    ULONG Slot, i, Bytes;
    GPU_BO *B = NULL;

    RtlZeroMemory(Out, sizeof(*Out));
    if (C == NULL || Pfn == NULL || Pages == 0 || Pages > W64CSF_IMPORT_MOST || (Flags & ~W64CSF_BO_READONLY) != 0) {
        return STATUS_INVALID_PARAMETER;
    }
    for (i = 0; i < Pages; i++) {
        if (Pfn[i] == 0 || ((ULONG64)Pfn[i] << 12 & ~PTE_ADDR) != 0) {
            return STATUS_INVALID_PARAMETER;
        }
    }
    Bytes = Pages * GPU_PAGE;
    (void)KeWaitForSingleObject(&Ctx->Lock, Executive, KernelMode, FALSE, NULL);
    for (Slot = 0; Slot < W64GPU_BOS_MOST && BO_USED(&C->Bos[Slot]); Slot++) {
    }
    if (Slot == W64GPU_BOS_MOST) {
        Status = STATUS_QUOTA_EXCEEDED;
    } else if (!ClientMake(C)) {
        Status = STATUS_INSUFFICIENT_RESOURCES;
    }
    if (NT_SUCCESS(Status)) {
        B = &C->Bos[Slot];
        B->GpuVa = ClientVa(C, Bytes);
        for (i = 0; i < Pages; i++) {
            volatile ULONG64 *E = ClientEntry(C, B->GpuVa + (ULONG64)i * GPU_PAGE, TRUE);

            if (E == NULL) {
                while (i-- != 0) {
                    *ClientEntry(C, B->GpuVa + (ULONG64)i * GPU_PAGE, FALSE) = 0;
                }
                RtlZeroMemory(B, sizeof(*B));
                Status = STATUS_INSUFFICIENT_RESOURCES;
                break;
            }
            *E = ((ULONG64)Pfn[i] << 12 & PTE_ADDR) | ((Flags & W64CSF_BO_READONLY) ? PTE_RO : PTE_RW) | PTE_NX |
                 (ULONG64)ATTR_CACHED << 2 | PTE_SH_OS | PTE_AF | PTE_VALID_TABLE;
        }
    }
    if (NT_SUCCESS(Status) && B != NULL) {
        __dsb(_ARM64_BARRIER_SY);
        B->Bytes = Bytes;
        B->Flags = BO_KERNEL | BO_IMPORT;
        Out->GpuVa = B->GpuVa;
        Out->Bytes = Bytes;
        Out->Flags = Flags;
        if (gBound == C && Ctx->Kept) {
            (void)ClientBind(Ctx, C, TRUE);         /* (the new entries seen) */
        }
    }
    (void)KeReleaseMutex(&Ctx->Lock, FALSE);
    return Status;
}

/* version 2: one of the caller's objects or imports gone (not a heap's) */
static NTSTATUS KiBoFree(PVOID Device, W64CSF_VM *Vm, ULONG64 GpuVa)
{
    PDEVICE_CONTEXT Ctx = (PDEVICE_CONTEXT)Device;
    PGPU_CLIENT C = (PGPU_CLIENT)Vm;
    NTSTATUS Status = STATUS_NOT_FOUND;
    ULONG i;

    if (C == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    (void)KeWaitForSingleObject(&Ctx->Lock, Executive, KernelMode, FALSE, NULL);
    for (i = 0; i < W64GPU_BOS_MOST; i++) {
        GPU_BO *B = &C->Bos[i];

        if (BO_USED(B) && B->GpuVa == GpuVa && (B->Flags & (BO_KMAP | BO_IMPORT)) != 0) {
            BoFree(Ctx, C, B);
            Status = STATUS_SUCCESS;
            break;
        }
    }
    (void)KeReleaseMutex(&Ctx->Lock, FALSE);
    return Status;
}

/* version 2: no lock: the caller's own range */
static VOID KiCacheSync(PVOID Device, PVOID Va, SIZE_T Bytes)
{
    UNREFERENCED_PARAMETER(Device);
    if (Va != NULL && Bytes != 0) {
        Woa64GpuCacheClean(Va, Bytes);
    }
}

/* version 2: the heap as HeapCreate left it -- the context page zeroed, the chunks (grown ones too) one list again,
 * the newest its head. Between jobs only (Ctx->Lock held: no job runs) */
static NTSTATUS KiHeapReset(PVOID Device, W64CSF_VM *Vm, W64GPU_HEAP *Out)
{
    PDEVICE_CONTEXT Ctx = (PDEVICE_CONTEXT)Device;
    PGPU_CLIENT C = (PGPU_CLIENT)Vm;
    NTSTATUS Status = STATUS_SUCCESS;
    ULONG64 Last = 0;
    ULONG i, n = 0, k;

    RtlZeroMemory(Out, sizeof(*Out));
    if (C == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    (void)KeWaitForSingleObject(&Ctx->Lock, Executive, KernelMode, FALSE, NULL);
    if (C->Heap.Chunks == 0) {
        Status = STATUS_NOT_FOUND;
    }
    for (i = 0; NT_SUCCESS(Status) && i < W64GPU_BOS_MOST; i++) {
        GPU_BO *B = &C->Bos[i];
        volatile ULONG64 *P;

        /* the heap's own objects: the driver's (BO_KERNEL alone), the context page and the chunks */
        if (B->Mdl == NULL || B->Flags != BO_KERNEL) {
            continue;
        }
        if (B->GpuVa != C->Heap.ContextVa && B->Bytes != C->Heap.ChunkBytes) {
            continue;
        }
        P = (volatile ULONG64 *)MmMapLockedPagesSpecifyCache(B->Mdl, KernelMode, MmWriteCombined, NULL, FALSE,
                                                             NormalPagePriority | MdlMappingNoExecute);
        if (P == NULL) {
            Status = STATUS_INSUFFICIENT_RESOURCES;
            break;
        }
        if (B->GpuVa == C->Heap.ContextVa) {
            for (k = 0; k < GPU_PAGE / 8; k++) {
                P[k] = 0;
            }
        } else {
            P[0] = Last == 0 ? 0 : (Last & ~0xfffULL) | (C->Heap.ChunkBytes >> 12);
            Last = B->GpuVa;
            n++;
        }
        __dsb(_ARM64_BARRIER_SY);
        MmUnmapLockedPages((PVOID)P, B->Mdl);
    }
    if (NT_SUCCESS(Status)) {
        C->Heap.Chunks = n;
        C->Heap.FirstChunkVa = Last;
        *Out = C->Heap;
        if (n == 0) {
            Status = STATUS_NOT_FOUND;
        }
    }
    (void)KeReleaseMutex(&Ctx->Lock, FALSE);
    return Status;
}

VOID GpuIoctl(WDFQUEUE Queue, WDFREQUEST Request, size_t OutLength, size_t InLength, ULONG Code)
{
    PDEVICE_CONTEXT Ctx = GetContext(WdfIoQueueGetDevice(Queue));
    NTSTATUS Status = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR Info = 0;
    PVOID InBuf = NULL, OutBuf = NULL;

    if (Code == IOCTL_W64GPU_INFO) {
        Status = WdfRequestRetrieveOutputBuffer(Request, sizeof(W64GPU_INFO), &OutBuf, NULL);
        if (NT_SUCCESS(Status)) {
            W64GPU_INFO *I = (W64GPU_INFO *)OutBuf;

            (void)KeWaitForSingleObject(&Ctx->Lock, Executive, KernelMode, FALSE, NULL);
            RtlZeroMemory(I, sizeof(*I));
            I->Version = W64GPU_VERSION;
            I->Ready = Ctx->Kept && !Ctx->Broken;
            I->Jobs = Ctx->Jobs;
            I->Restarts = Ctx->Restarts;
            if (Ctx->Kept) {
                I->GpuId = Rd(Ctx, GPU_ID);
                I->TilerFeatures = Rd(Ctx, 0x0c);
                I->HeapGrows = gHeapGrows;
                I->CsfId = Rd(Ctx, CSF_ID);
                I->GlbVersion = gIface[GLB_VERSION_W];
                I->ShaderPresent = Rd64(Ctx, SHADER_PRESENT);
            }
            (void)KeReleaseMutex(&Ctx->Lock, FALSE);
            Info = sizeof(*I);
        }
    } else if (Code == IOCTL_W64GPU_KERNEL_INTERFACE) {
        /* the table of direct calls, for kernel-mode callers only */
        Status = WdfRequestGetRequestorMode(Request) != KernelMode ? STATUS_ACCESS_DENIED :
                 WdfRequestRetrieveOutputBuffer(Request, sizeof(W64CSF_INTERFACE), &OutBuf, NULL);
        if (NT_SUCCESS(Status)) {
            W64CSF_INTERFACE *I = (W64CSF_INTERFACE *)OutBuf;

            RtlZeroMemory(I, sizeof(*I));
            I->Size = sizeof(*I);
            I->Version = W64CSF_VERSION;
            I->Device = Ctx;
            I->Info = KiInfo;
            I->VmCreate = KiVmCreate;
            I->VmDestroy = KiVmDestroy;
            I->BoCreate = KiBoCreate;
            I->HeapCreate = KiHeapCreate;
            I->Submit = KiSubmit;
            I->BoImport = KiBoImport;
            I->BoFree = KiBoFree;
            I->CacheSync = KiCacheSync;
            I->HeapReset = KiHeapReset;
            Info = sizeof(*I);
            TRACE("GKIF", (ULONG)(ULONG_PTR)PsGetCurrentProcessId(), 0);
        }
    } else if (Code == IOCTL_W64GPU_COMPUTE) {
        const W64GPU_COMPUTE *J;

        Status = WdfRequestRetrieveInputBuffer(Request, sizeof(W64GPU_COMPUTE), &InBuf, NULL);
        if (NT_SUCCESS(Status)) {
            J = (const W64GPU_COMPUTE *)InBuf;
            if (J->Version != W64GPU_VERSION || J->ShaderBytes == 0 || J->ShaderBytes > W64GPU_SHADER_MOST ||
                J->PushQwords > W64GPU_PUSH_MOST || J->InBytes > W64GPU_DATA_MOST || J->OutBytes > W64GPU_DATA_MOST ||
                J->Groups[0] == 0 || J->Groups[1] == 0 || J->Groups[2] == 0 || J->Groups[0] > W64GPU_GROUPS_MOST ||
                J->Groups[1] > W64GPU_GROUPS_MOST || J->Groups[2] > W64GPU_GROUPS_MOST || J->TimeoutMs == 0 ||
                J->TimeoutMs > 5000 || J->Preload > 0xffff || J->WorkRegisters > 64 ||
                InLength < sizeof(*J) + J->ShaderBytes + J->PushQwords * 8ULL + J->InBytes ||
                OutLength < sizeof(W64GPU_RESULT) + (ULONG64)J->OutBytes) {
                Status = STATUS_INVALID_PARAMETER;
            } else {
                /* (METHOD_BUFFERED: one system buffer for both: the input copied out before the output is written) */
                W64GPU_COMPUTE Copy = *J;
                UCHAR *Shader = (UCHAR *)ExAllocatePool2 (POOL_FLAG_NON_PAGED, Copy.ShaderBytes +
                                                               Copy.PushQwords * 8 + Copy.InBytes + 8, POOL_TAG);

                Status = WdfRequestRetrieveOutputBuffer(Request, sizeof(W64GPU_RESULT) + Copy.OutBytes, &OutBuf, NULL);
                if (Shader == NULL) {
                    Status = STATUS_INSUFFICIENT_RESOURCES;
                }
                if (NT_SUCCESS(Status)) {
                    ULONG64 *Push = (ULONG64 *)(Shader + ((Copy.ShaderBytes + 7) & ~7u));

                    RtlCopyMemory(Shader, J + 1, Copy.ShaderBytes);
                    RtlCopyMemory(Push, (const UCHAR *)(J + 1) + Copy.ShaderBytes, Copy.PushQwords * 8 + Copy.InBytes);
                    (void)KeWaitForSingleObject(&Ctx->Lock, Executive, KernelMode, FALSE, NULL);
                    Status = GpuJob(Ctx, &Copy, Shader, Push, (UCHAR *)(Push + Copy.PushQwords),
                                    (UCHAR *)OutBuf + sizeof(W64GPU_RESULT), (W64GPU_RESULT *)OutBuf);
                    if (WdfRequestGetRequestorMode(Request) == UserMode) {
                        /* a user-mode client's job: counted, the first six traced (process, status, time, word 0) */
                        const W64GPU_RESULT *R = (const W64GPU_RESULT *)OutBuf;

                        if (Ctx->UserJobs++ < 6) {
                            TRACE("GIOU", PACK((ULONG)(ULONG_PTR)PsGetCurrentProcessId(), Status | R->Status),
                                  PACK(R->Microseconds, Copy.OutBytes >= 4 ? *(const ULONG *)(R + 1) : 0));
                        }
                    }
                    (void)KeReleaseMutex(&Ctx->Lock, FALSE);
                    if (NT_SUCCESS(Status)) {
                        Info = sizeof(W64GPU_RESULT) + Copy.OutBytes;
                    }
                }
                if (Shader != NULL) {
                    ExFreePoolWithTag(Shader, POOL_TAG);
                }
            }
        }
    }
    WdfRequestCompleteWithInformation(Request, Status, Info);
}

/* the clients' requests, in the caller's own thread (a buffer object is mapped into its process): the others go to
 * the queue */
VOID GpuInCallerContext(WDFDEVICE Device, WDFREQUEST Request)
{
    PDEVICE_CONTEXT Ctx = GetContext(Device);
    WDF_REQUEST_PARAMETERS P;
    NTSTATUS Status;
    ULONG_PTR Info = 0;
    PVOID InBuf = NULL, OutBuf = NULL;
    PGPU_CLIENT C;
    ULONG Code, i;

    WDF_REQUEST_PARAMETERS_INIT(&P);
    WdfRequestGetParameters(Request, &P);
    Code = P.Type == WdfRequestTypeDeviceControl ? P.Parameters.DeviceIoControl.IoControlCode : 0;
    if (Code != IOCTL_W64GPU_BO_CREATE && Code != IOCTL_W64GPU_BO_FREE && Code != IOCTL_W64GPU_SUBMIT &&
        Code != IOCTL_W64GPU_HEAP) {
        Status = WdfDeviceEnqueueRequest(Device, Request);
        if (!NT_SUCCESS(Status)) {
            WdfRequestComplete(Request, Status);
        }
        return;
    }
    C = GetClient(WdfRequestGetFileObject(Request));
    if (WdfRequestGetRequestorMode(Request) != UserMode) {
        Status = STATUS_NOT_SUPPORTED;              /* (a buffer object is a user-mode mapping) */
    } else if (Code == IOCTL_W64GPU_BO_CREATE) {
        Status = WdfRequestRetrieveInputBuffer(Request, sizeof(W64GPU_BO_CREATE), &InBuf, NULL);
        if (NT_SUCCESS(Status)) {
            Status = WdfRequestRetrieveOutputBuffer(Request, sizeof(W64GPU_BO), &OutBuf, NULL);
        }
        if (NT_SUCCESS(Status)) {
            W64GPU_BO_CREATE In = *(const W64GPU_BO_CREATE *)InBuf;

            if (In.Version != W64GPU_VERSION || In.Bytes == 0 || In.Bytes > W64GPU_BO_MOST ||
                (In.Flags & ~W64GPU_BO_EXECUTE) != 0) {
                Status = STATUS_INVALID_PARAMETER;
            } else {
                (void)KeWaitForSingleObject(&Ctx->Lock, Executive, KernelMode, FALSE, NULL);
                Status = BoCreate(Ctx, C, &In, (W64GPU_BO *)OutBuf);
                (void)KeReleaseMutex(&Ctx->Lock, FALSE);
                if (NT_SUCCESS(Status)) {
                    Info = sizeof(W64GPU_BO);
                }
            }
        }
    } else if (Code == IOCTL_W64GPU_HEAP) {
        Status = WdfRequestRetrieveInputBuffer(Request, sizeof(W64GPU_HEAP_CREATE), &InBuf, NULL);
        if (NT_SUCCESS(Status)) {
            Status = WdfRequestRetrieveOutputBuffer(Request, sizeof(W64GPU_HEAP), &OutBuf, NULL);
        }
        if (NT_SUCCESS(Status)) {
            W64GPU_HEAP_CREATE In = *(const W64GPU_HEAP_CREATE *)InBuf;

            if (In.Version != W64GPU_VERSION || In.ChunkBytes < 0x20000 || In.ChunkBytes > 0x200000 ||
                (In.ChunkBytes & (In.ChunkBytes - 1)) != 0 || In.Chunks == 0 || In.Chunks > W64GPU_HEAP_CHUNKS_MOST) {
                Status = STATUS_INVALID_PARAMETER;
            } else {
                (void)KeWaitForSingleObject(&Ctx->Lock, Executive, KernelMode, FALSE, NULL);
                Status = HeapCreate(Ctx, C, &In, (W64GPU_HEAP *)OutBuf);
                (void)KeReleaseMutex(&Ctx->Lock, FALSE);
                if (NT_SUCCESS(Status)) {
                    Info = sizeof(W64GPU_HEAP);
                }
            }
        }
    } else if (Code == IOCTL_W64GPU_BO_FREE) {
        Status = WdfRequestRetrieveInputBuffer(Request, sizeof(W64GPU_BO_FREE), &InBuf, NULL);
        if (NT_SUCCESS(Status)) {
            ULONG64 Va = ((const W64GPU_BO_FREE *)InBuf)->GpuVa;

            Status = STATUS_NOT_FOUND;
            (void)KeWaitForSingleObject(&Ctx->Lock, Executive, KernelMode, FALSE, NULL);
            for (i = 0; i < W64GPU_BOS_MOST; i++) {
                if (C->Bos[i].Mdl != NULL && C->Bos[i].GpuVa == Va && !(C->Bos[i].Flags & BO_KERNEL)) {
                    BoFree(Ctx, C, &C->Bos[i]);
                    Status = STATUS_SUCCESS;
                    break;
                }
            }
            (void)KeReleaseMutex(&Ctx->Lock, FALSE);
        }
    } else {
        Status = WdfRequestRetrieveInputBuffer(Request, sizeof(W64GPU_SUBMIT), &InBuf, NULL);
        if (NT_SUCCESS(Status)) {
            Status = WdfRequestRetrieveOutputBuffer(Request, sizeof(W64GPU_RESULT), &OutBuf, NULL);
        }
        if (NT_SUCCESS(Status)) {
            W64GPU_SUBMIT In = *(const W64GPU_SUBMIT *)InBuf;
            W64GPU_RESULT *R = (W64GPU_RESULT *)OutBuf;

            Status = STATUS_INVALID_PARAMETER;
            (void)KeWaitForSingleObject(&Ctx->Lock, Executive, KernelMode, FALSE, NULL);
            for (i = 0; i < W64GPU_BOS_MOST && In.Version == W64GPU_VERSION && In.StreamBytes != 0 &&
                        (In.StreamBytes & 7) == 0 && In.StreamBytes <= W64GPU_STREAM_MOST && (In.StreamVa & 7) == 0 &&
                        In.TimeoutMs != 0 && In.TimeoutMs <= 5000; i++) {
                if (C->Bos[i].Mdl != NULL && !(C->Bos[i].Flags & BO_KERNEL) && In.StreamVa >= C->Bos[i].GpuVa &&
                    In.StreamBytes <= C->Bos[i].Bytes && In.StreamVa - C->Bos[i].GpuVa <= C->Bos[i].Bytes - In.StreamBytes) {
                    Status = STATUS_SUCCESS;
                    break;
                }
            }
            RtlZeroMemory(R, sizeof(*R));
            if (NT_SUCCESS(Status)) {
                Status = ClientCall(Ctx, C, In.StreamVa, In.StreamBytes, In.TimeoutMs, R);
            }
            if (NT_SUCCESS(Status)) {
                if (gSubmits++ < 12) {
                    TRACE("GSUB", PACK((ULONG)(ULONG_PTR)PsGetCurrentProcessId(), R->Status),
                          PACK(R->Microseconds, gBinds));
                }
                Info = sizeof(*R);
            }
            (void)KeReleaseMutex(&Ctx->Lock, FALSE);
        }
    }
    WdfRequestCompleteWithInformation(Request, Status, Info);
}

/* the driver's own test of \\.\Woa64Gpu (Parameters\SelfTest): INFO, then the step-11 shader as a job three times
 * (one workgroup, then 4x2x1, then one again), each traced: GIO0 info, GIO1..3 status | sequence, microseconds |
 * the data buffer's first word */
static VOID GpuSelfTest(PDEVICE_CONTEXT Ctx)
{
    static const UCHAR Shader[32] = {
        0x80, 0x00, 0x00, 0x00, 0x00, 0xc2, 0x91, 0x00, 0x81, 0x00, 0x00, 0x00, 0x00, 0xc3, 0x91, 0x00,
        0xc0, 0x0d, 0xf0, 0x0d, 0x60, 0xc0, 0x10, 0x01, 0x42, 0x00, 0x00, 0x18, 0x02, 0x40, 0x61, 0x78,
    };
    UNICODE_STRING Name;
    OBJECT_ATTRIBUTES Oa;
    IO_STATUS_BLOCK Io;
    HANDLE File;
    NTSTATUS Status;
    W64GPU_INFO Info;
    UCHAR In[sizeof(W64GPU_COMPUTE) + sizeof(Shader) + 8];
    UCHAR Out[sizeof(W64GPU_RESULT) + 16];
    W64GPU_COMPUTE *J = (W64GPU_COMPUTE *)In;
    W64GPU_RESULT *Res = (W64GPU_RESULT *)Out;
    ULONG Run, Good = 0, Bad = 0, Slowest = 0, After = 0;
    static const ULONG Groups[3][3] = { { 1, 1, 1 }, { 4, 2, 1 }, { 16, 1, 1 } };

    RtlInitUnicodeString(&Name, L"\\??\\Woa64Gpu");
    InitializeObjectAttributes(&Oa, &Name, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    Status = ZwCreateFile(&File, GENERIC_READ | GENERIC_WRITE | SYNCHRONIZE, &Oa, &Io, NULL, 0, 0, FILE_OPEN,
                          FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
    if (!NT_SUCCESS(Status)) {
        TRACE("GIOX", (ULONG)Status, 0);
        return;
    }
    RtlZeroMemory(&Info, sizeof(Info));
    Status = ZwDeviceIoControlFile(File, NULL, NULL, NULL, &Io, IOCTL_W64GPU_INFO, NULL, 0, &Info, sizeof(Info));
    TRACE("GIO0", PACK(Status, Info.Ready), PACK(Info.GpuId, Info.GlbVersion));
    for (Run = 0; Run < 16; Run++) {
        RtlZeroMemory(In, sizeof(In));
        RtlZeroMemory(Out, sizeof(Out));
        J->Version = W64GPU_VERSION;
        J->ShaderBytes = sizeof(Shader);
        J->PushQwords = 0;
        J->InBytes = 8;
        J->OutBytes = 16;
        J->Groups[0] = Groups[Run % 3][0];
        J->Groups[1] = Groups[Run % 3][1];
        J->Groups[2] = Groups[Run % 3][2];
        J->TimeoutMs = Run == 12 ? 200 : 1000;
        gTestHang = Run == 12;                      /* the thirteenth hangs: the GPU restarted, three more after */
        RtlCopyMemory(J + 1, Shader, sizeof(Shader));
        *(ULONG64 *)((UCHAR *)(J + 1) + sizeof(Shader)) = 0x5555555555555555ULL;   /* the buffer's input */
        Status = ZwDeviceIoControlFile(File, NULL, NULL, NULL, &Io, IOCTL_W64GPU_COMPUTE, In, sizeof(In), Out,
                                       sizeof(Out));
        gTestHang = FALSE;
        if (Run == 12) {
            TRACE("GIOS", PACK(Good, Bad), Slowest);    /* the jobs that stored their word / did not; the slowest (us) */
            TRACE("GIOH", PACK(Status, Res->Status), PACK(Res->Microseconds, Res->Extract));
            if (!NT_SUCCESS(Status)) {
                break;
            }
            continue;
        }
        if (NT_SUCCESS(Status) && Res->Status == 0 && *(ULONG *)(Out + sizeof(W64GPU_RESULT)) == 0x600df00d) {
            Good++;
            After += Run > 12;
        } else {
            Bad++;
        }
        if (Res->Microseconds > Slowest) {
            Slowest = Res->Microseconds;
        }
        if (Run < 3) {
            TRACE(Run == 0 ? "GIO1" : Run == 1 ? "GIO2" : "GIO3", PACK(Status | Res->Status, Res->Sequence),
                  PACK(Res->Microseconds, *(ULONG *)(Out + sizeof(W64GPU_RESULT))));
        }
        if (!NT_SUCCESS(Status) || Res->Status != 0) {
            break;
        }
    }
    RtlZeroMemory(&Info, sizeof(Info));
    Status = ZwDeviceIoControlFile(File, NULL, NULL, NULL, &Io, IOCTL_W64GPU_INFO, NULL, 0, &Info, sizeof(Info));
    TRACE("GIOR", PACK(After, Info.Restarts), PACK(Info.Ready, Info.Jobs));   /* good jobs after the restart */
    TRACE("GIOQ", PACK(Ctx->IrqOn, Ctx->Irqs), PACK(Ctx->Woken, Ctx->Polled));
    ZwClose(File);
}

/* after Stop (the MCU off, the GPU reset: nothing of the GPU reads our memory any more) */
static VOID Stage2aFree(VOID)
{
    gRing = gTarget = gDesc = NULL;
    gCode = gData = NULL;
    gRingUsed = 0;
    gSeq = 0;
    gCsgIn = gCsgOut = gCsIn = gCsOut = gUserIn = gUserOut = NULL;
    gGlbIn = gGlbOut = NULL;
    if (gUserDoorbell != NULL) {
        MmUnmapIoSpace((PVOID)gUserDoorbell, PAGE_SIZE);
        gUserDoorbell = NULL;
    }
    if (gDoorbell != NULL) {
        MmUnmapIoSpace((PVOID)gDoorbell, PAGE_SIZE);
        gDoorbell = NULL;
    }
    GpuMemFreeAll();
    if (gFw != NULL) {
        RtlSecureZeroMemory(gFw, gFwSize);
        ExFreePoolWithTag(gFw, POOL_TAG);
        gFw = NULL;
    }
}

#define GIVE_UP() do { gDiag[5] = __LINE__; goto Out; } while (0)

/*
 * The JOB interrupt (GIC 379, level; the ACPI device's only interrupt): masked at the GPU except while it is kept
 * (the run's steps poll and clear the raw status themselves). The handler quiets it and wakes a job's wait; the
 * group's events are acked by the next submission.
 */
static VOID GpuIrqMask(PDEVICE_CONTEXT Ctx, BOOLEAN On)
{
    if (Ctx->Gpu != NULL) {
        if (On && Ctx->IrqOn) {
            Wr(Ctx, JOB_IRQ_CLEAR, 0xffffffff);
            Wr(Ctx, JOB_IRQ_MASK, 0xffffffff);
        } else {
            Wr(Ctx, JOB_IRQ_MASK, 0);
        }
    }
}

BOOLEAN GpuIsr(WDFINTERRUPT Interrupt, ULONG MessageId)
{
    PDEVICE_CONTEXT Ctx = GetContext(WdfInterruptGetDevice(Interrupt));
    ULONG Status;

    UNREFERENCED_PARAMETER(MessageId);
    if (Ctx->Gpu == NULL) {
        return FALSE;
    }
    Status = Rd(Ctx, JOB_IRQ_STATUS);               /* (raw & mask: 0 while the mask is) */
    if (Status == 0) {
        return FALSE;
    }
    Wr(Ctx, JOB_IRQ_CLEAR, Status);
    InterlockedIncrement(&Ctx->Irqs);
    WdfInterruptQueueDpcForIsr(Interrupt);
    return TRUE;
}

VOID GpuDpc(WDFINTERRUPT Interrupt, WDFOBJECT Object)
{
    UNREFERENCED_PARAMETER(Object);
    KeSetEvent(&GetContext(WdfInterruptGetDevice(Interrupt))->JobEvent, IO_NO_INCREMENT, FALSE);
}

NTSTATUS GpuIrqEnable(WDFINTERRUPT Interrupt, WDFDEVICE Device)
{
    UNREFERENCED_PARAMETER(Interrupt);
    GetContext(Device)->IrqOn = TRUE;               /* (called only when the device was given the interrupt) */
    return STATUS_SUCCESS;
}

NTSTATUS GpuIrqDisable(WDFINTERRUPT Interrupt, WDFDEVICE Device)
{
    UNREFERENCED_PARAMETER(Interrupt);
    GpuIrqMask(GetContext(Device), FALSE);
    GetContext(Device)->IrqOn = FALSE;
    return STATUS_SUCCESS;
}

static VOID GpuRun(PDEVICE_CONTEXT Ctx)
{
    volatile ULONG *Pmu = (volatile ULONG *)Ctx->Pmu;
    ULONG G3d, Embedded, Id, Step = 0, C0, C1, L2, Us;
    LARGE_INTEGER Freq, T0, T1;
    PHYSICAL_ADDRESS Pa;

    /* step 1: the power domains, then the GPU: reads only */
    TRACE("GPMU", PMU_PAGE_PHYS + PMU_G3D_STATUS, PMU_PAGE_PHYS + PMU_EMBEDDED_G3D_STATUS);
    G3d = READ_REGISTER_ULONG(Pmu + PMU_G3D_STATUS / 4);
    Embedded = READ_REGISTER_ULONG(Pmu + PMU_EMBEDDED_G3D_STATUS / 4);
    gDiag[2] = PACK(G3d, Embedded);
    TRACE("GPWR", G3d, Embedded);
    if (!(G3d & 1) || !(Embedded & 1)) {
        TRACE("GOFF", G3d, Embedded);   /* the GPU's power is off: not reading it */
        GIVE_UP();
    }
    TRACE("GMAP", GPU_PHYS, GPU_SIZE);
    Pa.QuadPart = GPU_PHYS;
    if (Ctx->Gpu == NULL) {                 /* (a restart: mapped already) */
        Ctx->Gpu = (volatile UCHAR *)MmMapIoSpace(Pa, GPU_SIZE, MmNonCached);
    }
    if (Ctx->Gpu == NULL) {
        GIVE_UP();
    }
    Id = Rd(Ctx, GPU_ID);
    gDiag[3] = Id;
    TRACE("GID0", Id, PACK(Rd(Ctx, CSF_ID), Rd(Ctx, L2_FEATURES)));
    TRACE("GID1", PACK(Rd(Ctx, CORE_FEATURES), Rd(Ctx, MMU_FEATURES)),
          PACK(Rd(Ctx, AS_PRESENT), Rd(Ctx, COHERENCY_FEATURES)));
    L2 = (ULONG)Rd64(Ctx, L2_PRESENT);
    gDiag[7] = PACK(Rd64(Ctx, SHADER_PRESENT), L2);
    TRACE("GPRS", PACK(Rd64(Ctx, SHADER_PRESENT), Rd64(Ctx, TILER_PRESENT)), PACK(L2, Rd(Ctx, L2_CONFIG)));
    TRACE("GRDY", PACK(Rd64(Ctx, SHADER_READY), Rd64(Ctx, TILER_READY)),
          PACK(Rd64(Ctx, L2_READY), Rd(Ctx, COHERENCY_ENABLE)));
    TRACE("GSTA", PACK(Rd(Ctx, GPU_STATUS), Rd(Ctx, GPU_IRQ_RAWSTAT)),
          PACK(Rd(Ctx, GPU_FAULTSTATUS), Rd(Ctx, MCU_STATUS)));
    TRACE("GIRQ", PACK(Rd(Ctx, MMU_IRQ_RAWSTAT), Rd(Ctx, JOB_IRQ_RAWSTAT)),
          PACK(Rd(Ctx, AS0 + AS_STATUS), Rd(Ctx, AS0 + AS_FAULTSTATUS)));
    /* the cycle counter over about a millisecond: the GPU's clock (0: the counter does not run, or no clock) */
    T0 = KeQueryPerformanceCounter(&Freq);
    C0 = Rd(Ctx, CYCLE_COUNT);
    KeStallExecutionProcessor(1000);
    C1 = Rd(Ctx, CYCLE_COUNT);
    T1 = KeQueryPerformanceCounter(NULL);
    Us = Freq.QuadPart != 0 ? (ULONG)((T1.QuadPart - T0.QuadPart) * 1000000 / Freq.QuadPart) : 0;
    gDiag[4] = PACK(Rd(Ctx, CSF_ID), Us != 0 ? (ULONG)((ULONG64)(C1 - C0) * 1000 / Us) : 0);
    TRACE("GCLK", (ULONG)gDiag[4], Us);
    Step = 1;
    gDiag[1] = Step;
    if (Id != GPU_ID_EXPECTED) {
        TRACE("GNOT", Id, GPU_ID_EXPECTED);
    }
    if ((Id >> 28) != 11 || L2 == 0 || !(Rd(Ctx, AS_PRESENT) & 1)) {
        GIVE_UP();                      /* not a Mali of architecture 11 with an L2 and address space 0: no writes */
    }
    if (gSteps < 2) {
        goto Out;
    }

    /* step 2: a soft reset; coherency none, the L2's slice hash */
    TRACE("GRST", Rd(Ctx, GPU_IRQ_RAWSTAT), Rd(Ctx, GPU_STATUS));
    Wr(Ctx, GPU_IRQ_MASK, 0);
    if (!SoftReset(Ctx)) {
        TRACE("GRSD", PACK(0, Rd(Ctx, GPU_IRQ_RAWSTAT)), PACK(Rd(Ctx, GPU_STATUS), Rd(Ctx, GPU_FAULTSTATUS)));
        Step = 2;                       /* (written to: stopped below) */
        GIVE_UP();
    }
    Configure(Ctx);
    Step = 2;
    gDiag[1] = Step;
    TRACE("GRSD", PACK(1, Rd(Ctx, GPU_ID)), PACK(Rd(Ctx, COHERENCY_ENABLE), Rd(Ctx, L2_CONFIG)));
    TRACE("GHSH", PACK(Rd(Ctx, ASN_HASH(0)), Rd(Ctx, ASN_HASH(1))), Rd(Ctx, ASN_HASH(2)));
    if (gSteps < 3) {
        goto Out;
    }

    /* step 3: the L2 cache's power */
    TRACE("GL2O", L2, Rd64(Ctx, L2_READY));
    Wr64(Ctx, L2_PWRON, L2);
    if (!WaitFor(Ctx, L2_READY, L2, L2, WAIT_US)) {
        TRACE("GL2R", PACK(0, Rd64(Ctx, L2_READY)), PACK(Rd64(Ctx, L2_PWRTRANS), Rd(Ctx, GPU_FAULTSTATUS)));
        GIVE_UP();
    }
    Step = 3;
    gDiag[1] = Step;
    TRACE("GL2R", PACK(1, Rd64(Ctx, L2_READY)), Rd(Ctx, GPU_STATUS));
    if (gSteps < 4) {
        goto Out;
    }

    /* step 4: can the GPU read our memory (below 4 GiB, and above)? */
    gDiag[6] = ProbeIn(Ctx, 0, 0xffffffffULL);
    gDiag[6] |= (ULONG64)ProbeIn(Ctx, 0x100000000ULL, 0xffffffffffULL) << 8;
    Step = 4;
    gDiag[1] = Step;
    if (gSteps >= 5) {
        Step = Stage2a(Ctx);
        gDiag[1] = Step;
    }
    if (Step == 8 && gSteps >= 9) {
        Step = Stage2b(Ctx);
        gDiag[1] = Step;
    }

Out:
    if (Step == 11 && gKeep && Ctx->Gpu != NULL) {
        /* kept on: jobs through \\.\Woa64Gpu from now on (the firmware's power-off timer idles the shader cores) */
        if (gFw != NULL) {
            RtlSecureZeroMemory(gFw, gFwSize);
            ExFreePoolWithTag(gFw, POOL_TAG);
            gFw = NULL;
        }
        if (gAgain) {
            Ctx->Kept = TRUE;
            GpuIrqMask(Ctx, TRUE);
            return;
        }
        (void)KeWaitForSingleObject(&Ctx->Lock, Executive, KernelMode, FALSE, NULL);
        Ctx->Kept = TRUE;
        GpuIrqMask(Ctx, TRUE);
        (void)KeReleaseMutex(&Ctx->Lock, FALSE);
        TRACE("GEND", Step, PACK(1 | (ULONG)Ctx->IrqOn << 4, gMemCount));
        if (gSelfTest) {
            GpuSelfTest(Ctx);
        }
        return;
    }
    if (Step >= 2 && Ctx->Gpu != NULL) {
        Stop(Ctx);
    }
    Stage2aFree();                      /* after Stop: nothing of the GPU reads that memory now */
    TRACE("GEND", Step, gDiag[5]);
}

/* a kept GPU whose job hung: stopped, its memory given back, and the whole run again (Ctx->Lock held) */
static VOID GpuRestart(PDEVICE_CONTEXT Ctx)
{
    BOOLEAN Trace = gTrace;

    Ctx->Kept = FALSE;
    GpuIrqMask(Ctx, FALSE);
    Stop(Ctx);
    Stage2aFree();
    gTrace = FALSE;                     /* (the run's traces were the boot's) */
    gBound = NULL;                      /* (the run points AS1 at the driver's own tables, made anew) */
    gAgain = TRUE;
    GpuRun(Ctx);
    gAgain = FALSE;
    gTrace = Trace;
    Ctx->Restarts++;
    Ctx->Broken = !Ctx->Kept;
    TRACE("GRSR", PACK(Ctx->Restarts, Ctx->Kept), gDiag[1]);
}

/* the kept GPU stopped and its memory given back (leaving D0: shutdown, removal) */
static VOID GpuUnkeep(PDEVICE_CONTEXT Ctx)
{
    (void)KeWaitForSingleObject(&Ctx->Lock, Executive, KernelMode, FALSE, NULL);
    if (Ctx->Kept) {
        Ctx->Kept = FALSE;
        GpuIrqMask(Ctx, FALSE);
        if (Ctx->Gpu != NULL) {
            Stop(Ctx);
        }
        Stage2aFree();
        gBound = NULL;
        TRACE("GUNK", PACK(Ctx->UserJobs, Ctx->Jobs), Ctx->Broken);
        TRACE("GCLI", PACK(gClients, gBos), PACK(gBinds, gSubmits));
    }
    (void)KeReleaseMutex(&Ctx->Lock, FALSE);
}

NTSTATUS GpuPrepareHardware(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated)
{
    PDEVICE_CONTEXT Ctx = GetContext(Device);
    PHYSICAL_ADDRESS Pa;

    UNREFERENCED_PARAMETER(Raw);
    UNREFERENCED_PARAMETER(Translated);
    /* only the PMU's page here: the GPU is mapped once its power domains were seen on */
    Pa.QuadPart = PMU_PAGE_PHYS;
    Ctx->Pmu = (volatile UCHAR *)MmMapIoSpace(Pa, PAGE_SIZE, MmNonCached);
    return Ctx->Pmu != NULL ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
}

NTSTATUS GpuReleaseHardware(WDFDEVICE Device, WDFCMRESLIST Translated)
{
    PDEVICE_CONTEXT Ctx = GetContext(Device);

    UNREFERENCED_PARAMETER(Translated);
    (void)KeWaitForSingleObject(&Ctx->RunDone, Executive, KernelMode, FALSE, NULL);   /* the run is over */
    GpuUnkeep(Ctx);
    if (Ctx->Gpu != NULL) {
        MmUnmapIoSpace((PVOID)Ctx->Gpu, GPU_SIZE);
        Ctx->Gpu = NULL;
    }
    if (Ctx->Pmu != NULL) {
        MmUnmapIoSpace((PVOID)Ctx->Pmu, PAGE_SIZE);
        Ctx->Pmu = NULL;
    }
    return STATUS_SUCCESS;
}

static KSTART_ROUTINE GpuThread;
static VOID GpuThread(PVOID Context)
{
    PDEVICE_CONTEXT Ctx = (PDEVICE_CONTEXT)Context;

    GpuRun(Ctx);
    KeSetEvent(&Ctx->RunDone, IO_NO_INCREMENT, FALSE);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* the run, once, in a system thread: step 5 may wait up to 30 s for Android's vendor partition at boot */
NTSTATUS GpuD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Previous)
{
    PDEVICE_CONTEXT Ctx = GetContext(Device);
    HANDLE Thread;

    UNREFERENCED_PARAMETER(Previous);
    if (!Ctx->Ran && gSteps >= 1) {
        Ctx->Ran = TRUE;
        KeClearEvent(&Ctx->RunDone);
        if (NT_SUCCESS(PsCreateSystemThread(&Thread, THREAD_ALL_ACCESS, NULL, NULL, NULL, GpuThread, Ctx))) {
            ZwClose(Thread);
        } else {
            KeSetEvent(&Ctx->RunDone, IO_NO_INCREMENT, FALSE);
        }
    }
    return STATUS_SUCCESS;
}

/* leaving D0 (shutdown, removal): the run waited for, a kept GPU stopped */
NTSTATUS GpuD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Target)
{
    PDEVICE_CONTEXT Ctx = GetContext(Device);

    UNREFERENCED_PARAMETER(Target);
    (void)KeWaitForSingleObject(&Ctx->RunDone, Executive, KernelMode, FALSE, NULL);
    GpuUnkeep(Ctx);
    return STATUS_SUCCESS;
}

NTSTATUS GpuDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT Init)
{
    WDF_PNPPOWER_EVENT_CALLBACKS Pnp;
    WDF_OBJECT_ATTRIBUTES Attributes;
    WDF_IO_QUEUE_CONFIG Queue;
    WDF_INTERRUPT_CONFIG Irq;
    WDF_FILEOBJECT_CONFIG Files;
    WDFDEVICE Device;
    NTSTATUS Status;
    DECLARE_CONST_UNICODE_STRING(Link, L"\\DosDevices\\Woa64Gpu");

    UNREFERENCED_PARAMETER(Driver);
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&Pnp);
    Pnp.EvtDevicePrepareHardware = GpuPrepareHardware;
    Pnp.EvtDeviceReleaseHardware = GpuReleaseHardware;
    Pnp.EvtDeviceD0Entry = GpuD0Entry;
    Pnp.EvtDeviceD0Exit = GpuD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &Pnp);
    /* (who may open it: the INF's [Woa64Gpu_Inst.NT.HW] Security, SYSTEM and administrators) */

    /* every open handle a client (its context zeroed: nothing made until its first buffer object) */
    WDF_FILEOBJECT_CONFIG_INIT(&Files, WDF_NO_EVENT_CALLBACK, WDF_NO_EVENT_CALLBACK, GpuFileCleanup);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attributes, GPU_CLIENT);
    WdfDeviceInitSetFileObjectConfig(Init, &Files, &Attributes);
    WdfDeviceInitSetIoInCallerContextCallback(Init, GpuInCallerContext);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attributes, DEVICE_CONTEXT);
    Status = WdfDeviceCreate(&Init, &Attributes, &Device);
    if (NT_SUCCESS(Status)) {
        KeInitializeEvent(&GetContext(Device)->RunDone, NotificationEvent, TRUE);
        KeInitializeMutex(&GetContext(Device)->Lock, 0);
        KeInitializeEvent(&GetContext(Device)->JobEvent, SynchronizationEvent, FALSE);
        /* (with no interrupt in the device's resources -- an older firmware's ACPI -- it is never connected: jobs poll) */
        WDF_INTERRUPT_CONFIG_INIT(&Irq, GpuIsr, GpuDpc);
        Irq.EvtInterruptEnable = GpuIrqEnable;
        Irq.EvtInterruptDisable = GpuIrqDisable;
        Status = WdfInterruptCreate(Device, &Irq, WDF_NO_OBJECT_ATTRIBUTES, &GetContext(Device)->Irq);
        if (!NT_SUCCESS(Status)) {
            TRACE("GADD", Status, 4);
        }
    }
    if (NT_SUCCESS(Status)) {
        Status = WdfDeviceCreateSymbolicLink(Device, &Link);
        if (!NT_SUCCESS(Status)) {
            TRACE("GADD", Status, 2);
        }
    }
    if (NT_SUCCESS(Status)) {
        /* (a parallel queue: the driver's own self-test sends from inside the run's thread) */
        WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&Queue, WdfIoQueueDispatchParallel);
        Queue.EvtIoDeviceControl = GpuIoctl;
        Queue.PowerManaged = WdfFalse;
        Status = WdfIoQueueCreate(Device, &Queue, WDF_NO_OBJECT_ATTRIBUTES, NULL);
        if (!NT_SUCCESS(Status)) {
            TRACE("GADD", Status, 3);
        }
    }
    TRACE("GADD", Status, 0);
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
    DECLARE_CONST_UNICODE_STRING(KeepName, L"Keep");
    DECLARE_CONST_UNICODE_STRING(SelfTestName, L"SelfTest");

    WDF_DRIVER_CONFIG_INIT(&Config, GpuDeviceAdd);
    Status = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &Config, &Driver);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(Driver, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &Key))) {
        if (NT_SUCCESS(WdfRegistryQueryULong(Key, &TraceName, &Value))) {
            gTrace = Value == 1;
        }
        if (NT_SUCCESS(WdfRegistryQueryULong(Key, &StepsName, &Value))) {
            gSteps = Value > 11 ? 11 : Value;
        }
        if (NT_SUCCESS(WdfRegistryQueryULong(Key, &KeepName, &Value))) {
            gKeep = Value == 1;
        }
        if (NT_SUCCESS(WdfRegistryQueryULong(Key, &SelfTestName, &Value))) {
            gSelfTest = Value == 1;
        }
        WdfRegistryClose(Key);
    }
    TRACE("GDRV", gSteps, 0);
    return STATUS_SUCCESS;
}

/*
 * gpu_test.c: host tests of Woa64Gpu.c's bookkeeping. The driver source is #included unmodified (its static
 * functions are reached directly) and compiled against kshim/ (a fake kernel: no GPU, no firmware).
 *
 * The GPU's registers are a plain mapped array; Hook* below give the few reactions the code waits for (a cache flush
 * or reset completes at once, interrupt-clear registers clear). A test that needs the firmware to "do" something (store
 * the job's number, raise an event) does it by hand from a doorbell or poll hook. Nothing here models the firmware.
 *
 * Every test runs on a fresh device context and must leave nothing allocated (pool, contiguous memory, MDL pages,
 * register mappings) and no misuse recorded by the shim. A test marked KNOWN documents a suspected driver bug: it is
 * expected to fail and is reported as KNOWN, not FAIL (XPASS if it starts passing).
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "../Woa64Gpu.c"
#include "kshim.h"
#include <stdio.h>
#include <stdlib.h>

static int gTestFails;
#define CHECK(c) do { if (!(c)) { gTestFails++; printf("    %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static DEVICE_CONTEXT gCtxMem;
static PDEVICE_CONTEXT Ctx = &gCtxMem;
static KSHIM_OBJ gDev = { &gCtxMem, NULL }, gQueue = { NULL, &gDev };
static KSHIM_OBJ *gFiles[8];

/* ---- registers ---------------------------------------------------------------------------------------------------- */

static ULONG *Reg(ULONG Off) { return (ULONG *)kshim_io_va(GPU_PHYS + Off); }
static void (*gOnUserDoorbell)(void);
static void (*gOnPoll)(void);

static int HookWrite(ULONG64 Pa, ULONG *R, ULONG V)
{
    if (Pa == GPU_PHYS + GPU_COMMAND) {
        *Reg(GPU_IRQ_RAWSTAT) |= V == CMD_SOFT_RESET ? IRQ_RESET_COMPLETED : V == CMD_FLUSH_L2_LSC ? IRQ_CLEAN_CACHES_DONE : 0;
    } else if (Pa == GPU_PHYS + GPU_IRQ_CLEAR) {
        *Reg(GPU_IRQ_RAWSTAT) &= ~V;
        return 1;
    } else if (Pa == GPU_PHYS + MMU_IRQ_CLEAR) {
        *Reg(MMU_IRQ_RAWSTAT) &= ~V;
        return 1;
    } else if (Pa == GPU_PHYS + JOB_IRQ_CLEAR) {
        return 1;
    } else if (Pa == GPU_PHYS + MCU_CONTROL) {
        *Reg(MCU_STATUS) = V == MCU_REQ_AUTO ? MCU_ENABLED : 0;
    } else if (Pa == DOORBELL_PHYS + USER_DOORBELL * 0x10000 && gOnUserDoorbell != NULL) {
        *R = V;
        gOnUserDoorbell();
        return 1;
    }
    return 0;
}

static void HookPoll(void) { if (gOnPoll != NULL) gOnPoll(); }

/* the job's number stored, as the stream's SYNC_ADD64 would */
static void CompleteJob(void) { gTarget[SEQ_OFF / 4] = gSeq; }

/* ---- fixtures ----------------------------------------------------------------------------------------------------- */

static void Setup(void)
{
    memset(&gCtxMem, 0, sizeof(gCtxMem));
    KeInitializeEvent(&Ctx->RunDone, NotificationEvent, TRUE);
    KeInitializeMutex(&Ctx->Lock, 0);
    KeInitializeEvent(&Ctx->JobEvent, SynchronizationEvent, FALSE);
    gBound = NULL;
    gClients = gBos = gBinds = gSubmits = gHeapGrows = gMmuNoFault = gKernelVms = gKernelSubmits = 0;
    gTestHang = gKeep = gSelfTest = gAgain = FALSE;
    kshim.Errors = 0;
    kshim.FailPool = kshim.FailContig = kshim.FailMdl = kshim.FailUserMap = kshim.FailKernelMap = 0;
    kshim.ShortMdl = FALSE;
    kshim.WriteHook = HookWrite;
    kshim.Poll = HookPoll;
    gOnUserDoorbell = NULL;
    gOnPoll = NULL;
}

static KSHIM_OBJ *NewFile(void)
{
    int i;

    for (i = 0; gFiles[i] != NULL; i++) {
    }
    gFiles[i] = (KSHIM_OBJ *)calloc(1, sizeof(KSHIM_OBJ));
    gFiles[i]->Context = calloc(1, sizeof(GPU_CLIENT));
    gFiles[i]->Parent = &gDev;
    return gFiles[i];
}

static void Teardown(void)
{
    int i;

    for (i = 0; i < 8; i++) {
        if (gFiles[i] != NULL) {
            GpuFileCleanup(gFiles[i]);
            free(gFiles[i]->Context);
            free(gFiles[i]);
            gFiles[i] = NULL;
        }
    }
    (void)GpuReleaseHardware(&gDev, NULL);
    Stage2aFree();
}

/* the state a kept GPU has after step 11, built directly: regions, interface blocks in the shared section, doorbells.
 * The PMU reads "off", so a restart after a failed job gives up and leaves the device Broken. */
static void Keep(void)
{
    PHYSICAL_ADDRESS Pa;
    volatile UCHAR *UserIo, *Iface;

    Pa.QuadPart = GPU_PHYS;
    Ctx->Gpu = (volatile UCHAR *)MmMapIoSpace(Pa, GPU_SIZE, MmNonCached);
    Pa.QuadPart = PMU_PAGE_PHYS;
    Ctx->Pmu = (volatile UCHAR *)MmMapIoSpace(Pa, PAGE_SIZE, MmNonCached);
    gLevel0 = NewTable();
    gLevel1 = NewTable();
    gRing = (volatile ULONG *)MapRegion(gLevel1, RING_VA, RING_SIZE);
    gTarget = (volatile ULONG *)MapRegion(gLevel1, TARGET_VA, GPU_PAGE);
    gCode = MapRegionX(gLevel1, CODE_VA, W64GPU_SHADER_MOST, TRUE);
    gDesc = (volatile ULONG *)MapRegion(gLevel1, DESC_VA, GPU_PAGE);
    gData = MapRegion(gLevel1, DATA_VA, W64GPU_DATA_MOST);
    UserIo = MapRegion(gLevel0, USER_IO_VA, 2 * GPU_PAGE);
    gUserIn = (volatile ULONG *)UserIo;
    gUserOut = (volatile ULONG *)(UserIo + GPU_PAGE);
    Iface = GpuMem(0x4000, SHARED_IFACE_VA);
    gIface = (volatile ULONG *)Iface;
    gGlbIn = (volatile ULONG *)(Iface + 0x100);
    gGlbOut = (volatile ULONG *)(Iface + 0x200);
    gCsgIn = (volatile ULONG *)(Iface + 0x1000);
    gCsgOut = (volatile ULONG *)(Iface + 0x1400);
    gCsIn = (volatile ULONG *)(Iface + 0x2000);
    gCsOut = (volatile ULONG *)(Iface + 0x2400);
    Pa.QuadPart = DOORBELL_PHYS;
    gDoorbell = (volatile UCHAR *)MmMapIoSpace(Pa, PAGE_SIZE, MmNonCached);
    Pa.QuadPart = DOORBELL_PHYS + USER_DOORBELL * 0x10000;
    gUserDoorbell = (volatile UCHAR *)MmMapIoSpace(Pa, PAGE_SIZE, MmNonCached);
    gRingUsed = 0x40;
    gSeq = 0;
    Ctx->Kept = TRUE;
}

/* ---- requests ----------------------------------------------------------------------------------------------------- */

static NTSTATUS Ioctl(KSHIM_OBJ *File, ULONG Code, void *In, size_t InLen, void *Out, size_t OutLen, ULONG_PTR *Info)
{
    KSHIM_REQUEST R;

    memset(&R, 0, sizeof(R));
    R.Code = Code;
    R.InBuf = In;
    R.InLength = InLen;
    R.OutBuf = Out;
    R.OutLength = OutLen;
    R.Mode = UserMode;
    R.File = File;
    GpuInCallerContext(&gDev, &R);
    if (R.Enqueued) {
        GpuIoctl(&gQueue, &R, OutLen, InLen, Code);
    }
    CHECK(R.Completed);
    CHECK(Ctx->Lock.Held == 0);
    if (Info != NULL) {
        *Info = R.Information;
    }
    return R.Status;
}

static NTSTATUS BoNew(KSHIM_OBJ *File, ULONG Bytes, ULONG Flags, W64GPU_BO *Bo)
{
    W64GPU_BO_CREATE In = { W64GPU_VERSION, Bytes, Flags, 0 };
    W64GPU_BO Dummy;

    return Ioctl(File, IOCTL_W64GPU_BO_CREATE, &In, sizeof(In), Bo ? Bo : &Dummy, sizeof(W64GPU_BO), NULL);
}

static NTSTATUS BoDel(KSHIM_OBJ *File, ULONG64 Va)
{
    W64GPU_BO_FREE In = { Va };

    return Ioctl(File, IOCTL_W64GPU_BO_FREE, &In, sizeof(In), NULL, 0, NULL);
}

static NTSTATUS HeapNew(KSHIM_OBJ *File, ULONG ChunkBytes, ULONG Chunks, W64GPU_HEAP *Heap)
{
    W64GPU_HEAP_CREATE In = { W64GPU_VERSION, ChunkBytes, Chunks, 0 };
    W64GPU_HEAP Dummy;

    return Ioctl(File, IOCTL_W64GPU_HEAP, &In, sizeof(In), Heap ? Heap : &Dummy, sizeof(W64GPU_HEAP), NULL);
}

static NTSTATUS Submit(KSHIM_OBJ *File, ULONG64 Va, ULONG Bytes, ULONG TimeoutMs, W64GPU_RESULT *Res)
{
    W64GPU_SUBMIT In = { W64GPU_VERSION, Bytes, Va, TimeoutMs, 0 };
    W64GPU_RESULT Dummy;

    return Ioctl(File, IOCTL_W64GPU_SUBMIT, &In, sizeof(In), Res ? Res : &Dummy, sizeof(W64GPU_RESULT), NULL);
}

static GPU_CLIENT *Client(KSHIM_OBJ *File) { return (GPU_CLIENT *)File->Context; }
static ULONG64 Pte(KSHIM_OBJ *File, ULONG64 Va)
{
    volatile ULONG64 *E = ClientEntry(Client(File), Va, FALSE);
    return E != NULL ? *E : 0;
}

/* ---- buffer objects and their address space ----------------------------------------------------------------------- */

static void bo_create_rounds_to_pages_and_maps_each_page(void)
{
    KSHIM_OBJ *F = NewFile();
    W64GPU_BO Bo;
    GPU_BO *B;

    CHECK(BoNew(F, 5000, 0, &Bo) == STATUS_SUCCESS);
    CHECK(Bo.Bytes == 0x2000 && Bo.GpuVa == W64GPU_CLIENT_VA && Bo.UserVa != 0);
    B = &Client(F)->Bos[0];
    CHECK((Pte(F, Bo.GpuVa) & PTE_ADDR) >> 12 == B->Mdl->Pfn[0]);
    CHECK((Pte(F, Bo.GpuVa + 0x1000) & PTE_ADDR) >> 12 == B->Mdl->Pfn[1]);
    CHECK((Pte(F, Bo.GpuVa) & (PTE_NX | PTE_RO)) == (PTE_NX | PTE_RW));
    CHECK(Pte(F, Bo.GpuVa + 0x2000) == 0);
    CHECK(((UCHAR *)(ULONG_PTR)Bo.UserVa)[0x1fff] == 0);              /* zeroed for the caller */
}

static void bo_execute_flag_maps_read_only_and_executable(void)
{
    KSHIM_OBJ *F = NewFile();
    W64GPU_BO Bo;

    CHECK(BoNew(F, 4096, W64GPU_BO_EXECUTE, &Bo) == STATUS_SUCCESS);
    CHECK((Pte(F, Bo.GpuVa) & (PTE_NX | PTE_RO)) == PTE_RO);
}

static void bo_addresses_never_overlap_and_start_on_2mib(void)
{
    static const ULONG Sizes[6] = { 4096, 0x200000, 0x200001, 1, 0x1000000, 0x3000 };
    KSHIM_OBJ *F = NewFile();
    W64GPU_BO Bo[6];
    int i, j;

    for (i = 0; i < 6; i++) {
        CHECK(BoNew(F, Sizes[i], 0, &Bo[i]) == STATUS_SUCCESS);
        CHECK((Bo[i].GpuVa & 0x1fffff) == 0);
    }
    for (i = 0; i < 6; i++) {
        for (j = i + 1; j < 6; j++) {
            CHECK(Bo[i].GpuVa + Bo[i].Bytes <= Bo[j].GpuVa || Bo[j].GpuVa + Bo[j].Bytes <= Bo[i].GpuVa);
        }
    }
}

static void bo_free_clears_entries_returns_pages_and_slot(void)
{
    KSHIM_OBJ *F = NewFile();
    W64GPU_BO A, B;
    LONG Pages = kshim.Live[KSHIM_PAGE];

    CHECK(BoNew(F, 0x3000, 0, &A) == STATUS_SUCCESS);
    CHECK(BoDel(F, A.GpuVa) == STATUS_SUCCESS);
    CHECK(Pte(F, A.GpuVa) == 0 && Pte(F, A.GpuVa + 0x2000) == 0);
    CHECK(kshim.Live[KSHIM_PAGE] == Pages);
    CHECK(Client(F)->Bytes == 0 && Client(F)->Bos[0].Mdl == NULL);
    CHECK(BoDel(F, A.GpuVa) == STATUS_NOT_FOUND);                       /* twice */
    CHECK(BoNew(F, 0x1000, 0, &B) == STATUS_SUCCESS);
    CHECK(B.GpuVa == A.GpuVa && Client(F)->Bos[0].Mdl != NULL);          /* a freed address and slot serve the next */
}

static void bo_count_limit_then_reuse_after_free(void)
{
    KSHIM_OBJ *F = NewFile();
    W64GPU_BO Bo, First;
    ULONG i;

    for (i = 0; i < W64GPU_BOS_MOST; i++) {
        CHECK(BoNew(F, 4096, 0, i == 0 ? &First : &Bo) == STATUS_SUCCESS);
    }
    CHECK(BoNew(F, 4096, 0, &Bo) == STATUS_QUOTA_EXCEEDED);
    CHECK(BoDel(F, First.GpuVa) == STATUS_SUCCESS);
    CHECK(BoNew(F, 4096, 0, &Bo) == STATUS_SUCCESS);
}

static void bo_byte_quota_per_client(void)
{
    KSHIM_OBJ *F = NewFile();
    W64GPU_BO Bo;
    ULONG i;

    for (i = 0; i < W64GPU_CLIENT_MOST / W64GPU_BO_MOST; i++) {
        CHECK(BoNew(F, W64GPU_BO_MOST, 0, &Bo) == STATUS_SUCCESS);
    }
    CHECK(BoNew(F, 4096, 0, &Bo) == STATUS_QUOTA_EXCEEDED);
    CHECK(BoDel(F, Bo.GpuVa) == STATUS_SUCCESS);
    CHECK(BoNew(F, W64GPU_BO_MOST, 0, &Bo) == STATUS_SUCCESS);
}

/* (fixed; was a known failure) every buffer object takes a fresh 2 MiB of address space and with it a fresh level-3 table; tables are only
 * freed when the handle closes, so after ~93 create/free cycles a client can make no buffer object at all */
static void bo_create_free_cycles_do_not_exhaust_tables(void)
{
    KSHIM_OBJ *F = NewFile();
    W64GPU_BO Bo;
    ULONG i, Failed = 0;

    for (i = 0; i < 200 && Failed == 0; i++) {
        if (BoNew(F, 4096, 0, &Bo) != STATUS_SUCCESS) {
            Failed = i + 1;
        } else {
            CHECK(BoDel(F, Bo.GpuVa) == STATUS_SUCCESS);
        }
    }
    if (Failed != 0) {
        printf("    cycle %u failed (tables made: %u of %u)\n", Failed, Client(F)->TableCount, CLIENT_TABLES);
    }
    CHECK(Failed == 0);
}

static void bo_create_failures_give_back_everything(void)
{
    KSHIM_OBJ *F = NewFile();
    W64GPU_BO Bo;
    LONG Pool, Pages;

    CHECK(BoNew(F, 4096, 0, &Bo) == STATUS_SUCCESS);                  /* the client's root tables exist */
    Pool = kshim.Live[KSHIM_POOL];
    Pages = kshim.Live[KSHIM_PAGE];
    kshim.FailMdl = 1;
    CHECK(BoNew(F, 4096, 0, &Bo) == STATUS_INSUFFICIENT_RESOURCES);
    kshim.FailUserMap = 1;
    CHECK(BoNew(F, 4096, 0, &Bo) == STATUS_INSUFFICIENT_RESOURCES);
    kshim.ShortMdl = TRUE;
    CHECK(BoNew(F, 0x2000, 0, &Bo) == STATUS_INSUFFICIENT_RESOURCES);
    kshim.ShortMdl = FALSE;
    kshim.FailContig = 2;                                              /* the second level-3 table of a 16 MiB object */
    CHECK(BoNew(F, W64GPU_BO_MOST, 0, &Bo) == STATUS_INSUFFICIENT_RESOURCES);
    CHECK(kshim.Live[KSHIM_POOL] == Pool && kshim.Live[KSHIM_PAGE] == Pages);
    CHECK(Client(F)->Bytes == 0x1000 && Client(F)->Bos[1].Mdl == NULL);
    CHECK(Pte(F, ClientVa(Client(F), W64GPU_BO_MOST)) == 0);                            /* entries written before the failure cleared */
}

/* (fixed; was a known failure) when the client's level-1 table cannot be made, the root made just before stays in Tables[0]; the retry makes
 * a new root (Tables[1]) and level 1 (Tables[2]) but links the root's entry 0 to Tables[1], the root itself */
static void client_make_retry_links_root_to_level1(void)
{
    KSHIM_OBJ *F = NewFile();
    GPU_CLIENT *C = Client(F);

    kshim.FailContig = 2;                                              /* the client's level-1 table */
    CHECK(BoNew(F, 4096, 0, NULL) == STATUS_INSUFFICIENT_RESOURCES);
    CHECK(!C->Made);
    CHECK(BoNew(F, 4096, 0, NULL) == STATUS_SUCCESS);
    CHECK((C->Root[0] & PTE_ADDR) == (ULONG64)MmGetPhysicalAddress(C->Level1).QuadPart);
}

static void handle_close_frees_objects_heap_and_tables(void)
{
    KSHIM_OBJ *F = NewFile();

    CHECK(BoNew(F, 0x10000, 0, NULL) == STATUS_SUCCESS);
    CHECK(HeapNew(F, 0x20000, 4, NULL) == STATUS_SUCCESS);
    GpuFileCleanup(F);
    CHECK(!Client(F)->Made && Client(F)->TableCount == 0);
    CHECK(kshim.Live[KSHIM_PAGE] == 0 && kshim.Live[KSHIM_CONTIG] == 0);
}

/* ---- driver page tables -------------------------------------------------------------------------------------------- */

static void driver_map_page_walks_four_levels_and_shares_tables(void)
{
    ULONG64 *Root;
    volatile UCHAR *Mem;
    ULONG64 L1, L2, L3;

    Root = NewTable();
    Mem = MapRegion(Root, 0x05000000, 0x3000);
    CHECK(Mem != NULL && gTables == 4);                                /* root + 3 levels, shared by the 3 pages */
    L1 = Root[0];
    L2 = ((ULONG64 *)kshim_phys_to_va(L1 & PTE_ADDR))[0];
    L3 = ((ULONG64 *)kshim_phys_to_va(L2 & PTE_ADDR))[(0x05000000 >> 21) & 511];
    CHECK((L1 & 3) == 3 && (L2 & 3) == 3 && (L3 & 3) == 3);
    CHECK((((ULONG64 *)kshim_phys_to_va(L3 & PTE_ADDR))[2] & PTE_ADDR) ==
          (ULONG64)MmGetPhysicalAddress(Mem + 0x2000).QuadPart);
    CHECK(KernelAddress(0x05002010) == Mem + 0x2010 && KernelAddress(0x05003000) == NULL);
}

static void gpu_mem_table_is_bounded(void)
{
    ULONG i;

    for (i = 0; i < GMEM_MOST; i++) {
        CHECK(GpuMem(PAGE_SIZE, NO_GPU_VA) != NULL);
    }
    CHECK(GpuMem(PAGE_SIZE, NO_GPU_VA) == NULL);
}

/* ---- tiler heap ---------------------------------------------------------------------------------------------------- */

static void heap_chunks_are_aligned_and_linked(void)
{
    KSHIM_OBJ *F = NewFile();
    W64GPU_HEAP H;
    ULONG64 Va;
    ULONG n = 0, i;

    CHECK(HeapNew(F, 0x40000, 3, &H) == STATUS_SUCCESS);
    CHECK(H.Chunks == 3 && H.ChunkBytes == 0x40000 && H.ContextVa != 0);
    for (Va = H.FirstChunkVa; Va != 0 && n < 10; n++) {
        GPU_BO *B = NULL;

        CHECK(Va % 0x40000 == 0);
        for (i = 0; i < W64GPU_BOS_MOST; i++) {
            if (Client(F)->Bos[i].Mdl != NULL && Client(F)->Bos[i].GpuVa == Va) {
                B = &Client(F)->Bos[i];
            }
        }
        CHECK(B != NULL && (B->Flags & BO_KERNEL) && B->UserVa == NULL && B->Mdl->Mappings == 0);
        if (B == NULL) {
            break;
        }
        Va = *(ULONG64 *)B->Mdl->Pages;
        CHECK(Va == 0 || (Va & 0xfff) == 0x40000 >> 12);
        Va &= ~0xfffULL;
    }
    CHECK(n == 3);
    CHECK(HeapNew(F, 0x40000, 1, NULL) == STATUS_OBJECT_NAME_COLLISION);
    CHECK(BoDel(F, H.ContextVa) == STATUS_NOT_FOUND && BoDel(F, H.FirstChunkVa) == STATUS_NOT_FOUND);
}

static void heap_partial_failure_keeps_chunks_made(void)
{
    KSHIM_OBJ *F = NewFile();
    W64GPU_HEAP H;

    kshim.FailMdl = 3;                                                 /* context, chunk 1, then chunk 2 fails */
    CHECK(HeapNew(F, 0x20000, 4, &H) == STATUS_SUCCESS);
    CHECK(H.Chunks == 1);
    kshim.FailKernelMap = 1;
    CHECK(HeapNew(NewFile(), 0x20000, 2, &H) == STATUS_INSUFFICIENT_RESOURCES);
}

static void heap_grow_stops_at_chunk_limit(void)
{
    KSHIM_OBJ *F = NewFile();
    GPU_CLIENT *C = Client(F);
    ULONG64 Chunk;

    Keep();
    CHECK(HeapGrow(Ctx, C) == 0);                                      /* no heap */
    CHECK(HeapNew(F, 0x20000, W64GPU_HEAP_CHUNKS_MOST - 1, NULL) == STATUS_SUCCESS);
    Chunk = HeapGrow(Ctx, C);
    CHECK(Chunk != 0 && (Chunk & 0xfff) == 0x20 && Pte(F, Chunk & ~0xfffULL) != 0);
    CHECK(C->Heap.Chunks == W64GPU_HEAP_CHUNKS_MOST);
    CHECK(HeapGrow(Ctx, C) == 0);
}

/* ---- streams: ring arithmetic and the wait's outcomes --------------------------------------------------------------- */

static ULONG64 RingWord(ULONG Off) { return *(volatile ULONG64 *)((volatile UCHAR *)gRing + (Off & (RING_SIZE - 1))); }

static void stream_pads_to_line_and_wraps_ring(void)
{
    ULONG64 Cmd[24] = { 0x0101, 0x0202, 0x0303, 0x0404, 0x0505 };
    W64GPU_RESULT R;
    ULONG Seq, i;

    Keep();
    gOnUserDoorbell = CompleteJob;
    gRingUsed = RING_SIZE - 0x40;
    Seq = ++gSeq;
    CHECK(GpuStream(Ctx, Cmd, 5, Seq, 10, &R) && R.Status == 0 && R.Sequence == Seq);
    CHECK(gRingUsed == RING_SIZE + 0x40 && gUserIn[CS_INSERT / 4] == gRingUsed);
    for (i = 0; i < 5; i++) {
        CHECK(RingWord(RING_SIZE - 0x40 + i * 8) == Cmd[i]);
    }
    CHECK(RingWord(0) == (1ULL << 56 | 92ULL << 48 | (TARGET_VA + SEQ_OFF)));  /* the 9th word: wrapped to the start */
    CHECK(RingWord(8) == (1ULL << 56 | 94ULL << 48 | Seq));
    for (i = 0x18; i < 0x40; i += 8) {
        CHECK(RingWord(i) == 0);                                       /* NOPs to the line's end */
    }
}

static void stream_fits_its_command_array_at_every_alignment(void)
{
    W64GPU_RESULT R;
    ULONG k;

    Keep();
    gOnUserDoorbell = CompleteJob;
    for (k = 0; k < 8; k++) {
        ULONG64 *Cmd = (ULONG64 *)calloc(24, 8);                       /* GpuInCallerContext's array (5 used) */

        gRingUsed = 0x1000 + k * 8;
        CHECK(GpuStream(Ctx, Cmd, 5, ++gSeq, 10, &R));
        CHECK((gRingUsed & 63) == 0);
        free(Cmd);
    }
}

/* (fixed; was a known failure) the ring position is a 32-bit count written as the queue's 64-bit insert with a high word of 0; after 4 GiB
 * of commands since the last restart the insert goes backwards */
static void stream_insert_never_goes_backwards(void)
{
    ULONG64 Cmd[24] = { 0 }, Before, After;
    W64GPU_RESULT R;

    Keep();
    gOnUserDoorbell = CompleteJob;
    gRingUsed = 0xffffffc0u;
    gUserIn[CS_INSERT / 4] = gRingUsed;
    Before = gUserIn[CS_INSERT / 4] | (ULONG64)gUserIn[CS_INSERT / 4 + 1] << 32;
    CHECK(GpuStream(Ctx, Cmd, 5, ++gSeq, 10, &R));
    After = gUserIn[CS_INSERT / 4] | (ULONG64)gUserIn[CS_INSERT / 4 + 1] << 32;
    CHECK(After > Before);
}

static int gPolls;
static void RaiseMmuNoFaultOnce(void)
{
    if (++gPolls == 1) {
        *Reg(MMU_IRQ_RAWSTAT) = 2;                                     /* AS1's page-fault bit, no fault status */
    } else if (gPolls == 4) {
        CompleteJob();
    }
}

static void mmu_raw_status_without_fault_status_is_not_a_fault(void)
{
    ULONG64 Cmd[24] = { 0 };
    W64GPU_RESULT R;

    Keep();
    gPolls = 0;
    gOnPoll = RaiseMmuNoFaultOnce;
    CHECK(GpuStream(Ctx, Cmd, 5, ++gSeq, 10, &R));
    CHECK(R.Status == 0 && gMmuNoFault == 1 && *Reg(MMU_IRQ_RAWSTAT) == 0 && Ctx->Restarts == 0);
}

static void RaiseMmuFault(void) { *Reg(MMU_IRQ_RAWSTAT) = 2; *Reg(AS1 + AS_FAULTSTATUS) = 0xc3; *Reg(AS1 + AS_FAULTADDRESS) = 0x1234000; }

static void mmu_fault_ends_job_restarts_and_frees_gpu_memory(void)
{
    KSHIM_OBJ *F = NewFile();
    W64GPU_BO Bo;
    W64GPU_RESULT R;

    Keep();
    CHECK(BoNew(F, 4096, 0, &Bo) == STATUS_SUCCESS);
    gOnPoll = RaiseMmuFault;
    CHECK(Submit(F, Bo.GpuVa, 8, 100, &R) == STATUS_SUCCESS);
    CHECK(R.Status == STATUS_ACCESS_VIOLATION && R.Fault == 0xc3 && R.FaultAddress == 0x1234000);
    CHECK(Ctx->Restarts == 1 && Ctx->Broken && !Ctx->Kept && gMemCount == 0 && gBound == NULL);
    CHECK(Submit(F, Bo.GpuVa, 8, 100, &R) == STATUS_DEVICE_NOT_READY);
}

static void RaiseFatal(void) { gCsOut[CS_FATAL / 4] = 0x44; gCsOut[CS_ACK / 4] = gCsIn[CS_REQ / 4] ^ CS_EVENT_FATAL; }

static void fatal_stream_error_is_illegal_instruction(void)
{
    ULONG64 Cmd[24] = { 0 };
    W64GPU_RESULT R;

    Keep();
    gOnPoll = RaiseFatal;
    CHECK(!GpuStream(Ctx, Cmd, 5, ++gSeq, 100, &R));
    CHECK(R.Status == STATUS_ILLEGAL_INSTRUCTION && R.Fault == 0x44 && Ctx->Restarts == 1);
}

static void RaiseFaultThenComplete(void)
{
    if (++gPolls == 1) {
        gCsOut[CS_FAULT / 4] = 0x1234;
        gCsOut[CS_ACK / 4] ^= CS_EVENT_FAULT;
    } else if (gPolls == 3) {
        CompleteJob();
    }
}

static void recoverable_fault_is_noted_and_acknowledged(void)
{
    ULONG64 Cmd[24] = { 0 };
    W64GPU_RESULT R;

    Keep();
    gPolls = 0;
    gOnPoll = RaiseFaultThenComplete;
    CHECK(GpuStream(Ctx, Cmd, 5, ++gSeq, 100, &R));
    CHECK(R.Status == 0 && R.Fault == 0x1234);
    CHECK(((gCsIn[CS_REQ / 4] ^ gCsOut[CS_ACK / 4]) & CS_EVENT_FAULT) == 0);
}

static void stream_timeout_is_io_timeout_and_restarts(void)
{
    ULONG64 Cmd[24] = { 0 };
    W64GPU_RESULT R;
    LONGLONG T0 = kshim.Now;

    Keep();
    CHECK(!GpuStream(Ctx, Cmd, 5, ++gSeq, 7, &R));
    CHECK(R.Status == STATUS_IO_TIMEOUT && Ctx->Restarts == 1 && Ctx->Broken);
    CHECK(kshim.Now - T0 >= 70000 && kshim.Now - T0 < 90000);
}

static ULONG64 gOomHeap, gOomChunk;
static void RaiseTilerOom(void)
{
    ULONG Pending = (gCsIn[CS_REQ / 4] ^ gCsOut[CS_ACK / 4]) & CS_EVENT_TILER_OOM;

    if (++gPolls == 1) {
        gCsOut[CS_HEAP_ADDRESS / 4] = (ULONG)gOomHeap;
        gCsOut[CS_HEAP_ADDRESS / 4 + 1] = (ULONG)(gOomHeap >> 32);
        gCsOut[CS_ACK / 4] ^= CS_EVENT_TILER_OOM;
    } else if (!Pending && gOomChunk == 0) {
        gOomChunk = gCsIn[CS_HEAP_START / 4] | (ULONG64)gCsIn[CS_HEAP_START / 4 + 1] << 32;
        CompleteJob();
    }
}

static void tiler_oom_gives_bound_client_a_chunk(void)
{
    KSHIM_OBJ *F = NewFile();
    W64GPU_HEAP H;
    W64GPU_BO Bo;
    W64GPU_RESULT R;

    Keep();
    CHECK(BoNew(F, 4096, 0, &Bo) == STATUS_SUCCESS);
    CHECK(HeapNew(F, 0x20000, 2, &H) == STATUS_SUCCESS);
    gPolls = 0;
    gOomHeap = H.ContextVa;
    gOomChunk = 0;
    gOnPoll = RaiseTilerOom;
    CHECK(Submit(F, Bo.GpuVa, 8, 100, &R) == STATUS_SUCCESS);
    CHECK(R.Status == 0 && gHeapGrows == 1 && Client(F)->Heap.Chunks == 3);
    CHECK(gOomChunk != 0 && (gOomChunk & 0xfff) == 0x20 && Pte(F, gOomChunk & ~0xfffULL) != 0);
    CHECK(gCsIn[CS_HEAP_END / 4] == (ULONG)gOomChunk);
}

static void tiler_oom_for_unknown_heap_times_out_in_50ms(void)
{
    KSHIM_OBJ *F = NewFile();
    W64GPU_BO Bo;
    W64GPU_RESULT R;

    Keep();
    CHECK(BoNew(F, 4096, 0, &Bo) == STATUS_SUCCESS);
    CHECK(HeapNew(F, 0x20000, 2, NULL) == STATUS_SUCCESS);
    gPolls = 0;
    gOomHeap = 0xdead000;
    gOomChunk = 0;
    gOnPoll = RaiseTilerOom;
    CHECK(Submit(F, Bo.GpuVa, 8, 5000, &R) == STATUS_SUCCESS);
    CHECK(R.Status == STATUS_IO_TIMEOUT && gHeapGrows == 0 && R.Microseconds < 60000);
}

/* ---- IOCTL input checks ------------------------------------------------------------------------------------------- */

static void bo_create_rejects_bad_input(void)
{
    KSHIM_OBJ *F = NewFile();
    W64GPU_BO_CREATE In = { W64GPU_VERSION, 4096, 0, 0 };
    W64GPU_BO Out;
    KSHIM_REQUEST R;

    In.Version = 5;                     CHECK(Ioctl(F, IOCTL_W64GPU_BO_CREATE, &In, sizeof(In), &Out, sizeof(Out), NULL) == STATUS_INVALID_PARAMETER);
    In.Version = W64GPU_VERSION;
    In.Bytes = 0;                       CHECK(Ioctl(F, IOCTL_W64GPU_BO_CREATE, &In, sizeof(In), &Out, sizeof(Out), NULL) == STATUS_INVALID_PARAMETER);
    In.Bytes = W64GPU_BO_MOST + 1;      CHECK(Ioctl(F, IOCTL_W64GPU_BO_CREATE, &In, sizeof(In), &Out, sizeof(Out), NULL) == STATUS_INVALID_PARAMETER);
    In.Bytes = 4096;
    In.Flags = BO_KERNEL;               CHECK(Ioctl(F, IOCTL_W64GPU_BO_CREATE, &In, sizeof(In), &Out, sizeof(Out), NULL) == STATUS_INVALID_PARAMETER);
    In.Flags = 2;                       CHECK(Ioctl(F, IOCTL_W64GPU_BO_CREATE, &In, sizeof(In), &Out, sizeof(Out), NULL) == STATUS_INVALID_PARAMETER);
    In.Flags = 0;
    CHECK(Ioctl(F, IOCTL_W64GPU_BO_CREATE, &In, sizeof(In) - 1, &Out, sizeof(Out), NULL) == STATUS_BUFFER_TOO_SMALL);
    CHECK(Ioctl(F, IOCTL_W64GPU_BO_CREATE, &In, sizeof(In), &Out, sizeof(Out) - 1, NULL) == STATUS_BUFFER_TOO_SMALL);
    memset(&R, 0, sizeof(R));
    R.Code = IOCTL_W64GPU_BO_CREATE; R.InBuf = &In; R.InLength = sizeof(In); R.OutBuf = &Out; R.OutLength = sizeof(Out);
    R.Mode = KernelMode; R.File = F;
    GpuInCallerContext(&gDev, &R);
    CHECK(R.Status == STATUS_NOT_SUPPORTED);
    CHECK(!Client(F)->Made);                                           /* nothing made for a refused request */
}

static void heap_create_rejects_bad_input(void)
{
    KSHIM_OBJ *F = NewFile();

    CHECK(HeapNew(F, 0x1ffff, 1, NULL) == STATUS_INVALID_PARAMETER);
    CHECK(HeapNew(F, 0x30000, 1, NULL) == STATUS_INVALID_PARAMETER);
    CHECK(HeapNew(F, 0x400000, 1, NULL) == STATUS_INVALID_PARAMETER);
    CHECK(HeapNew(F, 0x20000, 0, NULL) == STATUS_INVALID_PARAMETER);
    CHECK(HeapNew(F, 0x20000, W64GPU_HEAP_CHUNKS_MOST + 1, NULL) == STATUS_INVALID_PARAMETER);
    CHECK(HeapNew(F, 0x200000, W64GPU_HEAP_CHUNKS_MOST, NULL) == STATUS_SUCCESS);
}

static void submit_rejects_bad_input(void)
{
    KSHIM_OBJ *F = NewFile();
    W64GPU_BO Bo;
    W64GPU_HEAP H;

    CHECK(BoNew(F, 0x2000, 0, &Bo) == STATUS_SUCCESS);
    CHECK(HeapNew(F, 0x20000, 1, &H) == STATUS_SUCCESS);
    CHECK(Submit(F, Bo.GpuVa, 0x2000, 100, NULL) == STATUS_DEVICE_NOT_READY);     /* valid; the GPU is not kept */
    CHECK(Submit(F, Bo.GpuVa + 0x1ff8, 8, 100, NULL) == STATUS_DEVICE_NOT_READY);
    CHECK(Submit(F, Bo.GpuVa, 0, 100, NULL) == STATUS_INVALID_PARAMETER);
    CHECK(Submit(F, Bo.GpuVa, 12, 100, NULL) == STATUS_INVALID_PARAMETER);
    CHECK(Submit(F, Bo.GpuVa + 4, 8, 100, NULL) == STATUS_INVALID_PARAMETER);
    CHECK(Submit(F, Bo.GpuVa + 0x1ff8, 16, 100, NULL) == STATUS_INVALID_PARAMETER);
    CHECK(Submit(F, Bo.GpuVa - 8, 8, 100, NULL) == STATUS_INVALID_PARAMETER);
    CHECK(Submit(F, Bo.GpuVa, 8, 0, NULL) == STATUS_INVALID_PARAMETER);
    CHECK(Submit(F, Bo.GpuVa, 8, 5001, NULL) == STATUS_INVALID_PARAMETER);
    CHECK(Submit(F, H.FirstChunkVa, 8, 100, NULL) == STATUS_INVALID_PARAMETER);     /* the driver's own object */
    CHECK(Submit(F, Bo.GpuVa, W64GPU_STREAM_MOST + 8, 100, NULL) == STATUS_INVALID_PARAMETER);
}

/* (fixed; was a known failure) the range check computes Bytes - StreamBytes in 32 bits; a stream longer than its buffer object wraps it
 * and is accepted (the queue then reads past the object) */
static void submit_rejects_stream_longer_than_object(void)
{
    KSHIM_OBJ *F = NewFile();
    W64GPU_BO Bo;

    CHECK(BoNew(F, 0x1000, 0, &Bo) == STATUS_SUCCESS);
    CHECK(Submit(F, Bo.GpuVa, 0x2000, 100, NULL) == STATUS_INVALID_PARAMETER);
}

static void compute_rejects_bad_input_and_frees_its_copy(void)
{
    UCHAR Buf[sizeof(W64GPU_COMPUTE) + 64 + 16] = { 0 };
    W64GPU_COMPUTE *J = (W64GPU_COMPUTE *)Buf, Good = { W64GPU_VERSION, 32, 1, 8, 8, { 1, 1, 1 }, 10, 0, 32 };
    KSHIM_OBJ *F = NewFile();
    LONG Pool = kshim.Live[KSHIM_POOL];
    W64GPU_INFO Info;
    int i;

    for (i = 0; i < 12; i++) {
        *J = Good;
        switch (i) {
        case 0: J->Version = 1; break;
        case 1: J->ShaderBytes = 0; break;
        case 2: J->ShaderBytes = W64GPU_SHADER_MOST + 1; break;
        case 3: J->PushQwords = W64GPU_PUSH_MOST + 1; break;
        case 4: J->InBytes = W64GPU_DATA_MOST + 1; break;
        case 5: J->Groups[1] = 0; break;
        case 6: J->Groups[2] = W64GPU_GROUPS_MOST + 1; break;
        case 7: J->TimeoutMs = 5001; break;
        case 8: J->Preload = 0x10000; break;
        case 9: J->WorkRegisters = 65; break;
        case 10: J->InBytes = 64; break;                               /* more than the buffer holds */
        case 11: J->OutBytes = sizeof(Buf); break;                      /* more than the output holds */
        }
        CHECK(Ioctl(F, IOCTL_W64GPU_COMPUTE, Buf, sizeof(Buf), Buf, sizeof(Buf), NULL) == STATUS_INVALID_PARAMETER);
    }
    *J = Good;
    CHECK(Ioctl(F, IOCTL_W64GPU_COMPUTE, Buf, sizeof(Buf), Buf, sizeof(Buf), NULL) == STATUS_DEVICE_NOT_READY);
    CHECK(kshim.Live[KSHIM_POOL] == Pool);
    *J = Good;                                                         /* (the result overwrote it) */
    kshim.FailPool = 1;
    CHECK(Ioctl(F, IOCTL_W64GPU_COMPUTE, Buf, sizeof(Buf), Buf, sizeof(Buf), NULL) == STATUS_INSUFFICIENT_RESOURCES);
    CHECK(Ioctl(F, IOCTL_W64GPU_INFO, NULL, 0, &Info, sizeof(Info) - 1, NULL) == STATUS_BUFFER_TOO_SMALL);
    CHECK(Ioctl(F, IOCTL_W64GPU_INFO, NULL, 0, &Info, sizeof(Info), NULL) == STATUS_SUCCESS && Info.Ready == 0);
    CHECK(Ioctl(F, 0x12345678, NULL, 0, NULL, 0, NULL) == STATUS_INVALID_DEVICE_REQUEST);
}

static void FillDataAndComplete(void) { *(volatile ULONG *)gData = 0x600df00d; CompleteJob(); }

/* ---- the kernel interface (w64csf.h) ------------------------------------------------------------------------------ */

static NTSTATUS KernelIoctl(KSHIM_OBJ *File, KPROCESSOR_MODE Mode, W64CSF_INTERFACE *I)
{
    KSHIM_REQUEST R;

    memset(&R, 0, sizeof(R));
    R.Code = IOCTL_W64GPU_KERNEL_INTERFACE;
    R.OutBuf = I;
    R.OutLength = sizeof(*I);
    R.Mode = Mode;
    R.File = File;
    GpuInCallerContext(&gDev, &R);
    if (R.Enqueued) {
        GpuIoctl(&gQueue, &R, sizeof(*I), 0, R.Code);
    }
    CHECK(R.Completed);
    return R.Status;
}

static void kernel_interface_only_for_kernel_callers(void)
{
    KSHIM_OBJ *F = NewFile();
    W64CSF_INTERFACE I;

    memset(&I, 0, sizeof(I));
    CHECK(KernelIoctl(F, UserMode, &I) == STATUS_ACCESS_DENIED && I.Submit == NULL);
    CHECK(KernelIoctl(F, KernelMode, &I) == STATUS_SUCCESS);
    CHECK(I.Size == sizeof(I) && I.Version == W64CSF_VERSION && I.Device == Ctx && I.Submit == KiSubmit &&
          I.VmCreate == KiVmCreate && I.VmDestroy == KiVmDestroy && I.BoCreate == KiBoCreate &&
          I.HeapCreate == KiHeapCreate && I.Info == KiInfo);
}

static void kernel_vm_bos_are_kernel_mapped_and_freed_with_it(void)
{
    KSHIM_OBJ *F = NewFile();
    W64CSF_INTERFACE I;
    W64CSF_VM *Vm = NULL;
    W64CSF_BO A, B, X;
    W64GPU_HEAP H;
    W64GPU_INFO Info;
    GPU_CLIENT *C;
    volatile ULONG64 *E;

    Keep();
    CHECK(KernelIoctl(F, KernelMode, &I) == STATUS_SUCCESS);
    CHECK(w64csf_info(&I, &Info) == STATUS_SUCCESS && Info.Ready == 1 && Info.Version == W64GPU_VERSION);
    CHECK(w64csf_vm_create(&I, &Vm) == STATUS_SUCCESS && Vm != NULL);
    C = (GPU_CLIENT *)Vm;
    /* a target bigger than a user-mode object may be (1440 x 3200 x 4), then code */
    CHECK(w64csf_bo_create(&I, Vm, 1440 * 3200 * 4, 0, &A) == STATUS_SUCCESS);
    CHECK(A.GpuVa == W64GPU_CLIENT_VA && A.Cpu != NULL && A.Bytes == 1440 * 3200 * 4 && A.Flags == 0);
    CHECK(w64csf_bo_create(&I, Vm, 100, W64CSF_BO_EXECUTE, &X) == STATUS_SUCCESS && X.Bytes == 0x1000);
    CHECK(X.GpuVa >= A.GpuVa + A.Bytes && (X.GpuVa & 0x1fffff) == 0);
    E = ClientEntry(C, X.GpuVa, FALSE);
    CHECK(E != NULL && (*E & PTE_NX) == 0);
    E = ClientEntry(C, A.GpuVa + A.Bytes - 1, FALSE);
    CHECK(E != NULL && (*E & PTE_NX) != 0 && (*E & 1) != 0);
    CHECK(C->Bos[0].UserVa == NULL && C->Bos[0].KernelVa == A.Cpu && (C->Bos[0].Flags & (BO_KERNEL | BO_KMAP)) ==
          (BO_KERNEL | BO_KMAP));
    /* limits: one object, the flags, the space's bytes */
    CHECK(w64csf_bo_create(&I, Vm, W64CSF_BO_MOST + 1, 0, &B) == STATUS_INVALID_PARAMETER && B.Cpu == NULL);
    CHECK(w64csf_bo_create(&I, Vm, 0, 0, &B) == STATUS_INVALID_PARAMETER);
    CHECK(w64csf_bo_create(&I, Vm, 4096, BO_KERNEL, &B) == STATUS_INVALID_PARAMETER);
    {
        /* as many whole objects as the space's bytes (W64GPU_CLIENT_MOST) allow, then the quota */
        ULONG n = 0;
        NTSTATUS St;
        while ((St = w64csf_bo_create(&I, Vm, W64CSF_BO_MOST, 0, &B)) == STATUS_SUCCESS && n < 64) {
            n++;
        }
        CHECK(St == STATUS_QUOTA_EXCEEDED && n >= 1 && n == W64GPU_CLIENT_MOST / W64CSF_BO_MOST - 1);
    }
    kshim.FailKernelMap = 1;
    CHECK(w64csf_bo_create(&I, Vm, 4096, 0, &B) == STATUS_INSUFFICIENT_RESOURCES);
    CHECK(w64csf_heap_create(&I, Vm, 0x20000, 2, &H) == STATUS_SUCCESS && H.Chunks == 2);
    CHECK(w64csf_heap_create(&I, Vm, 0x20001, 2, &H) == STATUS_INVALID_PARAMETER);
    w64csf_vm_destroy(&I, Vm);
    CHECK(Ctx->Lock.Held == 0);
}

static void kernel_v2_cached_imports_free_and_heap_reset(void)
{
    KSHIM_OBJ *F = NewFile();
    W64CSF_INTERFACE I;
    W64CSF_VM *Vm = NULL;
    W64CSF_BO A, M, X;
    W64GPU_HEAP H, H2;
    GPU_CLIENT *C;
    volatile ULONG64 *E;
    PFN_NUMBER Pfn[4] = { 0x80000, 0x80001, 0x80002, 0x90000 }, Bad[2] = { 0x80000, 0 };
    ULONG Cleans, i, Bytes0;

    Keep();
    CHECK(KernelIoctl(F, KernelMode, &I) == STATUS_SUCCESS);
    CHECK(I.Version == 2 && I.BoImport == KiBoImport && I.BoFree == KiBoFree && I.CacheSync == KiCacheSync &&
          I.HeapReset == KiHeapReset);
    CHECK(w64csf_vm_create(&I, &Vm) == STATUS_SUCCESS);
    C = (GPU_CLIENT *)Vm;
    /* a cached object: cleaned once when made (its zeroes in memory) */
    Cleans = kshim.CacheCleans;
    CHECK(w64csf_bo_create(&I, Vm, 0x3000, W64CSF_BO_CACHED, &A) == STATUS_SUCCESS && A.Cpu != NULL);
    CHECK(kshim.CacheCleans == Cleans + 1 && kshim.CacheCleanLast == A.Cpu && kshim.CacheCleanBytes >= 0x3000);
    CHECK((C->Bos[0].Flags & BO_CACHED) != 0);
    CHECK(w64csf_bo_create(&I, Vm, 0x1000, 0x400, &X) == STATUS_INVALID_PARAMETER);
    w64csf_cache_sync(&I, A.Cpu, 0x40);
    CHECK(kshim.CacheCleans == Cleans + 2);
    /* imports: entries at the given pages, read-only when asked, not in the space's bytes, no kernel mapping */
    Bytes0 = C->Bytes;
    CHECK(w64csf_bo_import(&I, Vm, Pfn, 4, W64CSF_BO_READONLY, &M) == STATUS_SUCCESS);
    CHECK(M.Cpu == NULL && M.Bytes == 0x4000 && (M.GpuVa & 0x1fffff) == 0 && M.GpuVa >= A.GpuVa + 0x200000 &&
          C->Bytes == Bytes0);
    for (i = 0; i < 4; i++) {
        E = ClientEntry(C, M.GpuVa + i * 0x1000ULL, FALSE);
        CHECK(E != NULL && (*E & PTE_ADDR) == (ULONG64)Pfn[i] << 12 && (*E & PTE_NX) != 0 && (*E & (3ULL << 6)) ==
              PTE_RO);
    }
    CHECK(w64csf_bo_import(&I, Vm, Bad, 2, 0, &X) == STATUS_INVALID_PARAMETER);
    CHECK(w64csf_bo_import(&I, Vm, Pfn, 0, 0, &X) == STATUS_INVALID_PARAMETER);
    CHECK(w64csf_bo_import(&I, Vm, Pfn, 1, W64CSF_BO_CACHED, &X) == STATUS_INVALID_PARAMETER);
    CHECK(w64csf_bo_import(&I, Vm, Pfn, 1, 0, &X) == STATUS_SUCCESS);
    E = ClientEntry(C, X.GpuVa, FALSE);
    CHECK(E != NULL && (*E & (3ULL << 6)) == PTE_RW && (*E & PTE_NX) != 0);
    /* freed: entries cleared, the address serves the next import */
    CHECK(w64csf_bo_free(&I, Vm, M.GpuVa) == STATUS_SUCCESS && C->Bytes == Bytes0);
    E = ClientEntry(C, M.GpuVa, FALSE);
    CHECK(E != NULL && *E == 0);
    CHECK(w64csf_bo_free(&I, Vm, M.GpuVa) == STATUS_NOT_FOUND);
    CHECK(w64csf_bo_import(&I, Vm, Pfn + 3, 1, 0, &M) == STATUS_SUCCESS);
    CHECK(w64csf_bo_free(&I, Vm, A.GpuVa) == STATUS_SUCCESS && C->Bytes == Bytes0 - 0x3000);
    /* the heap: no reset before it exists; after growth every chunk is in the list again, the context zeroed */
    CHECK(w64csf_heap_reset(&I, Vm, &H2) == STATUS_NOT_FOUND);
    CHECK(w64csf_heap_create(&I, Vm, 0x20000, 2, &H) == STATUS_SUCCESS && H.Chunks == 2);
    CHECK(w64csf_bo_free(&I, Vm, H.ContextVa) == STATUS_NOT_FOUND);         /* (the heap's: not the caller's) */
    CHECK(HeapGrow(Ctx, C) != 0 && C->Heap.Chunks == 3);
    for (i = 0; i < W64GPU_BOS_MOST; i++) {
        if (C->Bos[i].Mdl != NULL && C->Bos[i].GpuVa == H.ContextVa) {
            memset(C->Bos[i].Mdl->Pages, 0x5A, 0x1000);
        }
    }
    CHECK(w64csf_heap_reset(&I, Vm, &H2) == STATUS_SUCCESS && H2.Chunks == 3 && H2.ContextVa == H.ContextVa);
    {
        ULONG Seen = 0;
        ULONG64 Va = H2.FirstChunkVa;
        while (Va != 0 && Seen < 8) {
            ULONG64 Next = 0;
            for (i = 0; i < W64GPU_BOS_MOST; i++) {
                const GPU_BO *B = &C->Bos[i];
                if (B->Mdl != NULL && B->GpuVa == Va && B->Bytes == 0x20000) {
                    Next = *(ULONG64 *)B->Mdl->Pages;
                    CHECK(Next == 0 || (Next & 0xfff) == 0x20);
                }
                if (B->Mdl != NULL && B->GpuVa == H.ContextVa) {
                    CHECK(((ULONG64 *)B->Mdl->Pages)[0] == 0 && ((ULONG64 *)B->Mdl->Pages)[511] == 0);
                }
            }
            Seen++;
            Va = Next & ~0xfffULL;
        }
        CHECK(Seen == 3);
    }
    w64csf_vm_destroy(&I, Vm);
    CHECK(Ctx->Lock.Held == 0);
}

static void kernel_submit_runs_streams_in_its_own_objects_only(void)
{
    KSHIM_OBJ *F = NewFile(), *U = NewFile();
    W64CSF_INTERFACE I;
    W64CSF_VM *Vm = NULL;
    W64CSF_BO A;
    W64GPU_HEAP H;
    W64GPU_BO Ub;
    W64GPU_RESULT R;

    Keep();
    gOnUserDoorbell = CompleteJob;
    CHECK(KernelIoctl(F, KernelMode, &I) == STATUS_SUCCESS);
    CHECK(w64csf_vm_create(&I, &Vm) == STATUS_SUCCESS);
    CHECK(w64csf_bo_create(&I, Vm, 0x2000, 0, &A) == STATUS_SUCCESS);
    CHECK(w64csf_heap_create(&I, Vm, 0x20000, 1, &H) == STATUS_SUCCESS);
    CHECK(w64csf_submit(&I, Vm, A.GpuVa + 0x100, 0x40, 100, &R) == STATUS_SUCCESS && R.Status == 0);
    CHECK(gBound == (GPU_CLIENT *)Vm && Ctx->Lock.Held == 0);
    /* the call from the ring: CALL at the stream's address and length */
    CHECK(RingWord(gRingUsed - 0x80) == (1ULL << 56 | 86ULL << 48 | (A.GpuVa + 0x100)) ||
          RingWord(gRingUsed - 0x40) == (1ULL << 56 | 86ULL << 48 | (A.GpuVa + 0x100)));
    /* outside the objects, past one's end, inside the heap, misaligned, too long a timeout */
    CHECK(w64csf_submit(&I, Vm, A.GpuVa + 0x2000, 8, 100, &R) == STATUS_INVALID_PARAMETER);
    CHECK(w64csf_submit(&I, Vm, A.GpuVa + 0x1ff8, 0x10, 100, &R) == STATUS_INVALID_PARAMETER);
    CHECK(w64csf_submit(&I, Vm, H.FirstChunkVa, 8, 100, &R) == STATUS_INVALID_PARAMETER);
    CHECK(w64csf_submit(&I, Vm, A.GpuVa + 4, 8, 100, &R) == STATUS_INVALID_PARAMETER);
    CHECK(w64csf_submit(&I, Vm, A.GpuVa, 8, 5001, &R) == STATUS_INVALID_PARAMETER);
    /* a user-mode client in turn, then the kernel's again: each bound for its own job */
    CHECK(BoNew(U, 4096, 0, &Ub) == STATUS_SUCCESS);
    CHECK(Submit(U, Ub.GpuVa, 8, 100, &R) == STATUS_SUCCESS && R.Status == 0 && gBound == Client(U));
    CHECK(w64csf_submit(&I, Vm, A.GpuVa, 8, 100, &R) == STATUS_SUCCESS && R.Status == 0);
    CHECK(gBound == (GPU_CLIENT *)Vm);
    /* destroyed while bound: AS1 back at the driver's tables */
    w64csf_vm_destroy(&I, Vm);
    CHECK(gBound == NULL);
    /* not kept: not ready */
    CHECK(w64csf_vm_create(&I, &Vm) == STATUS_SUCCESS);
    CHECK(w64csf_bo_create(&I, Vm, 0x1000, 0, &A) == STATUS_SUCCESS);
    Ctx->Kept = FALSE;
    CHECK(w64csf_submit(&I, Vm, A.GpuVa, 8, 100, &R) == STATUS_DEVICE_NOT_READY);
    w64csf_vm_destroy(&I, Vm);
}

static void compute_job_runs_in_shared_buffer(void)
{
    UCHAR Buf[sizeof(W64GPU_RESULT) + 0x100] = { 0 };
    W64GPU_COMPUTE *J = (W64GPU_COMPUTE *)Buf;
    W64GPU_RESULT *R = (W64GPU_RESULT *)Buf;
    KSHIM_OBJ *F = NewFile();
    ULONG_PTR Info;
    ULONG64 Push = 0x1122334455667788ULL;
    ULONG Slot;

    Keep();
    gOnUserDoorbell = FillDataAndComplete;
    *J = (W64GPU_COMPUTE){ W64GPU_VERSION, 32, 1, 4, 8, { 2, 1, 1 }, 10, 0, 32 };
    memset(J + 1, 0x99, 32);                                           /* the shader */
    memcpy((UCHAR *)(J + 1) + 32, &Push, 8);
    memset((UCHAR *)(J + 1) + 40, 0x5a, 4);                            /* the input */
    CHECK(Ioctl(F, IOCTL_W64GPU_COMPUTE, Buf, sizeof(Buf), Buf, sizeof(Buf), &Info) == STATUS_SUCCESS);
    CHECK(Info == sizeof(W64GPU_RESULT) + 8 && R->Status == 0 && R->Sequence == gSeq);
    CHECK(*(ULONG *)(R + 1) == 0x600df00d && *(ULONG *)((UCHAR *)(R + 1) + 4) == 0);
    Slot = 1 + (gSeq - 1) % 15;
    CHECK(gDesc[Slot * 0x40 + 0x88 / 4] == 0x55667788u && gDesc[Slot * 0x40 + 0x8c / 4] == 0x11223344u);
    CHECK(gCode[31] == 0x99 && gCode[32] == 0 && gCode[127] == 0);
    CHECK(Ctx->Jobs == 1 && (gRingUsed & 63) == 0);
}

/* ---- driver ------------------------------------------------------------------------------------------------------- */

typedef struct { const char *Name; void (*Fn)(void); BOOLEAN Known; } TEST;
#define T(f) { #f, f, FALSE }
#define K(f) { #f, f, TRUE }

static const TEST gTests[] = {
    T(bo_create_rounds_to_pages_and_maps_each_page),
    T(bo_execute_flag_maps_read_only_and_executable),
    T(bo_addresses_never_overlap_and_start_on_2mib),
    T(bo_free_clears_entries_returns_pages_and_slot),
    T(bo_count_limit_then_reuse_after_free),
    T(bo_byte_quota_per_client),
    T(bo_create_free_cycles_do_not_exhaust_tables),
    T(bo_create_failures_give_back_everything),
    T(client_make_retry_links_root_to_level1),
    T(handle_close_frees_objects_heap_and_tables),
    T(driver_map_page_walks_four_levels_and_shares_tables),
    T(gpu_mem_table_is_bounded),
    T(heap_chunks_are_aligned_and_linked),
    T(heap_partial_failure_keeps_chunks_made),
    T(heap_grow_stops_at_chunk_limit),
    T(stream_pads_to_line_and_wraps_ring),
    T(stream_fits_its_command_array_at_every_alignment),
    T(stream_insert_never_goes_backwards),
    T(mmu_raw_status_without_fault_status_is_not_a_fault),
    T(mmu_fault_ends_job_restarts_and_frees_gpu_memory),
    T(fatal_stream_error_is_illegal_instruction),
    T(recoverable_fault_is_noted_and_acknowledged),
    T(stream_timeout_is_io_timeout_and_restarts),
    T(tiler_oom_gives_bound_client_a_chunk),
    T(tiler_oom_for_unknown_heap_times_out_in_50ms),
    T(bo_create_rejects_bad_input),
    T(heap_create_rejects_bad_input),
    T(submit_rejects_bad_input),
    T(submit_rejects_stream_longer_than_object),
    T(compute_rejects_bad_input_and_frees_its_copy),
    T(compute_job_runs_in_shared_buffer),
    T(kernel_interface_only_for_kernel_callers),
    T(kernel_vm_bos_are_kernel_mapped_and_freed_with_it),
    T(kernel_v2_cached_imports_free_and_heap_reset),
    T(kernel_submit_runs_streams_in_its_own_objects_only),
};

int main(void)
{
    unsigned i, Pass = 0, Fail = 0, Known = 0, Xpass = 0, N = sizeof(gTests) / sizeof(gTests[0]);

    setvbuf(stdout, NULL, _IONBF, 0);
    printf("Woa64Gpu host tests:\n");
    for (i = 0; i < N; i++) {
        int k, Leaks = 0;

        gTestFails = 0;
        Setup();
        gTests[i].Fn();
        Teardown();
        for (k = 0; k < KSHIM_KINDS; k++) {
            Leaks += kshim.Live[k];
            kshim.Live[k] = 0;
        }
        if (Leaks != 0) {
            printf("    %d allocation(s) not given back\n", Leaks);
            gTestFails++;
        }
        if (kshim.Errors != 0) {
            gTestFails++;
        }
        if (gTests[i].Known) {
            printf("  %s %s\n", gTestFails ? "KNOWN" : "XPASS", gTests[i].Name);
            gTestFails ? Known++ : Xpass++;
        } else {
            printf("  %s %s\n", gTestFails ? "FAIL " : "ok   ", gTests[i].Name);
            gTestFails ? Fail++ : Pass++;
        }
    }
    printf("summary: %u passed, %u failed, %u known failures, %u unexpectedly passing (of %u)\n", Pass, Fail, Known,
           Xpass, N);
    printf("%s\n", Fail ? "FAIL" : "PASS");
    return Fail != 0;
}

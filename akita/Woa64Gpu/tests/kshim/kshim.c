/*
 * kshim.c: the fake kernel behind kshim/ntifs.h and kshim/wdf.h.
 *
 * - Memory: pool, contiguous memory and MDL pages are host allocations counted per kind (kshim_live) so a test can
 *   check that an error path gave back what it took. Each page gets a fake physical address of its own; MDL pages are
 *   given non-adjacent ones, so code that assumes contiguity shows up. kshim_phys_to_va translates back.
 * - Faults on demand: kshim_fail_* make the next allocations of a kind fail.
 * - Registers: an MmMapIoSpace mapping is a zeroed host page range; READ/WRITE_REGISTER_ULONG inside it call the
 *   test's hooks with the physical address (no hook: plain memory).
 * - Time: a virtual clock (100 ns ticks) advanced only by stalls and timed waits; every advance calls kshim_poll.
 * - Mutexes count their holder depth; KMUTEX misuse is reported through kshim_error.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "wdf.h"
#include "kshim.h"
#include <stdio.h>
#include <stdlib.h>

KSHIM_STATE kshim;

void kshim_error(const char *What)
{
    if (kshim.Errors++ < 8) {
        printf("    kshim: %s\n", What);
    }
}

/* -- allocation registry: every host block with its fake physical address ---------------------------------------- */

#define REG_MOST 1024
static struct { PUCHAR Va; SIZE_T Bytes; ULONG64 Phys; int Kind; } gReg[REG_MOST];
/* MDL pages are one entry: page n of the host block is physical page Phys + 2n pages (a hole after each) */
#define PHYS_OF(i, off) (gReg[i].Kind == KSHIM_PAGE ? gReg[i].Phys + ((off) >> 12 << 13) + ((off) & 0xfff) : \
                         gReg[i].Phys + (off))
static ULONG64 gNextPhys = 0x80000000ULL;

static void Track(PVOID Va, SIZE_T Bytes, ULONG64 Phys, int Kind)
{
    int i;

    for (i = 0; i < REG_MOST; i++) {
        if (gReg[i].Va == NULL) {
            gReg[i].Va = (PUCHAR)Va;
            gReg[i].Bytes = Bytes;
            gReg[i].Phys = Phys;
            gReg[i].Kind = Kind;
            kshim.Live[Kind] += Kind == KSHIM_PAGE ? (LONG)(Bytes / PAGE_SIZE) : 1;
            return;
        }
    }
    kshim_error("registry full");
}

static int Untrack(PVOID Va, int Kind)
{
    int i;

    for (i = 0; i < REG_MOST; i++) {
        if (gReg[i].Va == (PUCHAR)Va && Va != NULL && gReg[i].Kind == Kind) {
            gReg[i].Va = NULL;
            kshim.Live[Kind] -= Kind == KSHIM_PAGE ? (LONG)(gReg[i].Bytes / PAGE_SIZE) : 1;
            return 1;
        }
    }
    kshim_error("free of something not allocated (or of the wrong kind)");
    return 0;
}

static ULONG64 NewPhys(SIZE_T Bytes)
{
    ULONG64 P = gNextPhys;

    gNextPhys += ((Bytes + PAGE_SIZE - 1) & ~(SIZE_T)(PAGE_SIZE - 1)) ;
    return P;
}

static PVOID PageAlloc(SIZE_T Bytes)
{
    PVOID P = aligned_alloc(PAGE_SIZE, (Bytes + PAGE_SIZE - 1) & ~(SIZE_T)(PAGE_SIZE - 1));

    if (P != NULL) {
        memset(P, 0xA5, Bytes);             /* not zeroed: the driver must zero what it hands out */
    }
    return P;
}

static int Fail(LONG *Countdown)
{
    if (*Countdown > 0 && --*Countdown == 0) {
        return 1;
    }
    return 0;
}

PVOID ExAllocatePoolWithTag(POOL_TYPE Type, SIZE_T Bytes, ULONG Tag)
{
    PVOID P;

    (void)Type;
    (void)Tag;
    if (Fail(&kshim.FailPool)) {
        return NULL;
    }
    P = malloc(Bytes ? Bytes : 1);
    if (P != NULL) {
        Track(P, Bytes, 0, KSHIM_POOL);
    }
    return P;
}

VOID ExFreePoolWithTag(PVOID P, ULONG Tag)
{
    (void)Tag;
    if (Untrack(P, KSHIM_POOL)) {
        free(P);
    }
}

VOID ExFreePool(PVOID P)
{
    ExFreePoolWithTag(P, 0);
}

PVOID MmAllocateContiguousMemorySpecifyCache(SIZE_T Bytes, PHYSICAL_ADDRESS Lo, PHYSICAL_ADDRESS Hi,
                                             PHYSICAL_ADDRESS Boundary, MEMORY_CACHING_TYPE Cache)
{
    PVOID P;
    ULONG64 Phys;

    (void)Boundary;
    (void)Cache;
    if (Fail(&kshim.FailContig)) {
        return NULL;
    }
    P = PageAlloc(Bytes);
    if (P == NULL) {
        return NULL;
    }
    Phys = NewPhys(Bytes);
    if ((LONGLONG)Phys < Lo.QuadPart || (LONGLONG)(Phys + Bytes - 1) > Hi.QuadPart) {
        kshim_error("contiguous memory outside the range asked for");
    }
    Track(P, Bytes, Phys, KSHIM_CONTIG);
    return P;
}

VOID MmFreeContiguousMemorySpecifyCache(PVOID Va, SIZE_T Bytes, MEMORY_CACHING_TYPE Cache)
{
    int i;

    (void)Cache;
    for (i = 0; i < REG_MOST; i++) {
        if (gReg[i].Va == (PUCHAR)Va && gReg[i].Kind == KSHIM_CONTIG && gReg[i].Bytes != Bytes) {
            kshim_error("contiguous free with a size other than allocated");
        }
    }
    if (Untrack(Va, KSHIM_CONTIG)) {
        free(Va);
    }
}

PHYSICAL_ADDRESS MmGetPhysicalAddress(const volatile void *Va)
{
    PHYSICAL_ADDRESS Pa = { 0 };
    const UCHAR *P = (const UCHAR *)Va;
    int i;

    for (i = 0; i < REG_MOST; i++) {
        if (gReg[i].Va != NULL && gReg[i].Kind != KSHIM_POOL && P >= gReg[i].Va && P < gReg[i].Va + gReg[i].Bytes) {
            Pa.QuadPart = (LONGLONG)PHYS_OF(i, (ULONG64)(P - gReg[i].Va));
            return Pa;
        }
    }
    kshim_error("MmGetPhysicalAddress of an unknown address");
    return Pa;
}

PVOID kshim_phys_to_va(ULONG64 Phys)
{
    int i;

    for (i = 0; i < REG_MOST; i++) {
        ULONG64 Off;

        if (gReg[i].Va == NULL || gReg[i].Kind == KSHIM_POOL || Phys < gReg[i].Phys) {
            continue;
        }
        Off = Phys - gReg[i].Phys;
        if (gReg[i].Kind == KSHIM_PAGE) {
            if ((Off >> 12) & 1) {
                continue;                   /* the hole after a page */
            }
            Off = (Off >> 13 << 12) + (Off & 0xfff);
        }
        if (Off < gReg[i].Bytes) {
            return gReg[i].Va + Off;
        }
    }
    return NULL;
}

/* -- MDLs: the pages are one host block; each page its own fake physical page, a page apart ----------------------- */

PMDL MmAllocatePagesForMdlEx(PHYSICAL_ADDRESS Lo, PHYSICAL_ADDRESS Hi, PHYSICAL_ADDRESS Skip, SIZE_T Bytes,
                             MEMORY_CACHING_TYPE Cache, ULONG Flags)
{
    SIZE_T Pages = (Bytes + PAGE_SIZE - 1) / PAGE_SIZE, i;
    ULONG64 Phys;
    PMDL Mdl;

    (void)Lo; (void)Hi; (void)Skip; (void)Cache; (void)Flags;
    if (Fail(&kshim.FailMdl)) {
        return NULL;
    }
    Mdl = (PMDL)ExAllocatePoolWithTag(NonPagedPoolNx, sizeof(MDL) + Pages * sizeof(PFN_NUMBER), 0);
    if (Mdl == NULL) {
        return NULL;
    }
    Mdl->Pages = (PUCHAR)PageAlloc(Pages * PAGE_SIZE);
    memset(Mdl->Pages, 0, Pages * PAGE_SIZE);       /* MmAllocatePagesForMdlEx gives zeroed pages */
    Mdl->ByteCount = (ULONG)(kshim.ShortMdl ? Bytes - PAGE_SIZE : Bytes);
    Mdl->PageCount = (ULONG)Pages;
    Mdl->Mappings = 0;
    Phys = NewPhys(Pages * 2 * PAGE_SIZE);
    for (i = 0; i < Pages; i++) {
        Mdl->Pfn[i] = (Phys >> 12) + 2 * i;
    }
    Track(Mdl->Pages, Pages * PAGE_SIZE, Phys, KSHIM_PAGE);
    return Mdl;
}

VOID MmFreePagesFromMdl(PMDL Mdl)
{
    if (Mdl->Mappings != 0) {
        kshim_error("MDL pages freed while still mapped");
    }
    Untrack(Mdl->Pages, KSHIM_PAGE);
    free(Mdl->Pages);
    Mdl->Pages = NULL;
}

PVOID MmMapLockedPagesSpecifyCache(PMDL Mdl, int Mode, MEMORY_CACHING_TYPE Cache, PVOID Base, ULONG Bug, ULONG Prio)
{
    (void)Cache; (void)Base; (void)Bug; (void)Prio;
    if (Mode == UserMode ? Fail(&kshim.FailUserMap) : Fail(&kshim.FailKernelMap)) {
        return NULL;
    }
    Mdl->Mappings++;
    return Mdl->Pages;
}

VOID MmUnmapLockedPages(PVOID Va, PMDL Mdl)
{
    if (Va != Mdl->Pages || Mdl->Mappings <= 0) {
        kshim_error("MmUnmapLockedPages of a mapping that does not exist");
        return;
    }
    Mdl->Mappings--;
}

/* -- register mappings -------------------------------------------------------------------------------------------- */

#define IO_MOST 16
static struct { PUCHAR Va; SIZE_T Bytes; ULONG64 Pa; } gIo[IO_MOST];

PVOID MmMapIoSpace(PHYSICAL_ADDRESS Pa, SIZE_T Bytes, MEMORY_CACHING_TYPE Cache)
{
    int i;

    (void)Cache;
    for (i = 0; i < IO_MOST; i++) {
        if (gIo[i].Va == NULL) {
            gIo[i].Va = (PUCHAR)calloc(1, Bytes);
            gIo[i].Bytes = Bytes;
            gIo[i].Pa = (ULONG64)Pa.QuadPart;
            kshim.Live[KSHIM_IO]++;
            return gIo[i].Va;
        }
    }
    return NULL;
}

VOID MmUnmapIoSpace(PVOID Va, SIZE_T Bytes)
{
    int i;

    for (i = 0; i < IO_MOST; i++) {
        if (gIo[i].Va == (PUCHAR)Va && Va != NULL) {
            if (gIo[i].Bytes != Bytes) {
                kshim_error("MmUnmapIoSpace with another size");
            }
            free(gIo[i].Va);
            gIo[i].Va = NULL;
            kshim.Live[KSHIM_IO]--;
            return;
        }
    }
    kshim_error("MmUnmapIoSpace of an unknown mapping");
}

PVOID kshim_io_va(ULONG64 Pa)
{
    int i;

    for (i = 0; i < IO_MOST; i++) {
        if (gIo[i].Va != NULL && Pa >= gIo[i].Pa && Pa - gIo[i].Pa < gIo[i].Bytes) {
            return gIo[i].Va + (Pa - gIo[i].Pa);
        }
    }
    return NULL;
}

static int IoPa(volatile ULONG *A, ULONG64 *Pa)
{
    PUCHAR P = (PUCHAR)A;
    int i;

    for (i = 0; i < IO_MOST; i++) {
        if (gIo[i].Va != NULL && P >= gIo[i].Va && P < gIo[i].Va + gIo[i].Bytes) {
            *Pa = gIo[i].Pa + (ULONG64)(P - gIo[i].Va);
            return 1;
        }
    }
    return 0;
}

ULONG READ_REGISTER_ULONG(volatile ULONG *Address)
{
    ULONG64 Pa;

    if (IoPa(Address, &Pa) && kshim.ReadHook != NULL) {
        kshim.ReadHook(Pa, (ULONG *)Address);
    }
    return *Address;
}

VOID WRITE_REGISTER_ULONG(volatile ULONG *Address, ULONG Value)
{
    ULONG64 Pa;

    if (IoPa(Address, &Pa) && kshim.WriteHook != NULL && kshim.WriteHook(Pa, (ULONG *)Address, Value)) {
        return;                             /* the hook took the write (a register with side effects) */
    }
    *Address = Value;
}

/* -- dispatcher objects and time ---------------------------------------------------------------------------------- */

static void Advance(LONGLONG Ticks)
{
    kshim.Now += Ticks;
    if (kshim.Poll != NULL) {
        kshim.Poll();
    }
}

VOID KeInitializeEvent(KEVENT *E, EVENT_TYPE Type, BOOLEAN State)
{
    E->Kind = 1;
    E->Sync = Type == SynchronizationEvent;
    E->Signaled = State;
}

VOID KeInitializeMutex(KMUTEX *M, ULONG Level)
{
    (void)Level;
    M->Kind = 2;
    M->Held = 0;
}

LONG KeSetEvent(KEVENT *E, LONG Increment, BOOLEAN Wait)
{
    LONG Old = E->Signaled;

    (void)Increment; (void)Wait;
    E->Signaled = 1;
    return Old;
}

VOID KeClearEvent(KEVENT *E)
{
    E->Signaled = 0;
}

LONG KeReleaseMutex(KMUTEX *M, BOOLEAN Wait)
{
    (void)Wait;
    if (M->Held <= 0) {
        kshim_error("KeReleaseMutex of a mutex not held");
        return 0;
    }
    M->Held--;
    return 0;
}

NTSTATUS KeWaitForSingleObject(PVOID Object, int Reason, int Mode, BOOLEAN Alertable, PLARGE_INTEGER Timeout)
{
    LONG Kind = *(LONG *)Object;

    (void)Reason; (void)Mode; (void)Alertable;
    if (Kind == 2) {
        ((KMUTEX *)Object)->Held++;         /* one thread: always ours */
        return STATUS_SUCCESS;
    }
    if (Kind == 1) {
        KEVENT *E = (KEVENT *)Object;

        if (!E->Signaled && Timeout != NULL) {
            Advance(Timeout->QuadPart < 0 ? -Timeout->QuadPart : 1);
        }
        if (E->Signaled) {
            if (E->Sync) {
                E->Signaled = 0;
            }
            return STATUS_SUCCESS;
        }
        if (Timeout == NULL) {
            kshim_error("untimed wait on an event nothing will set");
        }
        return STATUS_TIMEOUT;
    }
    kshim_error("wait on an unknown object");
    return STATUS_INVALID_PARAMETER;
}

NTSTATUS KeDelayExecutionThread(int Mode, BOOLEAN Alertable, PLARGE_INTEGER Interval)
{
    (void)Mode; (void)Alertable;
    Advance(Interval->QuadPart < 0 ? -Interval->QuadPart : 1);
    return STATUS_SUCCESS;
}

VOID KeStallExecutionProcessor(ULONG Us)
{
    Advance((LONGLONG)Us * 10);
}

LARGE_INTEGER KeQueryPerformanceCounter(PLARGE_INTEGER Freq)
{
    LARGE_INTEGER T;

    if (Freq != NULL) {
        Freq->QuadPart = 10000000;
    }
    T.QuadPart = kshim.Now;
    return T;
}

/* -- KMDF requests -------------------------------------------------------------------------------------------------- */

NTSTATUS WdfRequestRetrieveInputBuffer(WDFREQUEST R, size_t Min, PVOID *Buf, size_t *Len)
{
    if (R->InBuf == NULL || R->InLength < Min) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    *Buf = R->InBuf;
    if (Len != NULL) {
        *Len = R->InLength;
    }
    return STATUS_SUCCESS;
}

NTSTATUS WdfRequestRetrieveOutputBuffer(WDFREQUEST R, size_t Min, PVOID *Buf, size_t *Len)
{
    if (R->OutBuf == NULL || R->OutLength < Min) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    *Buf = R->OutBuf;
    if (Len != NULL) {
        *Len = R->OutLength;
    }
    return STATUS_SUCCESS;
}

VOID WdfRequestCompleteWithInformation(WDFREQUEST R, NTSTATUS Status, ULONG_PTR Info)
{
    if (R->Completed) {
        kshim_error("request completed twice");
    }
    R->Completed = TRUE;
    R->Status = Status;
    R->Information = Info;
}

VOID WdfRequestComplete(WDFREQUEST R, NTSTATUS Status)
{
    WdfRequestCompleteWithInformation(R, Status, 0);
}

KPROCESSOR_MODE WdfRequestGetRequestorMode(WDFREQUEST R) { return R->Mode; }
WDFFILEOBJECT WdfRequestGetFileObject(WDFREQUEST R) { return R->File; }
WDFDEVICE WdfIoQueueGetDevice(WDFQUEUE Q) { return Q->Parent; }
WDFDEVICE WdfFileObjectGetDevice(WDFFILEOBJECT F) { return F->Parent; }
WDFDEVICE WdfInterruptGetDevice(WDFINTERRUPT I) { return I->Parent; }
BOOLEAN WdfInterruptQueueDpcForIsr(WDFINTERRUPT I) { (void)I; return TRUE; }

NTSTATUS WdfDeviceEnqueueRequest(WDFDEVICE D, WDFREQUEST R)
{
    (void)D;
    R->Enqueued = TRUE;                     /* the test sends it on to the queue's handler itself */
    return STATUS_SUCCESS;
}

VOID WdfRequestGetParameters(WDFREQUEST R, WDF_REQUEST_PARAMETERS *P)
{
    P->Type = WdfRequestTypeDeviceControl;
    P->Parameters.DeviceIoControl.IoControlCode = R->Code;
}

/* -- stubs: referenced by the source, not reached by the tests ------------------------------------------------------ */

static NTSTATUS Unreached(const char *Name)
{
    char Msg[96];

    snprintf(Msg, sizeof(Msg), "%s called (not modelled)", Name);
    kshim_error(Msg);
    return STATUS_NOT_SUPPORTED;
}

void Woa64GpuHvcTrace(ULONG Tag, ULONG64 A, ULONG64 B) { (void)Tag; (void)A; (void)B; kshim.Traces++; }
VOID RtlInitUnicodeString(PUNICODE_STRING U, const void *S) { U->Buffer = (const WCHAR *)S; }
NTSTATUS ZwCreateFile(HANDLE *File, ACCESS_MASK A, OBJECT_ATTRIBUTES *Oa, IO_STATUS_BLOCK *Io, PLARGE_INTEGER Size,
                      ULONG Attr, ULONG Share, ULONG Disp, ULONG Options, PVOID Ea, ULONG EaLen)
{
    (void)A; (void)Oa; (void)Io; (void)Size; (void)Attr; (void)Share; (void)Disp; (void)Options; (void)Ea; (void)EaLen;
    *File = NULL;
    return STATUS_OBJECT_PATH_NOT_FOUND;    /* no firmware file on the host */
}
NTSTATUS ZwQueryInformationFile(HANDLE File, IO_STATUS_BLOCK *Io, PVOID Info, ULONG Len, int Class)
{ (void)File; (void)Io; (void)Info; (void)Len; (void)Class; return Unreached("ZwQueryInformationFile"); }
NTSTATUS ZwReadFile(HANDLE File, HANDLE Ev, PVOID Apc, PVOID Ctx, IO_STATUS_BLOCK *Io, PVOID Buf, ULONG Len,
                    PLARGE_INTEGER At, PULONG Key)
{ (void)File; (void)Ev; (void)Apc; (void)Ctx; (void)Io; (void)Buf; (void)Len; (void)At; (void)Key; return Unreached("ZwReadFile"); }
NTSTATUS ZwDeviceIoControlFile(HANDLE File, HANDLE Ev, PVOID Apc, PVOID Ctx, IO_STATUS_BLOCK *Io, ULONG Code,
                               PVOID In, ULONG InLen, PVOID Out, ULONG OutLen)
{ (void)File; (void)Ev; (void)Apc; (void)Ctx; (void)Io; (void)Code; (void)In; (void)InLen; (void)Out; (void)OutLen;
  return Unreached("ZwDeviceIoControlFile"); }
NTSTATUS ZwClose(HANDLE H) { (void)H; return STATUS_SUCCESS; }
NTSTATUS PsCreateSystemThread(HANDLE *Thread, ULONG Access, PVOID Oa, HANDLE Process, PVOID Cid,
                              KSTART_ROUTINE *Routine, PVOID Context)
{ (void)Thread; (void)Access; (void)Oa; (void)Process; (void)Cid; (void)Routine; (void)Context;
  return Unreached("PsCreateSystemThread"); }
NTSTATUS PsTerminateSystemThread(NTSTATUS Status) { (void)Status; return Unreached("PsTerminateSystemThread"); }
HANDLE PsGetCurrentProcessId(VOID) { return (HANDLE)(ULONG_PTR)4242; }
VOID WdfDeviceInitSetPnpPowerEventCallbacks(PWDFDEVICE_INIT I, WDF_PNPPOWER_EVENT_CALLBACKS *P) { (void)I; (void)P; }
VOID WdfDeviceInitSetFileObjectConfig(PWDFDEVICE_INIT I, WDF_FILEOBJECT_CONFIG *C, WDF_OBJECT_ATTRIBUTES *A)
{ (void)I; (void)C; (void)A; }
VOID WdfDeviceInitSetIoInCallerContextCallback(PWDFDEVICE_INIT I, PVOID Callback) { (void)I; (void)Callback; }
NTSTATUS WdfDeviceCreate(PWDFDEVICE_INIT *I, WDF_OBJECT_ATTRIBUTES *A, WDFDEVICE *D)
{ (void)I; (void)A; (void)D; return Unreached("WdfDeviceCreate"); }
NTSTATUS WdfInterruptCreate(WDFDEVICE D, WDF_INTERRUPT_CONFIG *C, WDF_OBJECT_ATTRIBUTES *A, WDFINTERRUPT *I)
{ (void)D; (void)C; (void)A; (void)I; return Unreached("WdfInterruptCreate"); }
NTSTATUS WdfDeviceCreateSymbolicLink(WDFDEVICE D, const UNICODE_STRING *Link)
{ (void)D; (void)Link; return Unreached("WdfDeviceCreateSymbolicLink"); }
NTSTATUS WdfIoQueueCreate(WDFDEVICE D, WDF_IO_QUEUE_CONFIG *C, WDF_OBJECT_ATTRIBUTES *A, WDFQUEUE *Q)
{ (void)D; (void)C; (void)A; (void)Q; return Unreached("WdfIoQueueCreate"); }
NTSTATUS WdfDriverCreate(PDRIVER_OBJECT O, PUNICODE_STRING Path, WDF_OBJECT_ATTRIBUTES *A, WDF_DRIVER_CONFIG *C,
                         WDFDRIVER *D)
{ (void)O; (void)Path; (void)A; (void)C; (void)D; return Unreached("WdfDriverCreate"); }
NTSTATUS WdfDriverOpenParametersRegistryKey(WDFDRIVER D, ULONG Access, WDF_OBJECT_ATTRIBUTES *A, WDFKEY *K)
{ (void)D; (void)Access; (void)A; (void)K; return Unreached("WdfDriverOpenParametersRegistryKey"); }
NTSTATUS WdfRegistryQueryULong(WDFKEY K, const UNICODE_STRING *Name, ULONG *Value)
{ (void)K; (void)Name; (void)Value; return Unreached("WdfRegistryQueryULong"); }
VOID WdfRegistryClose(WDFKEY K) { (void)K; }

/*
 * Woa64Replay.c: stage 3 step A of the GPU bring-up, the replay. dwm.exe's user-mode driver (Woa64GpuUmd.dll) sends
 * one replay job (..\Woa64Gpu\umd\w64rj.h) in W64UMD_ESC_REPLAY escapes; the first complete one of the boot runs here
 * on a system thread of its own, through Woa64Gpu.sys's kernel interface (..\Woa64Gpu\kmd\w64csf.h: Woa64Gpu stays
 * the owner of the GPU): an address space of ours, the job's buffers, its tiler heap, its stream submitted once with
 * the job's timeout. The rendered target, the result and the job itself go to C:\Data; the traces say how it went.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Nothing here touches the display path: the escape only copies (PASSIVE_LEVEL, the sender's thread) and the work is
 * done on our thread, which waits for the GPU at most the job's timeout (Woa64Gpu restarts the GPU after a job that
 * did not finish). Parameters\UmdConfig W64UMD_CFG_NO_REPLAY refuses every job.
 *
 * Trace tags (each once per boot, at most W64_RPL_TRACES lines in all):
 *   RPLR  job received: Kind<<32 | Bytes, Crc32<<32 | Flags
 *   RPLU  the UMD could not build one: reason (w64umd_esc.h), 0
 *   RPLX  refused or failed: reason<<32 | line, status       (reasons below)
 *   RPLB  buffers made: Buffers<<32 | Relocs, heap context VA
 *   RPLS  submitted: JobStatus<<32 | Microseconds, Fault<<32 | Extract
 *   RPLF  the job faulted: FaultAddress, Fault
 *   RPLC  the target: TargetCrc<<32 | Expected, Clear<<32 | Other
 *   RPLP  verdict: Pass<<32 | Sentinels, Stage<<32 | files written (bit 0 .bgra, 1 .res, 2 .job)
 *   RPLT  time: setup us<<32 | GPU jobs before, Restarts<<32 | HeapGrows
 */
#include "Woa64Display.h"
#include "../Woa64Gpu/umd/w64umd_esc.h"
#include "../Woa64Gpu/kmd/w64csf.h"
#define W64RJ_COPY(d, s, n) RtlCopyMemory((d), (s), (n))
#include "../Woa64Gpu/umd/w64rj_apply.h"

#define W64_RPL_TRACES          24
#define W64_RPL_TAG             'R46W'
#define W64_DWM_NAME            0x006578652E6D7764ull   /* "dwm.exe" */

/* RPLX reasons */
#define RPLX_SWITCHED_OFF       1       /* UmdConfig NO_REPLAY */
#define RPLX_NOT_DWM            2
#define RPLX_CHUNK              3       /* malformed piece (size, order, total) */
#define RPLX_MEMORY             4
#define RPLX_THREAD             5
#define RPLX_CHECK              6       /* w64rj_check failed: status = its code */
#define RPLX_OPEN               7       /* \??\Woa64Gpu */
#define RPLX_INTERFACE          8
#define RPLX_NOT_READY          9       /* the GPU is not up, or another tiler */
#define RPLX_VM                 10
#define RPLX_BO                 11
#define RPLX_HEAP               12
#define RPLX_SUBMIT             13

static volatile LONG    gRplTraces = W64_RPL_TRACES;
static KSPIN_LOCK       gRplLock;
static LONG             gRplState;      /* 0 waiting, 1 receiving, 2 running or done (the boot's one job) */
static UCHAR           *gRplBuf;
static ULONG            gRplTotal, gRplAt;

static VOID RplTrace(ULONG Tag, ULONG64 A, ULONG64 B)
{
    if (InterlockedDecrement(&gRplTraces) >= 0) {
        Woa64Trace(Tag, A, B);
    }
}
#define RPL_TRACE(t, a, b) RplTrace(TAG4(t[0], t[1], t[2], t[3]), (ULONG64)(a), (ULONG64)(b))
#define RPL_FAIL(why, st) RPL_TRACE("RPLX", ((ULONG64)(why) << 32) | __LINE__, (ULONG)(st))

static ULONG64 Us(VOID)
{
    return (ULONG64)KeQueryInterruptTime() / 10;
}

/* \??\C:\Data\Woa64Replay-A<kind - 1>.<ext> (a kind the job checker refused: A9) */
static NTSTATUS RplWrite(ULONG Kind, const WCHAR *Ext, const VOID *Data, ULONG Size)
{
    static const WCHAR Prefix[] = L"\\??\\C:\\Data\\Woa64Replay-A";
    WCHAR Path[64];
    UNICODE_STRING U;
    OBJECT_ATTRIBUTES Oa;
    IO_STATUS_BLOCK Io;
    HANDLE h;
    NTSTATUS Status;
    ULONG n = ARRAYSIZE(Prefix) - 1, i;

    RtlCopyMemory(Path, Prefix, n * sizeof(WCHAR));
    Path[n++] = (WCHAR)(L'0' + (Kind == W64RJ_KIND_A0 || Kind == W64RJ_KIND_A1 ? Kind - 1 : 9));
    Path[n++] = L'.';
    for (i = 0; Ext[i] != 0 && n < ARRAYSIZE(Path) - 1; i++) {
        Path[n++] = Ext[i];
    }
    Path[n] = 0;
    RtlInitUnicodeString(&U, Path);
    InitializeObjectAttributes(&Oa, &U, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    Status = ZwCreateFile(&h, GENERIC_WRITE | SYNCHRONIZE, &Oa, &Io, NULL, FILE_ATTRIBUTE_NORMAL, 0, FILE_OVERWRITE_IF,
                          FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE | FILE_WRITE_THROUGH, NULL, 0);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Status = ZwWriteFile(h, NULL, NULL, NULL, &Io, (PVOID)Data, Size, NULL, NULL);
    if (NT_SUCCESS(Status) && Io.Information != Size) {
        Status = STATUS_DISK_FULL;
    }
    ZwClose(h);
    return Status;
}

/* the job, start to end (our thread, PASSIVE_LEVEL) */
static VOID RplRun(UCHAR *Job, ULONG Bytes)
{
    W64CSF_INTERFACE If;
    W64CSF_VM *Vm = NULL;
    W64CSF_BO Bo[W64RJ_BUFFERS_MOST];
    UCHAR *Cpu[W64RJ_BUFFERS_MOST];
    ULONG64 Va[W64RJ_BUFFERS_MOST], T0 = Us();
    W64GPU_INFO Info, After;
    W64GPU_HEAP Heap;
    W64GPU_RESULT R;
    W64RJ_RESULT Res;
    W64RJ_VIEW V;
    const W64RJ_HEADER *H = (const W64RJ_HEADER *)Job;
    UNICODE_STRING U;
    OBJECT_ATTRIBUTES Oa;
    IO_STATUS_BLOCK Io;
    HANDLE Gpu = NULL;
    UCHAR *Target = NULL;
    ULONG i, Files = 0, TargetBytes = 0;
    NTSTATUS Status;
    int Check;

    RtlZeroMemory(&Res, sizeof(Res));
    RtlZeroMemory(&Heap, sizeof(Heap));
    RtlZeroMemory(&R, sizeof(R));
    RtlZeroMemory(&Info, sizeof(Info));
    RtlZeroMemory(&After, sizeof(After));
    Res.Magic = W64RJ_RESULT_MAGIC;
    Res.Kind = H->Kind;
    Res.Stage = W64RJ_S_RECEIVED;
    RPL_TRACE("RPLR", ((ULONG64)H->Kind << 32) | Bytes, ((ULONG64)H->Crc32 << 32) | H->Flags);

    Check = w64rj_check(Job, Bytes, &V);
    if (Check != 0) {
        Res.Stage = -W64RJ_S_CHECKED;
        Res.Status = Check;
        RPL_FAIL(RPLX_CHECK, Check);
        goto Done;
    }
    Res.Stage = W64RJ_S_CHECKED;

    /* Woa64Gpu's kernel interface */
    RtlInitUnicodeString(&U, L"\\??\\Woa64Gpu");
    InitializeObjectAttributes(&Oa, &U, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    Status = ZwCreateFile(&Gpu, GENERIC_READ | GENERIC_WRITE | SYNCHRONIZE, &Oa, &Io, NULL, 0, 0, FILE_OPEN,
                          FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0);
    if (!NT_SUCCESS(Status)) {
        Gpu = NULL;
        Res.Stage = -W64RJ_S_INTERFACE;
        Res.Status = Status;
        RPL_FAIL(RPLX_OPEN, Status);
        goto Done;
    }
    RtlZeroMemory(&If, sizeof(If));
    Status = ZwDeviceIoControlFile(Gpu, NULL, NULL, NULL, &Io, IOCTL_W64GPU_KERNEL_INTERFACE, NULL, 0, &If, sizeof(If));
    if (NT_SUCCESS(Status) && (If.Size != sizeof(If) || If.Version != W64CSF_VERSION || If.Submit == NULL)) {
        Status = STATUS_REVISION_MISMATCH;
    }
    if (NT_SUCCESS(Status)) {
        Status = w64csf_info(&If, &Info);
    }
    if (!NT_SUCCESS(Status)) {
        Res.Stage = -W64RJ_S_INTERFACE;
        Res.Status = Status;
        RPL_FAIL(RPLX_INTERFACE, Status);
        goto Done;
    }
    Res.GpuJobsBefore = Info.Jobs;
    if (!Info.Ready || (H->TilerFeatures != 0 && Info.TilerFeatures != H->TilerFeatures)) {
        Res.Stage = -W64RJ_S_INTERFACE;
        Res.Status = Info.Ready ? STATUS_REVISION_MISMATCH : STATUS_DEVICE_NOT_READY;
        RPL_FAIL(RPLX_NOT_READY, ((ULONG64)Info.TilerFeatures << 8) | Info.Ready);
        goto Done;
    }
    Res.Stage = W64RJ_S_INTERFACE;

    /* our address space, the job's buffers and heap, filled and relocated */
    Status = w64csf_vm_create(&If, &Vm);
    if (!NT_SUCCESS(Status)) {
        Vm = NULL;
        Res.Stage = -W64RJ_S_BUFFERS;
        Res.Status = Status;
        RPL_FAIL(RPLX_VM, Status);
        goto Done;
    }
    for (i = 0; i < H->Buffers; i++) {
        Status = w64csf_bo_create(&If, Vm, V.Buf[i].Bytes,
                                  (V.Buf[i].Flags & W64RJ_B_EXECUTE) ? W64CSF_BO_EXECUTE : 0, &Bo[i]);
        if (!NT_SUCCESS(Status)) {
            Res.Stage = -W64RJ_S_BUFFERS;
            Res.Status = Status;
            RPL_FAIL(RPLX_BO, ((ULONG64)i << 32) | (ULONG)Status);
            goto Done;
        }
        Cpu[i] = (UCHAR *)Bo[i].Cpu;
        Va[i] = Bo[i].GpuVa;
    }
    if (H->HeapChunks != 0) {
        Status = w64csf_heap_create(&If, Vm, H->HeapChunkBytes, H->HeapChunks, &Heap);
        if (!NT_SUCCESS(Status)) {
            Res.Stage = -W64RJ_S_BUFFERS;
            Res.Status = Status;
            RPL_FAIL(RPLX_HEAP, Status);
            goto Done;
        }
    }
    Res.Stage = W64RJ_S_BUFFERS;
    RPL_TRACE("RPLB", ((ULONG64)H->Buffers << 32) | H->Relocs, Heap.ContextVa);
    w64rj_load(&V, Cpu, Va, Heap.ContextVa, Heap.FirstChunkVa);
    KeMemoryBarrier();
    Res.Stage = W64RJ_S_RELOCATED;
    Res.SetupUs = (ULONG)(Us() - T0);

    /* the one submission */
    Status = w64csf_submit(&If, Vm, Va[H->StreamBuffer] + H->StreamOffset, H->StreamBytes, H->TimeoutMs, &R);
    Res.Status = Status;
    Res.JobStatus = R.Status;
    Res.Microseconds = R.Microseconds;
    Res.Fault = R.Fault;
    Res.Extract = R.Extract;
    Res.FaultAddress = R.FaultAddress;
    if (!NT_SUCCESS(Status)) {
        Res.Stage = -W64RJ_S_SUBMITTED;
        RPL_FAIL(RPLX_SUBMIT, Status);
        goto Done;
    }
    Res.Stage = W64RJ_S_SUBMITTED;
    RPL_TRACE("RPLS", ((ULONG64)(ULONG)R.Status << 32) | R.Microseconds, ((ULONG64)R.Fault << 32) | R.Extract);
    if (R.Status != 0 || R.FaultAddress != 0) {
        RPL_TRACE("RPLF", R.FaultAddress, R.Fault);
    }
    (VOID)w64csf_info(&If, &After);
    Res.Restarts = After.Restarts;

    /* the target, read back whatever the job's status (what it wrote so far is the evidence) */
    TargetBytes = H->TargetStride * H->TargetHeight;
    Target = (UCHAR *)ExAllocatePoolWithTag(NonPagedPoolNx, TargetBytes, W64_RPL_TAG);
    if (Target != NULL) {
        RtlCopyMemory(Target, Cpu[H->TargetBuffer], TargetBytes);
        w64rj_stats(H, Target, &Res);
        RPL_TRACE("RPLC", ((ULONG64)Res.TargetCrc << 32) | Res.Expected, ((ULONG64)Res.Clear << 32) | Res.Other);
    } else {
        RPL_FAIL(RPLX_MEMORY, TargetBytes);
    }
    Res.Stage = W64RJ_S_DONE;

Done:
    if (Vm != NULL) {
        w64csf_vm_destroy(&If, Vm);
    }
    if (Gpu != NULL) {
        ZwClose(Gpu);
    }
    Res.Pass = Target != NULL ? w64rj_passed(H, &Res) : 0;
    if (Target != NULL && NT_SUCCESS(RplWrite(H->Kind, L"bgra", Target, TargetBytes))) {
        Files |= 1;
    }
    if (NT_SUCCESS(RplWrite(H->Kind, L"res", &Res, sizeof(Res)))) {
        Files |= 2;
    }
    if (NT_SUCCESS(RplWrite(H->Kind, L"job", Job, Bytes))) {
        Files |= 4;
    }
    RPL_TRACE("RPLP", ((ULONG64)Res.Pass << 32) | Res.Sentinels, ((ULONG64)(ULONG)Res.Stage << 32) | Files);
    RPL_TRACE("RPLT", ((ULONG64)Res.SetupUs << 32) | Res.GpuJobsBefore, ((ULONG64)After.Restarts << 32) | After.HeapGrows);
    if (Target != NULL) {
        ExFreePoolWithTag(Target, W64_RPL_TAG);
    }
}

static VOID W64ReplayThread(PVOID Context)
{
    UNREFERENCED_PARAMETER(Context);
    RplRun(gRplBuf, gRplTotal);
    ExFreePoolWithTag(gRplBuf, W64_RPL_TAG);
    gRplBuf = NULL;
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* a piece of the job (escape W64UMD_ESC_REPLAY, PASSIVE_LEVEL, the sender's thread): copied; the last one starts the
 * thread. Name: the sending process's first 8 characters */
NTSTATUS W64ReplayEscape(const DXGKARG_ESCAPE *p, ULONG Size, BOOLEAN User, ULONG64 Name)
{
    W64UMD_CHUNK *C;
    UCHAR *Buf = NULL;
    NTSTATUS Status = STATUS_SUCCESS;
    BOOLEAN Start = FALSE;
    OBJECT_ATTRIBUTES Oa;
    HANDLE Thread;
    KIRQL Irql;

    if (gUmdConfig & W64UMD_CFG_NO_REPLAY) {
        if (InterlockedCompareExchange(&gRplState, 2, 0) == 0) {
            RPL_FAIL(RPLX_SWITCHED_OFF, 0);
        }
        return STATUS_NOT_SUPPORTED;
    }
    if (Name != W64_DWM_NAME) {
        RPL_FAIL(RPLX_NOT_DWM, (ULONG)Name);
        return STATUS_ACCESS_DENIED;
    }
    if (Size < sizeof(W64UMD_CHUNK) || Size > sizeof(W64UMD_CHUNK) + W64UMD_CHUNK_DATA) {
        RPL_FAIL(RPLX_CHUNK, Size);
        return STATUS_INVALID_PARAMETER;
    }
    C = (W64UMD_CHUNK *)ExAllocatePoolWithTag(NonPagedPoolNx, Size, W64_RPL_TAG);
    if (C == NULL) {
        return STATUS_NO_MEMORY;
    }
    __try {
        if (User) {
            ProbeForRead(p->pPrivateDriverData, Size, sizeof(UCHAR));
        }
        RtlCopyMemory(C, p->pPrivateDriverData, Size);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ExFreePoolWithTag(C, W64_RPL_TAG);
        return STATUS_INVALID_PARAMETER;
    }
    if (C->Size != Size || C->Length != Size - sizeof(*C) || C->Total > W64UMD_REPLAY_LIMIT ||
        C->Offset > C->Total || C->Length > C->Total - C->Offset || (C->Total != 0 && C->Length == 0)) {
        RPL_FAIL(RPLX_CHUNK, ((ULONG64)C->Offset << 32) | C->Total);
        ExFreePoolWithTag(C, W64_RPL_TAG);
        return STATUS_INVALID_PARAMETER;
    }
    if (C->Total == 0) {
        /* the UMD could not build its job: told once */
        if (InterlockedCompareExchange(&gRplState, 2, 0) == 0) {
            RPL_TRACE("RPLU", C->Reserved, 0);
        }
        ExFreePoolWithTag(C, W64_RPL_TAG);
        return STATUS_SUCCESS;
    }
    if (C->Offset == 0 && gRplState == 0) {
        Buf = (UCHAR *)ExAllocatePoolWithTag(NonPagedPoolNx, C->Total, W64_RPL_TAG);
        if (Buf == NULL) {
            RPL_FAIL(RPLX_MEMORY, C->Total);
            ExFreePoolWithTag(C, W64_RPL_TAG);
            return STATUS_NO_MEMORY;
        }
    }
    KeAcquireSpinLock(&gRplLock, &Irql);
    if (Buf != NULL && gRplState == 0) {
        gRplState = 1;
        gRplBuf = Buf;
        gRplTotal = C->Total;
        gRplAt = 0;
        Buf = NULL;
    }
    if (gRplState != 1) {
        Status = STATUS_NOT_SUPPORTED;                  /* the boot's job came already (or never will) */
    } else if (C->Total != gRplTotal || C->Offset != gRplAt) {
        Status = STATUS_INVALID_PARAMETER;
    } else {
        RtlCopyMemory(gRplBuf + gRplAt, C + 1, C->Length);
        gRplAt += C->Length;
        if (gRplAt == gRplTotal) {
            gRplState = 2;
            Start = TRUE;
        }
    }
    KeReleaseSpinLock(&gRplLock, Irql);
    if (Status == STATUS_INVALID_PARAMETER) {
        RPL_FAIL(RPLX_CHUNK, ((ULONG64)C->Offset << 32) | gRplAt);
    }
    ExFreePoolWithTag(C, W64_RPL_TAG);
    if (Buf != NULL) {
        ExFreePoolWithTag(Buf, W64_RPL_TAG);
    }
    if (Start) {
        InitializeObjectAttributes(&Oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
        Status = PsCreateSystemThread(&Thread, THREAD_ALL_ACCESS, &Oa, NULL, NULL, W64ReplayThread, NULL);
        if (NT_SUCCESS(Status)) {
            ZwClose(Thread);
        } else {
            RPL_FAIL(RPLX_THREAD, Status);
            ExFreePoolWithTag(gRplBuf, W64_RPL_TAG);
            gRplBuf = NULL;
        }
    }
    return Status;
}

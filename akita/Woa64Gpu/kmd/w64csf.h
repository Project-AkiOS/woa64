/*
 * w64csf.h: Woa64Gpu's interface for other kernel drivers (Woa64Display). Woa64Gpu.sys stays the only owner of the
 * GPU (its ACPI device, registers, interrupt, firmware, the kept command stream group); another driver gets a table of
 * direct calls into it and makes GPU address spaces of its own there, as a user-mode client of \\.\Woa64Gpu does
 * (w64gpu.h), but with buffer objects mapped into the kernel instead of a process.
 *
 * Getting the table: open \??\Woa64Gpu from a system thread (ZwCreateFile, OBJ_KERNEL_HANDLE) and send
 * IOCTL_W64GPU_KERNEL_INTERFACE with ZwDeviceIoControlFile (no input; output: W64CSF_INTERFACE). A user-mode caller
 * is refused. Keep the handle open while the table is used (the driver cannot unload under it) and destroy every
 * address space made through it before closing the handle.
 *
 * The calls (all at PASSIVE_LEVEL, each taking the driver's lock; none may be made from a time-critical path: a
 * submission waits for its job, up to its timeout):
 *   w64csf_info        the GPU's state (W64GPU_INFO, as IOCTL_W64GPU_INFO)
 *   w64csf_vm_create   a GPU address space of the caller's (its addresses from W64GPU_CLIENT_VA up)
 *   w64csf_vm_destroy  it and everything in it (buffer objects, heap, tables)
 *   w64csf_bo_create   zeroed pages, mapped for the GPU (W64CSF_BO_EXECUTE: read-only and executable) and into the
 *                      kernel (write-combined, Cpu), at most W64CSF_BO_MOST bytes; all of one space at most
 *                      W64GPU_CLIENT_MOST
 *   w64csf_heap_create the space's tiler heap (one, as IOCTL_W64GPU_HEAP)
 *   w64csf_submit      a command stream inside one of the space's buffer objects, called from the driver's ring as
 *                      IOCTL_W64GPU_SUBMIT's are: done, or a fault / fatal stream error / timeout, after which the
 *                      driver has restarted the GPU (W64GPU_RESULT says which)
 * Version 2 adds:
 *   W64CSF_BO_CACHED   (w64csf_bo_create) the kernel's mapping cached. The GPU does not snoop the processors' caches:
 *                      what the processors wrote reaches it only after w64csf_cache_sync over it (before the submit),
 *                      and what it wrote is read right only after w64csf_cache_sync over it (after the submit) with
 *                      nothing read in between. Made clean (its zeroes in memory). Without the flag: write-combined,
 *                      no syncs (and slow to read)
 *   w64csf_bo_import   pages that are not the driver's (an allocation's memory, a physically contiguous carve-out)
 *                      mapped for the GPU at a new address of the space; not counted in the space's bytes, never
 *                      freed by the driver, no kernel mapping (Cpu NULL). The caller keeps them valid (and cleans the
 *                      processors' caches over them) while a job may read them
 *   w64csf_bo_free     one buffer object or import gone from the space (its address and tables serve the next)
 *   w64csf_cache_sync  clean and invalidate the processors' data caches over a kernel address range (any IRQL)
 *   w64csf_heap_reset  the space's tiler heap as made: its context zeroed, every chunk (grown ones too) in the list
 *                      again; for a space kept across jobs, between them (no job running)
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#pragma once

#include "w64gpu.h"

#define IOCTL_W64GPU_KERNEL_INTERFACE CTL_CODE(W64GPU_DEVICE_TYPE, 0x806, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

#define W64CSF_VERSION          2u
#define W64CSF_BO_EXECUTE       W64GPU_BO_EXECUTE
#define W64CSF_BO_CACHED        0x100u          /* bo_create: the kernel's mapping cached (syncs needed) */
#define W64CSF_BO_READONLY      0x200u          /* bo_import: the GPU only reads the pages */
#define W64CSF_IMPORT_MOST      (64u * 1024 * 1024 / 4096)      /* pages of one import */
#define W64CSF_BO_MOST          0x2000000u      /* bytes of one kernel buffer object (a 1440 x 3200 BGRA8 target fits) */

typedef struct _W64CSF_VM W64CSF_VM;            /* opaque */

typedef struct _W64CSF_BO {
    ULONG64 GpuVa;              /* in the space; 2 MiB aligned */
    PVOID   Cpu;                /* the kernel's mapping (write-combined) */
    ULONG   Bytes;              /* rounded up to pages */
    ULONG   Flags;
} W64CSF_BO;

typedef struct _W64CSF_INTERFACE {
    ULONG   Size;               /* sizeof(W64CSF_INTERFACE) */
    ULONG   Version;            /* W64CSF_VERSION */
    PVOID   Device;             /* the first argument of every call */
    NTSTATUS (*Info)(PVOID Device, W64GPU_INFO *Out);
    NTSTATUS (*VmCreate)(PVOID Device, W64CSF_VM **Vm);
    VOID     (*VmDestroy)(PVOID Device, W64CSF_VM *Vm);
    NTSTATUS (*BoCreate)(PVOID Device, W64CSF_VM *Vm, ULONG Bytes, ULONG Flags, W64CSF_BO *Out);
    NTSTATUS (*HeapCreate)(PVOID Device, W64CSF_VM *Vm, ULONG ChunkBytes, ULONG Chunks, W64GPU_HEAP *Out);
    NTSTATUS (*Submit)(PVOID Device, W64CSF_VM *Vm, ULONG64 StreamVa, ULONG StreamBytes, ULONG TimeoutMs,
                       W64GPU_RESULT *Out);
    /* version 2 */
    NTSTATUS (*BoImport)(PVOID Device, W64CSF_VM *Vm, const PFN_NUMBER *Pfn, ULONG Pages, ULONG Flags,
                         W64CSF_BO *Out);
    NTSTATUS (*BoFree)(PVOID Device, W64CSF_VM *Vm, ULONG64 GpuVa);
    VOID     (*CacheSync)(PVOID Device, PVOID Va, SIZE_T Bytes);
    NTSTATUS (*HeapReset)(PVOID Device, W64CSF_VM *Vm, W64GPU_HEAP *Out);
} W64CSF_INTERFACE;

static __inline NTSTATUS w64csf_info(const W64CSF_INTERFACE *I, W64GPU_INFO *Out)
{
    return I->Info(I->Device, Out);
}

static __inline NTSTATUS w64csf_vm_create(const W64CSF_INTERFACE *I, W64CSF_VM **Vm)
{
    return I->VmCreate(I->Device, Vm);
}

static __inline VOID w64csf_vm_destroy(const W64CSF_INTERFACE *I, W64CSF_VM *Vm)
{
    I->VmDestroy(I->Device, Vm);
}

static __inline NTSTATUS w64csf_bo_create(const W64CSF_INTERFACE *I, W64CSF_VM *Vm, ULONG Bytes, ULONG Flags,
                                          W64CSF_BO *Out)
{
    return I->BoCreate(I->Device, Vm, Bytes, Flags, Out);
}

static __inline NTSTATUS w64csf_heap_create(const W64CSF_INTERFACE *I, W64CSF_VM *Vm, ULONG ChunkBytes, ULONG Chunks,
                                            W64GPU_HEAP *Out)
{
    return I->HeapCreate(I->Device, Vm, ChunkBytes, Chunks, Out);
}

static __inline NTSTATUS w64csf_bo_import(const W64CSF_INTERFACE *I, W64CSF_VM *Vm, const PFN_NUMBER *Pfn,
                                          ULONG Pages, ULONG Flags, W64CSF_BO *Out)
{
    return I->BoImport(I->Device, Vm, Pfn, Pages, Flags, Out);
}

static __inline NTSTATUS w64csf_bo_free(const W64CSF_INTERFACE *I, W64CSF_VM *Vm, ULONG64 GpuVa)
{
    return I->BoFree(I->Device, Vm, GpuVa);
}

static __inline VOID w64csf_cache_sync(const W64CSF_INTERFACE *I, PVOID Va, SIZE_T Bytes)
{
    I->CacheSync(I->Device, Va, Bytes);
}

static __inline NTSTATUS w64csf_heap_reset(const W64CSF_INTERFACE *I, W64CSF_VM *Vm, W64GPU_HEAP *Out)
{
    return I->HeapReset(I->Device, Vm, Out);
}

static __inline NTSTATUS w64csf_submit(const W64CSF_INTERFACE *I, W64CSF_VM *Vm, ULONG64 StreamVa, ULONG StreamBytes,
                                       ULONG TimeoutMs, W64GPU_RESULT *Out)
{
    return I->Submit(I->Device, Vm, StreamVa, StreamBytes, TimeoutMs, Out);
}

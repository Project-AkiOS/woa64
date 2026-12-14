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
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#pragma once

#include "w64gpu.h"

#define IOCTL_W64GPU_KERNEL_INTERFACE CTL_CODE(W64GPU_DEVICE_TYPE, 0x806, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

#define W64CSF_VERSION          1u
#define W64CSF_BO_EXECUTE       W64GPU_BO_EXECUTE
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

static __inline NTSTATUS w64csf_submit(const W64CSF_INTERFACE *I, W64CSF_VM *Vm, ULONG64 StreamVa, ULONG StreamBytes,
                                       ULONG TimeoutMs, W64GPU_RESULT *Out)
{
    return I->Submit(I->Device, Vm, StreamVa, StreamBytes, TimeoutMs, Out);
}

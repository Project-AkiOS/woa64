/*
 * kshim/ntifs.h: a minimal fake of the kernel declarations Woa64Gpu.c uses, so that the driver source compiles
 * unmodified on a Linux host (LP64: every Windows integer type is given its LLP64 width explicitly).
 * Only what the host tests need; everything else the source references is a stub in kshim.c.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>

typedef void VOID, *PVOID;
typedef uint8_t UCHAR, BOOLEAN, *PUCHAR;
typedef char CHAR;
typedef int32_t LONG, NTSTATUS;
typedef uint32_t ULONG, *PULONG, UINT;
typedef int64_t LONGLONG;
typedef uint64_t ULONG64, ULONGLONG, ULONG_PTR, SIZE_T, PFN_NUMBER, *PPFN_NUMBER;
typedef uint16_t WCHAR;
typedef const WCHAR *PCWSTR;
typedef void *HANDLE;
typedef ULONG ACCESS_MASK;
typedef UCHAR KPROCESSOR_MODE;

#define TRUE 1
#define FALSE 0
#define UNREFERENCED_PARAMETER(p) ((void)(p))
#define NT_SUCCESS(s) ((NTSTATUS)(s) >= 0)

#define STATUS_SUCCESS                  ((NTSTATUS)0x00000000)
#define STATUS_TIMEOUT                  ((NTSTATUS)0x00000102)
#define STATUS_PENDING                  ((NTSTATUS)0x00000103)
#define STATUS_END_OF_FILE              ((NTSTATUS)0xC0000011)
#define STATUS_ACCESS_VIOLATION         ((NTSTATUS)0xC0000005)
#define STATUS_INVALID_PARAMETER        ((NTSTATUS)0xC000000D)
#define STATUS_INVALID_DEVICE_REQUEST   ((NTSTATUS)0xC0000010)
#define STATUS_ILLEGAL_INSTRUCTION      ((NTSTATUS)0xC000001D)
#define STATUS_BUFFER_TOO_SMALL         ((NTSTATUS)0xC0000023)
#define STATUS_ACCESS_DENIED            ((NTSTATUS)0xC0000022)
#define STATUS_OBJECT_NAME_NOT_FOUND    ((NTSTATUS)0xC0000034)
#define STATUS_OBJECT_NAME_COLLISION    ((NTSTATUS)0xC0000035)
#define STATUS_OBJECT_PATH_NOT_FOUND    ((NTSTATUS)0xC000003A)
#define STATUS_QUOTA_EXCEEDED           ((NTSTATUS)0xC0000044)
#define STATUS_INSUFFICIENT_RESOURCES   ((NTSTATUS)0xC000009A)
#define STATUS_DEVICE_NOT_READY         ((NTSTATUS)0xC00000A3)
#define STATUS_NOT_SUPPORTED            ((NTSTATUS)0xC00000BB)
#define STATUS_NOT_FOUND                ((NTSTATUS)0xC0000225)
#define STATUS_IO_TIMEOUT               ((NTSTATUS)0xC00000B5)

typedef union _LARGE_INTEGER { LONGLONG QuadPart; } LARGE_INTEGER, PHYSICAL_ADDRESS, *PLARGE_INTEGER;

#define PAGE_SIZE 4096u
#define CTL_CODE(t, f, m, a) (((t) << 16) | ((a) << 14) | ((f) << 2) | (m))
#define METHOD_BUFFERED 0
#define FILE_READ_ACCESS 1
#define FILE_WRITE_ACCESS 2

/* structured exception handling: the host never raises, so the handler is never taken */
#define __try if (1)
#define __except(filter) else if (0)
#define EXCEPTION_EXECUTE_HANDLER 1

/* memory */
typedef enum { NonPagedPoolNx = 512 } POOL_TYPE;
typedef enum { MmNonCached = 0, MmCached = 1, MmWriteCombined = 2 } MEMORY_CACHING_TYPE;
enum { KernelMode = 0, UserMode = 1 };
#define NormalPagePriority 16
#define MdlMappingNoExecute 0x40000000
#define MM_ALLOCATE_FULLY_REQUIRED 4

typedef struct _MDL {
    ULONG ByteCount;
    ULONG PageCount;        /* pages allocated (ByteCount may say less: kshim.ShortMdl) */
    LONG Mappings;          /* live MmMapLockedPagesSpecifyCache mappings */
    PUCHAR Pages;           /* host memory behind the pages (contiguous on the host, not "physically") */
    PFN_NUMBER Pfn[];
} MDL, *PMDL;

PVOID ExAllocatePoolWithTag(POOL_TYPE Type, SIZE_T Bytes, ULONG Tag);
typedef ULONG64 POOL_FLAGS;
#define POOL_FLAG_NON_PAGED 0x0000000000000040ULL
#define POOL_FLAG_PAGED     0x0000000000000100ULL
PVOID ExAllocatePool2(POOL_FLAGS Flags, SIZE_T Bytes, ULONG Tag);   /* zeroed, as the kernel's is */
VOID ExFreePoolWithTag(PVOID P, ULONG Tag);
VOID ExFreePool(PVOID P);
#define RtlZeroMemory(d, n) memset((d), 0, (n))
#define RtlCopyMemory(d, s, n) memcpy((d), (s), (n))
#define RtlSecureZeroMemory(d, n) memset((void *)(d), 0, (n))

PVOID MmAllocateContiguousMemorySpecifyCache(SIZE_T Bytes, PHYSICAL_ADDRESS Lo, PHYSICAL_ADDRESS Hi,
                                             PHYSICAL_ADDRESS Boundary, MEMORY_CACHING_TYPE Cache);
VOID MmFreeContiguousMemorySpecifyCache(PVOID Va, SIZE_T Bytes, MEMORY_CACHING_TYPE Cache);
PHYSICAL_ADDRESS MmGetPhysicalAddress(const volatile void *Va);
PVOID MmMapIoSpace(PHYSICAL_ADDRESS Pa, SIZE_T Bytes, MEMORY_CACHING_TYPE Cache);
VOID MmUnmapIoSpace(PVOID Va, SIZE_T Bytes);
PMDL MmAllocatePagesForMdlEx(PHYSICAL_ADDRESS Lo, PHYSICAL_ADDRESS Hi, PHYSICAL_ADDRESS Skip, SIZE_T Bytes,
                             MEMORY_CACHING_TYPE Cache, ULONG Flags);
VOID MmFreePagesFromMdl(PMDL Mdl);
PVOID MmMapLockedPagesSpecifyCache(PMDL Mdl, int Mode, MEMORY_CACHING_TYPE Cache, PVOID Base, ULONG Bug, ULONG Prio);
VOID MmUnmapLockedPages(PVOID Va, PMDL Mdl);
#define MmGetMdlByteCount(m) ((m)->ByteCount)
#define MmGetMdlPfnArray(m) ((m)->Pfn)

/* registers: the shim routes accesses inside an MmMapIoSpace mapping to the test's hooks */
ULONG READ_REGISTER_ULONG(volatile ULONG *Address);
VOID WRITE_REGISTER_ULONG(volatile ULONG *Address, ULONG Value);
#define _ARM64_BARRIER_SY 0xF
#define __dsb(x) __atomic_thread_fence(__ATOMIC_SEQ_CST)
#define InterlockedDecrement(p) __atomic_sub_fetch((p), 1, __ATOMIC_SEQ_CST)
#define InterlockedIncrement(p) __atomic_add_fetch((p), 1, __ATOMIC_SEQ_CST)

/* dispatcher objects: single-threaded, on a virtual clock */
typedef struct _KEVENT { LONG Kind, Signaled, Sync; } KEVENT;      /* Kind 1 */
typedef struct _KMUTEX { LONG Kind, Held; } KMUTEX;               /* Kind 2 */
typedef enum { NotificationEvent, SynchronizationEvent } EVENT_TYPE;
#define Executive 0
#define IO_NO_INCREMENT 0
VOID KeInitializeEvent(KEVENT *E, EVENT_TYPE Type, BOOLEAN State);
VOID KeInitializeMutex(KMUTEX *M, ULONG Level);
LONG KeSetEvent(KEVENT *E, LONG Increment, BOOLEAN Wait);
VOID KeClearEvent(KEVENT *E);
LONG KeReleaseMutex(KMUTEX *M, BOOLEAN Wait);
NTSTATUS KeWaitForSingleObject(PVOID Object, int Reason, int Mode, BOOLEAN Alertable, PLARGE_INTEGER Timeout);
NTSTATUS KeDelayExecutionThread(int Mode, BOOLEAN Alertable, PLARGE_INTEGER Interval);
VOID KeStallExecutionProcessor(ULONG Us);
LARGE_INTEGER KeQueryPerformanceCounter(PLARGE_INTEGER Freq);

/* files, threads, processes: stubs (the tested paths do not reach them) */
typedef struct _UNICODE_STRING { uint16_t Length, MaximumLength; const WCHAR *Buffer; } UNICODE_STRING, *PUNICODE_STRING;
typedef struct _OBJECT_ATTRIBUTES { PUNICODE_STRING Name; ULONG Attributes; } OBJECT_ATTRIBUTES;
typedef struct _IO_STATUS_BLOCK { NTSTATUS Status; ULONG_PTR Information; } IO_STATUS_BLOCK;
typedef struct _FILE_STANDARD_INFORMATION { LARGE_INTEGER EndOfFile; } FILE_STANDARD_INFORMATION;
typedef struct _DRIVER_OBJECT *PDRIVER_OBJECT;
#define InitializeObjectAttributes(o, n, a, r, s) ((o)->Name = (n), (o)->Attributes = (a))
#define DECLARE_CONST_UNICODE_STRING(v, s) const UNICODE_STRING v = { 0, 0, (const WCHAR *)(s) }
#define FileStandardInformation 5
#define GENERIC_READ 0x80000000u
#define GENERIC_WRITE 0x40000000u
#define SYNCHRONIZE 0x00100000u
#define THREAD_ALL_ACCESS 0x1fffffu
#define KEY_READ 0x20019u
#define OBJ_KERNEL_HANDLE 0x200u
#define OBJ_CASE_INSENSITIVE 0x40u
#define FILE_SHARE_READ 1
#define FILE_OPEN 1
#define FILE_SYNCHRONOUS_IO_NONALERT 0x20
#define FILE_NON_DIRECTORY_FILE 0x40
VOID RtlInitUnicodeString(PUNICODE_STRING U, const void *S);
NTSTATUS ZwCreateFile(HANDLE *File, ACCESS_MASK A, OBJECT_ATTRIBUTES *Oa, IO_STATUS_BLOCK *Io, PLARGE_INTEGER Size,
                      ULONG Attr, ULONG Share, ULONG Disp, ULONG Options, PVOID Ea, ULONG EaLen);
NTSTATUS ZwQueryInformationFile(HANDLE File, IO_STATUS_BLOCK *Io, PVOID Info, ULONG Len, int Class);
NTSTATUS ZwReadFile(HANDLE File, HANDLE Ev, PVOID Apc, PVOID Ctx, IO_STATUS_BLOCK *Io, PVOID Buf, ULONG Len,
                    PLARGE_INTEGER At, PULONG Key);
NTSTATUS ZwDeviceIoControlFile(HANDLE File, HANDLE Ev, PVOID Apc, PVOID Ctx, IO_STATUS_BLOCK *Io, ULONG Code,
                               PVOID In, ULONG InLen, PVOID Out, ULONG OutLen);
NTSTATUS ZwClose(HANDLE H);
typedef VOID KSTART_ROUTINE(PVOID Context);
typedef NTSTATUS DRIVER_INITIALIZE(PDRIVER_OBJECT Driver, PUNICODE_STRING RegistryPath);
NTSTATUS PsCreateSystemThread(HANDLE *Thread, ULONG Access, PVOID Oa, HANDLE Process, PVOID Cid,
                              KSTART_ROUTINE *Routine, PVOID Context);
NTSTATUS PsTerminateSystemThread(NTSTATUS Status);
HANDLE PsGetCurrentProcessId(VOID);

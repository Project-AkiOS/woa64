/*
 * kshim.h: the test side of the fake kernel (state, fault injection, hooks).
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#pragma once
#include "ntifs.h"

enum { KSHIM_POOL, KSHIM_CONTIG, KSHIM_PAGE, KSHIM_IO, KSHIM_KINDS };

typedef struct _KSHIM_STATE {
    LONG Live[KSHIM_KINDS];         /* allocations not given back, per kind */
    LONG Errors;                    /* misuse the shim saw (bad frees, unbalanced mutexes, ...) */
    LONG FailPool, FailContig, FailMdl, FailUserMap, FailKernelMap;    /* n > 0: the n-th next one fails */
    BOOLEAN ShortMdl;               /* MmAllocatePagesForMdlEx returns a page less than asked */
    LONGLONG Now;                   /* virtual time, 100 ns */
    ULONG Traces;
    ULONG CacheCleans;              /* Woa64GpuCacheClean calls, bytes, the last address */
    SIZE_T CacheCleanBytes;
    PVOID CacheCleanLast;
    /* register hooks (Pa: the physical address of the register); a write hook returning 1 took the write */
    void (*ReadHook)(ULONG64 Pa, ULONG *Reg);
    int (*WriteHook)(ULONG64 Pa, ULONG *Reg, ULONG Value);
    void (*Poll)(void);             /* every time the virtual clock moves */
} KSHIM_STATE;

extern KSHIM_STATE kshim;
void kshim_error(const char *What);
PVOID kshim_phys_to_va(ULONG64 Phys);
PVOID kshim_io_va(ULONG64 Pa);

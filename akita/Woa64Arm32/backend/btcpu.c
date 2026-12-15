/*
 * wowarmsw.dll: a software (interpreting) ARM32 CPU backend for WoW64 on ARM64 Windows.
 * Drop-in for wowarmhw.dll on CPUs without AArch32 at EL0. Same BTCpu* exports and the same
 * contract (FINDINGS.md section 4), but the guest runs in the arm32cpu interpreter instead of
 * through the kernel's `svc #0xffff` mode switch.
 *
 * Imports: ntdll.dll and wow64.dll only, like the real backend.
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "arm32cpu.h"

typedef long NTSTATUS;
typedef void *HANDLE;
typedef unsigned short WCHAR;
typedef unsigned char BOOLEAN;
typedef unsigned long ULONG;      /* LLP64: 32-bit */
typedef unsigned long long ULONG64;
typedef unsigned long long SIZE_T;

#define STATUS_SUCCESS                0x00000000L
#define STATUS_BREAKPOINT             ((NTSTATUS)0x80000003L)
#define STATUS_ILLEGAL_INSTRUCTION    ((NTSTATUS)0xC000001DL)
#define STATUS_INTEGER_DIVIDE_BY_ZERO ((NTSTATUS)0xC0000094L)
#define STATUS_ASSERTION_FAILURE      ((NTSTATUS)0xC0000420L)
#define STATUS_STACK_BUFFER_OVERRUN   ((NTSTATUS)0xC0000409L)
#define STATUS_INVALID_PARAMETER      ((NTSTATUS)0xC000000DL)

#define IMAGE_FILE_MACHINE_ARMNT 0x01C4
#define EXCEPTION_EXECUTE_HANDLER 1
#define EXCEPTION_CONTINUE_SEARCH 0
#define DLL_PROCESS_ATTACH 1

typedef struct EXCEPTION_RECORD {
    NTSTATUS ExceptionCode;
    ULONG ExceptionFlags;
    struct EXCEPTION_RECORD *ExceptionRecord;
    void *ExceptionAddress;
    ULONG NumberParameters;
    ULONG64 ExceptionInformation[15];
} EXCEPTION_RECORD;

typedef struct EXCEPTION_POINTERS {
    EXCEPTION_RECORD *ExceptionRecord;
    void *ContextRecord;                /* ARM64 CONTEXT */
} EXCEPTION_POINTERS;

/* ARM64 CONTEXT: only the fields we touch. sizeof == 0x390. */
typedef struct __attribute__((aligned(16))) ARM64_CONTEXT {
    ULONG ContextFlags;                 /* 0x000 */
    ULONG Cpsr;                         /* 0x004 */
    ULONG64 X[31];                      /* 0x008 */
    ULONG64 Sp;                         /* 0x100 */
    ULONG64 Pc;                         /* 0x108 */
    unsigned char rest[0x390 - 0x110];
} ARM64_CONTEXT;

/* ntdll */
__declspec(dllimport) NTSTATUS RtlWow64GetCurrentCpuArea(unsigned short *Machine, void **Context, void **CpuReserved);
__declspec(dllimport) NTSTATUS RtlCopyContext(void *Dst, ULONG ContextFlags, void *Src);
__declspec(dllimport) NTSTATUS NtSetInformationThread(HANDLE, ULONG, void *, ULONG);
__declspec(dllimport) NTSTATUS NtTerminateProcess(HANDLE, NTSTATUS);
__declspec(dllimport) BOOLEAN RtlIsProcessorFeaturePresent(ULONG);
__declspec(dllimport) void RtlRaiseStatus(NTSTATUS);
__declspec(dllimport) NTSTATUS LdrDisableThreadCalloutsForDll(void *);
__declspec(dllimport) NTSTATUS NtDelayExecution(BOOLEAN Alertable, long long *Interval);
__declspec(dllimport) NTSTATUS NtAllocateVirtualMemory(HANDLE, void **Base, ULONG64 ZeroBits, SIZE_T *Size, ULONG Type, ULONG Protect);
__declspec(dllimport) NTSTATUS NtFreeVirtualMemory(HANDLE, void **Base, SIZE_T *Size, ULONG Type);
__declspec(dllimport) NTSTATUS NtQueryVirtualMemory(HANDLE, void *Base, ULONG Class, void *Info, SIZE_T Len, SIZE_T *Ret);
__declspec(dllimport) NTSTATUS NtOpenKey(HANDLE *, ULONG Access, void *ObjectAttributes);
__declspec(dllimport) NTSTATUS NtQueryValueKey(HANDLE, void *Name, ULONG Class, void *Info, ULONG Len, ULONG *Ret);
__declspec(dllimport) NTSTATUS NtCreateFile(HANDLE *, ULONG Access, void *ObjectAttributes, void *Iosb, void *AllocSize,
                                            ULONG Attributes, ULONG Share, ULONG Disposition, ULONG Options, void *Ea,
                                            ULONG EaLength);
__declspec(dllimport) NTSTATUS NtWriteFile(HANDLE, HANDLE Event, void *Apc, void *ApcContext, void *Iosb, void *Buffer,
                                           ULONG Length, void *Offset, ULONG *Key);
__declspec(dllimport) NTSTATUS NtClose(HANDLE);
__declspec(dllimport) NTSTATUS NtCreateSection(HANDLE *, ULONG Access, void *ObjectAttributes, long long *MaximumSize,
                                               ULONG PageProtection, ULONG Attributes, HANDLE File);
__declspec(dllimport) NTSTATUS NtMapViewOfSection(HANDLE Section, HANDLE Process, void **Base, ULONG64 ZeroBits,
                                                  SIZE_T CommitSize, long long *Offset, SIZE_T *ViewSize,
                                                  ULONG InheritDisposition, ULONG AllocationType, ULONG Protect);
__declspec(dllimport) NTSTATUS NtUnmapViewOfSection(HANDLE Process, void *Base);
__declspec(dllimport) NTSTATUS NtFlushInstructionCache(HANDLE Process, void *Base, SIZE_T Length);
__declspec(dllimport) NTSTATUS NtQueryInformationProcess(HANDLE, ULONG Class, void *Info, ULONG Len, ULONG *Ret);
__declspec(dllimport) ULONG RtlAddGrowableFunctionTable(void **Table, void *Entries, ULONG Count, ULONG Max,
                                                        ULONG64 RangeBase, ULONG64 RangeEnd);
__declspec(dllimport) void RtlGrowFunctionTable(void *Table, ULONG Count);
__declspec(dllimport) void RtlDeleteGrowableFunctionTable(void *Table);
/* wow64 */
__declspec(dllimport) NTSTATUS Wow64SystemServiceEx(ULONG Service, ULONG *Args);
__declspec(dllimport) void Wow64PassExceptionToGuest(EXCEPTION_POINTERS *);
__declspec(dllimport) BOOLEAN Wow64IsStackExtentsCheckEnforced(void);
__declspec(dllimport) void Wow64NotifyUnsimulateComplete(void);

/* ---- TEB access ---- */
#define TEB64_TLS_CPURESERVED   0x1488      /* TlsSlots[1] */
#define TEB64_TLS_INSIMULATION  0x1490      /* TlsSlots[2] */
#define TEB64_TLS_WOW64INFO     0x14d0      /* TlsSlots[10] */
#define TEB64_TLS_UNSIMULATE    0x1508      /* TlsSlots[17]: a suspender's {event, ...} while it waits for us */
#define TEB64_WOWTEBOFFSET      0x180c

static inline unsigned char *teb64(void)
{
    unsigned char *t;
    __asm__ volatile("mov %0, x18" : "=r"(t));
    return t;
}

static inline unsigned char *teb32(void)
{
    unsigned char *t = teb64();
    int off = *(int *)(t + TEB64_WOWTEBOFFSET);
    if (off == 0) return 0;
    return off > 0 ? t + off : t;       /* same rule as wowarmhw!BTCpuThreadInit */
}

static inline void set_in_simulation(ULONG64 v)
{
    *(volatile ULONG64 *)(teb64() + TEB64_TLS_INSIMULATION) = v;
}

static ARM32_CONTEXT *cpu_area(ULONG **cpu_reserved)
{
    unsigned short machine = 0;
    void *ctx = 0, *res = 0;
    NTSTATUS st = RtlWow64GetCurrentCpuArea(&machine, &ctx, &res);
    if (st < 0) RtlRaiseStatus(st);
    if (machine != IMAGE_FILE_MACHINE_ARMNT) RtlRaiseStatus(STATUS_INVALID_PARAMETER);
    if (cpu_reserved) *cpu_reserved = (ULONG *)res;
    return (ARM32_CONTEXT *)ctx;
}

static uint64_t read_cntvct(arm32_cpu *cpu)
{
    (void)cpu;
    uint64_t v;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(v));
    return v;
}

/* ---- the block cache's memory (core/block.c): 64-bit allocations, top-down so they stay out of the guest's 4 GB ---- */
static void *host_alloc(size_t size)
{
    void *base = 0;
    SIZE_T sz = size;
    if (NtAllocateVirtualMemory((HANDLE)(long long)-1, &base, 0, &sz, 0x3000 | 0x100000 /* COMMIT RESERVE TOP_DOWN */,
                                4 /* PAGE_READWRITE */) < 0)
        return 0;
    return base;
}

static void host_free(void *p, size_t size)
{
    SIZE_T sz = 0;
    (void)size;
    NtFreeVirtualMemory((HANDLE)(long long)-1, &p, &sz, 0x8000 /* MEM_RELEASE */);
}

/* ---- the ARM64 translator's code memory (core/jit_a64.h) ----
 * A pagefile-backed section mapped twice, top-down: one view read / write, one read / execute, so no page is ever
 * writable and executable through the same mapping. A process that may not create executable memory (dynamic code
 * prohibited: the execute view fails with STATUS_DYNAMIC_CODE_BLOCKED, 0xC0000604) or has none left gets the status
 * back and the thread stays on threaded code. */
static uint32_t jit_map(size_t size, void **rw, void **rx)
{
    HANDLE sec;
    long long max = (long long)size;
    NTSTATUS st = NtCreateSection(&sec, 0xf001f /* SECTION_ALL_ACCESS */, 0, &max, 0x40 /* PAGE_EXECUTE_READWRITE */,
                                  0x8000000 /* SEC_COMMIT */, 0);
    if (st < 0) return (uint32_t)st;
    void *w = 0, *x = 0;
    SIZE_T vw = 0, vx = 0;
    st = NtMapViewOfSection(sec, (HANDLE)(long long)-1, &w, 0, 0, 0, &vw, 2 /* ViewUnmap */, 0x100000 /* MEM_TOP_DOWN */,
                            4 /* PAGE_READWRITE */);
    if (st >= 0) {
        st = NtMapViewOfSection(sec, (HANDLE)(long long)-1, &x, 0, 0, 0, &vx, 2, 0x100000, 0x20 /* PAGE_EXECUTE_READ */);
        if (st < 0) NtUnmapViewOfSection((HANDLE)(long long)-1, w);
    }
    NtClose(sec);           /* the views keep it */
    if (st < 0) return (uint32_t)st;
    *rw = w; *rx = x;
    return 0;
}
static void jit_unmap(void *rw, void *rx, size_t size)
{
    (void)size;
    NtUnmapViewOfSection((HANDLE)(long long)-1, rx);
    NtUnmapViewOfSection((HANDLE)(long long)-1, rw);
}
/* written through the other view: clean to the point of unification and invalidate the instruction cache over the
 * execute view's addresses (the kernel does both for the range, on every core) */
static void jit_flush(void *rx, size_t len) { NtFlushInstructionCache((HANDLE)(long long)-1, rx, len); }
/* the unwind entries of the code, so that an exception in translated code (a guest fault) is dispatched through it to
 * BTCpuSimulate's handler like one in the C handlers */
static void *jit_table_new(void *entries, uint32_t count, uint32_t max, uintptr_t base, uintptr_t end)
{
    void *t = 0;
    if (RtlAddGrowableFunctionTable(&t, entries, count, max, base, end) != 0) return 0;
    return t;
}
static void jit_table_grow(void *t, uint32_t count) { if (t) RtlGrowFunctionTable(t, count); }
static void jit_table_free(void *t) { if (t) RtlDeleteGrowableFunctionTable(t); }
static const struct arm32_jit_host win_jit = { jit_map, jit_unmap, jit_flush, jit_table_new, jit_table_grow, jit_table_free };

/* This thread's block cache, kept in its CPU reserved area (offset 8; offset 0 holds the flags below) so that nested
 * BTCpuSimulate calls (callbacks) share it and BTCpuThreadTerm can free it. Allocated on first use; NULL (the plain
 * interpreter) when there is no memory. */
static struct arm32_cache *thread_cache(void)
{
    ULONG *reserved;
    cpu_area(&reserved);
    struct arm32_cache **slot = (struct arm32_cache **)((unsigned char *)reserved + 8);
    if (!*slot) *slot = arm32_cache_new();
    return *slot;
}

/* ---- settings and statistics ----
 * HKLM\SOFTWARE\AkiWP\Woa64Arm32 (optional, read once per process at start):
 *   Blocks REG_DWORD 0: no block cache in programs started from now on (the plain interpreter; for A/B timing)
 *   Stats  REG_DWORD 1: each program leaves C:\Data\a32stats-<exe>-<pid>.txt when it ends itself (BTCpuProcessTerm)
 *   Jit    REG_DWORD 1: hot blocks become ARM64 code (ARM32_JIT_HOT entries); 2 or more: after that many entries.
 *          Off when absent or 0, and always without the block cache. */
typedef struct { unsigned short Length, MaximumLength; WCHAR *Buffer; } UNICODE_STRING;
typedef struct { ULONG Length; HANDLE RootDirectory; UNICODE_STRING *ObjectName; ULONG Attributes;
                 void *SecurityDescriptor, *SecurityQualityOfService; } OBJECT_ATTRIBUTES;
typedef struct { union { NTSTATUS Status; void *Pointer; }; ULONG64 Information; } IO_STATUS_BLOCK;

static int opt_noblocks, opt_stats;
static ULONG opt_jit;
static WCHAR exe_name[48];
static ULONG64 n_flush[4], n_unload, n_threadterm;

static unsigned wlen(const WCHAR *s) { unsigned n = 0; while (s[n]) n++; return n; }

static void ustr(UNICODE_STRING *u, WCHAR *s)
{
    u->Length = (unsigned short)(wlen(s) * 2);
    u->MaximumLength = u->Length + 2;
    u->Buffer = s;
}

static int reg_dword(HANDLE key, WCHAR *name, ULONG *val)
{
    UNICODE_STRING u;
    struct { ULONG TitleIndex, Type, DataLength; ULONG Data[4]; } kv;     /* KEY_VALUE_PARTIAL_INFORMATION */
    ULONG got;
    ustr(&u, name);
    if (NtQueryValueKey(key, &u, 2 /* KeyValuePartialInformation */, &kv, sizeof kv, &got) < 0 || kv.Type != 4 ||
        kv.DataLength != 4)
        return 0;
    *val = kv.Data[0];
    return 1;
}

static void read_settings(const WCHAR *image)
{
    /* the program's file name, for the statistics file's name */
    unsigned n = 0, i = 0;
    if (image) {
        for (const WCHAR *q = image; *q; q++) if (*q == '\\' || *q == '/') image = q + 1;
        for (; image[i] && n < sizeof exe_name / 2 - 1; i++)
            exe_name[n++] = image[i];
    }
    exe_name[n] = 0;
    WCHAR path[] = L"\\Registry\\Machine\\SOFTWARE\\AkiWP\\Woa64Arm32";
    UNICODE_STRING u;
    ustr(&u, path);
    OBJECT_ATTRIBUTES oa = { sizeof oa, 0, &u, 0x40 /* OBJ_CASE_INSENSITIVE */, 0, 0 };
    HANDLE key;
    if (NtOpenKey(&key, 1 /* KEY_QUERY_VALUE */, &oa) < 0) return;
    ULONG v;
    WCHAR blocks[] = L"Blocks", stats[] = L"Stats", jit[] = L"Jit";
    if (reg_dword(key, blocks, &v) && v == 0) opt_noblocks = 1;
    if (reg_dword(key, stats, &v) && v != 0) opt_stats = 1;
    if (reg_dword(key, jit, &v)) opt_jit = v;
    NtClose(key);
}

static char *put_s(char *p, const char *s) { while (*s) *p++ = *s++; return p; }
static char *put_u(char *p, ULONG64 v)
{
    char d[24]; int n = 0;
    do { d[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (n) *p++ = d[--n];
    return p;
}
static char *put_kv(char *p, const char *k, ULONG64 v) { p = put_s(p, k); p = put_u(p, v); return put_s(p, "\r\n"); }

static void write_stats(void)
{
    struct arm32_blocks_stats st;
    arm32_blocks_stats(&st);
    ULONG64 pid = *(ULONG64 *)(teb64() + 0x40);     /* TEB.ClientId.UniqueProcess */
    char text[2048], *t = text;
    t = put_s(t, "wowarmsw statistics at process end: ");
    for (unsigned i = 0; exe_name[i]; i++) *t++ = exe_name[i] < 128 ? (char)exe_name[i] : '?';
    t = put_s(t, "\r\n");
    t = put_kv(t, "pid                 ", pid);
    t = put_kv(t, "block cache         ", !opt_noblocks && st.caches);
    t = put_kv(t, "thread caches made  ", st.caches);
    t = put_kv(t, "thread caches freed ", st.freed);
    t = put_kv(t, "blocks decoded      ", st.builds);
    t = put_kv(t, "insns decoded       ", st.insns);
    t = put_kv(t, "cache resets (full) ", st.resets);
    t = put_kv(t, "block bytes now     ", st.bytes);
    t = put_kv(t, "block bytes peak    ", st.peak_bytes);
    t = put_kv(t, "invalidate calls    ", st.inval_calls);
    t = put_kv(t, "invalidated pages   ", st.inval_pages);
    t = put_kv(t, "jit                 ", arm32_jit_hot);
    t = put_kv(t, "jit threads mapped  ", st.jit_maps);
    t = put_kv(t, "jit threads failed  ", st.jit_fail);
    t = put_s(t, "jit failure status  0x");
    for (int sh = 28; sh >= 0; sh -= 4) *t++ = "0123456789abcdef"[(st.jit_status >> sh) & 15];
    t = put_s(t, "\r\n");
    {   /* PROCESS_MITIGATION_DYNAMIC_CODE_POLICY: bit 0 ProhibitDynamicCode, 1 AllowThreadOptOut, 2 AllowRemoteDowngrade */
        struct { ULONG Policy, Flags; } mp = { 2 /* ProcessDynamicCodePolicy */, 0 };
        NTSTATUS qs = NtQueryInformationProcess((HANDLE)(long long)-1, 52 /* ProcessMitigationPolicy */, &mp, sizeof mp, 0);
        t = put_kv(t, "dynamic code policy ", qs < 0 ? 0xffffffffull : mp.Flags);
    }
    t = put_kv(t, "jit blocks          ", st.jit_blocks);
    t = put_kv(t, "jit code bytes      ", st.jit_bytes);
    t = put_kv(t, "jit refused         ", st.jit_refused);
    t = put_kv(t, "jit buffer resets   ", st.jit_resets);
    for (unsigned i = 0; i < 8; i++) {
        t = put_s(t, "jit C calls ");
        const char *nm = arm32_jit_kind_names[i];
        unsigned n = 0;
        while (nm[n]) *t++ = nm[n++];
        while (n++ < 8) *t++ = ' ';
        t = put_kv(t, "", st.jit_calls[i]);
    }
    t = put_kv(t, "flush: icache       ", n_flush[0]);
    t = put_kv(t, "flush: free         ", n_flush[1]);
    t = put_kv(t, "flush: alloc        ", n_flush[2]);
    t = put_kv(t, "flush: protect      ", n_flush[3]);
    t = put_kv(t, "dll unloads         ", n_unload);
    t = put_kv(t, "thread ends         ", n_threadterm);

    WCHAR name[128] = L"\\??\\C:\\Data\\a32stats-", *w = name + wlen(name);
    for (unsigned i = 0; exe_name[i] && w < name + 96; i++) *w++ = exe_name[i];
    *w++ = '-';
    { char d[24], *e = put_u(d, pid); for (char *q = d; q < e; q++) *w++ = (WCHAR)*q; }
    *w++ = '.'; *w++ = 't'; *w++ = 'x'; *w++ = 't'; *w = 0;
    UNICODE_STRING u;
    ustr(&u, name);
    OBJECT_ATTRIBUTES oa = { sizeof oa, 0, &u, 0x40, 0, 0 };
    IO_STATUS_BLOCK io;
    HANDLE h;
    if (NtCreateFile(&h, 0x120116 | 0x100000 /* FILE_GENERIC_WRITE | SYNCHRONIZE */, &oa, &io, 0, 0x80, 0,
                     5 /* FILE_OVERWRITE_IF */, 0x20 | 0x40 /* SYNCHRONOUS_IO_NONALERT, NON_DIRECTORY_FILE */, 0, 0) < 0)
        return;
    NtWriteFile(h, 0, 0, 0, &io, text, (ULONG)(t - text), 0, 0);
    NtClose(h);
}

/* ---- exports ---- */

NTSTATUS BTCpuProcessInit(const WCHAR *ImageName, SIZE_T *CpuReservedSize)
{
    /* Test programs (a32*.exe) wait 1.5 s first, so the EL2 monitor's once-a-second process scan sees them and traces
     * their file opens and exceptions from the start; they used to fault and end between two scans. */
    if (ImageName && (ImageName[0] | 0x20) == 'a' && ImageName[1] == '3' && ImageName[2] == '2') {
        long long interval = -15000000;    /* 100 ns units, relative */
        NtDelayExecution(0, &interval);
    }
    /* Wow64Info->CpuFlags |= 1, located exactly as wowarmhw does */
    unsigned char *t = teb64();
    int off = *(int *)(t + TEB64_WOWTEBOFFSET);
    unsigned char *tt = off < 0 ? t + off : t;
    unsigned char *info;
    if ((int)(ULONG64)tt == *(int *)(tt + 0x18))
        info = (unsigned char *)(ULONG64)*(ULONG *)(tt + 0xe38);
    else
        info = *(unsigned char **)(tt + TEB64_TLS_WOW64INFO);
    /* CpuFlags: 1 as wowarmhw; 2 = a software CPU (as xtajit), so that suspending one of our threads (ntdll
     * RtlWow64SuspendThreadEx -> wow64!Wow64SuspendLocalThread -> BTCpuSuspendLocalThread) waits until the thread
     * has stopped between two guest instructions, and Get/SetThreadContext from another thread see and change a
     * complete context. For an ARM guest wow64's other uses of the flag are harmless (checked in 15254). */
    *(ULONG *)(info + 4) |= 1 | 2;
    /* per thread: flags (ULONG at 0) and the block cache (pointer at 8); wow64 zeroes it. The rest of the interpreter
     * state lives in BTCpuSimulate. */
    *CpuReservedSize = 16;
    read_settings(ImageName);
    arm32_host_alloc = host_alloc;
    arm32_host_free = host_free;
    if (!opt_noblocks && arm32_blocks_init() && opt_jit) {     /* if it fails, every thread runs the plain interpreter */
        arm32_jit_hot = opt_jit >= 2 ? opt_jit : ARM32_JIT_HOT;
        arm32_jit_count = opt_stats;
        arm32_jit_host = &win_jit;
    }
    return STATUS_SUCCESS;
}

/* wow64's NtTerminateProcess thunk: with 0 first (the other threads are about to go), then, when the process ends
 * itself, with its handle before the call. Only the statistics need it. */
void BTCpuProcessTerm(HANDLE Process)
{
    if (opt_stats && Process) write_stats();
}

/* wow64's NtTerminateThread thunk calls this first. For this thread the cache goes now (nothing runs from it: we are in
 * a system call); if the thread lives on after all (the call failed), BTCpuSimulate makes a new one. Another thread's
 * cache cannot be freed safely from here: it stays until the process ends (TerminateThread of a thread running guest
 * code is the only way to get there). */
void BTCpuThreadTerm(HANDLE Thread, NTSTATUS ExitStatus)
{
    (void)ExitStatus;
    if (Thread != (HANDLE)(long long)-2 && Thread != 0) return;
    __atomic_fetch_add(&n_threadterm, 1, __ATOMIC_RELAXED);
    ULONG *reserved;
    cpu_area(&reserved);
    struct arm32_cache **slot = (struct arm32_cache **)((unsigned char *)reserved + 8);
    struct arm32_cache *k = *slot;
    *slot = 0;
    arm32_cache_free(k);
}

NTSTATUS BTCpuThreadInit(ULONG *PerThread)
{
    *PerThread = 0;
    /* Harmless for an interpreter (it uses cpu.tpidrurw), kept so 64-bit code sees the same TPIDR_EL0. */
    unsigned char *t32 = teb32();
    __asm__ volatile("msr tpidr_el0, %0" :: "r"(t32));
    return STATUS_SUCCESS;
}

ULONG BTCpuGetBopCode(void) { return 0; }

/* The host's answer, except for features whose AArch32 instructions the interpreter leaves undefined (ARMv8.1 and
 * later): PF_ARM_V82_DP_INSTRUCTIONS_AVAILABLE (43, VSDOT/VUDOT) and PF_ARM_V83_JSCVT_INSTRUCTIONS_AVAILABLE (44,
 * VJCVT). The rest the guest can ask about are ARMv8.0 (VFP/NEON, CRC32, crypto: implemented) or AArch64-only. */
BOOLEAN BTCpuIsProcessorFeaturePresent(ULONG Feature)
{
    if (Feature == 43 || Feature == 44) return 0;
    return RtlIsProcessorFeaturePresent(Feature);
}

/*
 * Called by wow64!Wow64SuspendLocalThread in the suspending thread while Thread is suspended inside the interpreter
 * (TLS slot 2 == 1). With Wait, wow64 has stored its {event, ...} in Thread's TLS slot 17 and resumes Thread until
 * Thread calls Wow64NotifyUnsimulateComplete. Nothing to do here: arm32_run polls that slot between instructions (with
 * the block cache: at every block entry, so after at most 64 instructions and at every taken branch; cpu.interrupt)
 * and run_guest makes the call, so Thread parks between two instructions with its CPU area complete.
 */
NTSTATUS BTCpuSuspendLocalThread(HANDLE Thread, void *Context, void *CpuPrivate, ULONG Wait)
{
    (void)Thread; (void)Context; (void)CpuPrivate; (void)Wait;
    return STATUS_SUCCESS;
}

/* Guest code in the range may have changed: the blocks decoded from it go (every thread, at its next block boundary).
 * 15254's wow64 calls this, for a software CPU (CpuFlags bit 1) and always about this process (other processes' requests
 * are queued and replayed here), after NtFlushInstructionCache (Reason 0), NtFreeVirtualMemory (1),
 * NtAllocateVirtualMemory (2) and NtProtectVirtualMemory (3) of the guest. Pages that never had a block cost nothing,
 * so heap commits and decommits are cheap. NULL / 0 is the whole address space. */
NTSTATUS BTCpuFlushInstructionCache(HANDLE Process, void *Base, ULONG Length, ULONG Reason)
{
    ULONG64 b = (ULONG64)Base;
    (void)Process;
    __atomic_fetch_add(&n_flush[Reason & 3], 1, __ATOMIC_RELAXED);
    if (!b && !Length) arm32_invalidate_all();
    else if (b < 0x100000000ull) arm32_invalidate((uint32_t)b, (uint32_t)(Length < 0x100000000ull - b ? Length : 0x100000000ull - b));
    return STATUS_SUCCESS;
}

/* Called by wow64's NtUnmapViewOfSection thunks (this process) before the view goes: its blocks go first, so code
 * mapped at the same address later is decoded afresh. Only the base is given; the view is the allocation there. */
void BTCpuNotifyDllUnload(void *Base)
{
    struct { void *BaseAddress, *AllocationBase; ULONG AllocationProtect; ULONG PartitionId; SIZE_T RegionSize;
             ULONG State, Protect, Type, pad; } mbi;
    ULONG64 a = (ULONG64)Base, end = a;
    SIZE_T got;
    __atomic_fetch_add(&n_unload, 1, __ATOMIC_RELAXED);
    if (a >= 0x100000000ull) return;
    while (end < 0x100000000ull &&
           NtQueryVirtualMemory((HANDLE)(long long)-1, (void *)end, 0 /* MemoryBasicInformation */, &mbi, sizeof mbi, &got) >= 0 &&
           mbi.AllocationBase == Base && mbi.RegionSize)
        end = (ULONG64)mbi.BaseAddress + mbi.RegionSize;
    if (end == a) arm32_invalidate_all();
    else arm32_invalidate((uint32_t)a, (uint32_t)((end < 0x100000000ull ? end : 0x100000000ull) - a));
}

NTSTATUS BTCpuSetContext(HANDLE Thread, HANDLE Process, void *Unused, ARM32_CONTEXT *Ctx)
{
    (void)Process; (void)Unused;
    if (Thread != (HANDLE)(long long)-2)
        return NtSetInformationThread(Thread, 0x1d /* ThreadWow64Context */, Ctx, 0x2cc);

    ARM32_CONTEXT *area = cpu_area(0);
    if ((Ctx->ContextFlags & ARM32_CONTEXT_CONTROL) == ARM32_CONTEXT_CONTROL &&
        Wow64IsStackExtentsCheckEnforced()) {
        unsigned char *t32 = teb32();
        if (t32) {
            uint32_t base = *(uint32_t *)(t32 + 4), limit = *(uint32_t *)(t32 + 8);
            if (Ctx->R[13] > base || Ctx->R[13] < limit) return STATUS_INVALID_PARAMETER;
        }
    }
    /* CPSR sanitising as in wowarmhw: user mode, T from Pc bit 0, keep only user-writable bits */
    uint32_t cpsr = Ctx->Cpsr | 0x10;
    if (Ctx->R[15] & 1) cpsr |= 0x20;
    cpsr &= (cpsr & 0x20) ? 0xF620FC70u : 0xF0200040u;
    Ctx->Cpsr = cpsr | 0x40;
    return RtlCopyContext(area, Ctx->ContextFlags, Ctx);
}

/*
 * Called by wow64!Wow64PrepareForException for every 64-bit exception on this thread, before
 * dispatch. If it happened while the interpreter was running guest code (TLS slot 2 == 1), the
 * fault is the guest's: the CPU-area context already names the faulting instruction (arm32_step
 * leaves R15 and the IT bits untouched until an instruction retires; a predecoded block stores
 * R15 before each instruction that can fault), so mark the exception as the guest's and let the
 * __except filter in BTCpuSimulate pass it on.
 */
void BTCpuResetToConsistentState(EXCEPTION_POINTERS *ep)
{
    unsigned char *t = teb64();
    ULONG64 was = *(volatile ULONG64 *)(t + TEB64_TLS_INSIMULATION);
    set_in_simulation(0);
    if (!was) return;

    ULONG *reserved;
    ARM32_CONTEXT *ctx = cpu_area(&reserved);
    {   /* arm32_run left early: FPSCR gets the host's flags, the host FPU its own mode back */
        arm32_cpu tmp = { .ctx = ctx };
        arm32_fp_leave(&tmp);
    }
    if (ctx->Cpsr & CPSR_T) ctx->R[15] |= 1;
    ctx->ContextFlags = ARM32_CONTEXT_FULL;
    ep->ExceptionRecord->ExceptionAddress = (void *)(ULONG64)(ctx->R[15] & ~1u);
    *reserved |= 1;
}

static int guest_filter(EXCEPTION_POINTERS *ep)
{
    ULONG *reserved = 0;
    unsigned short machine;
    if (RtlWow64GetCurrentCpuArea(&machine, 0, (void **)&reserved) < 0 || !(*reserved & 1))
        return EXCEPTION_CONTINUE_SEARCH;
    *reserved &= ~1u;
    ep->ExceptionRecord->ExceptionRecord = 0;
    Wow64PassExceptionToGuest(ep);
    return EXCEPTION_EXECUTE_HANDLER;
}

/* Raise a synthetic exception (trap instruction) in the guest at ctx->Pc. */
static void raise_guest(ARM32_CONTEXT *ctx, NTSTATUS code, ULONG nparams, ULONG64 p0)
{
    EXCEPTION_RECORD rec = {0};
    ARM64_CONTEXT dummy = {0};
    EXCEPTION_POINTERS ep = { &rec, &dummy };
    if (ctx->Cpsr & CPSR_T) ctx->R[15] |= 1;
    ctx->ContextFlags = ARM32_CONTEXT_FULL;
    rec.ExceptionCode = code;
    rec.ExceptionAddress = (void *)(ULONG64)(ctx->R[15] & ~1u);
    rec.NumberParameters = nparams;
    rec.ExceptionInformation[0] = p0;
    Wow64PassExceptionToGuest(&ep);
}

static void skip_udf(ARM32_CONTEXT *ctx)
{
    ctx->R[15] = (ctx->R[15] & ~1u) + 2;
    if (ctx->Cpsr & CPSR_T) ctx->R[15] |= 1;
}

/* Run the guest until something needs wow64. Kept out of line so that faults inside it are
 * covered by the __try in BTCpuSimulate (clang's SEH only covers calls inside the region). */
__declspec(noinline) static arm32_event run_guest(arm32_cpu *cpu)
{
    set_in_simulation(1);
    arm32_event ev = arm32_run(cpu, 0);
    set_in_simulation(0);
    /* A suspender saw us in simulation and waits (TLS slot 17): we are between instructions now, so report it.
     * This parks the thread until the suspender has suspended it again and alerted it. Whatever event ended the
     * run, the CPU area is the whole guest state, which another thread may have changed meanwhile (SetThreadContext):
     * so drop the event and run again from the context as it is now. That is exact because an event leaves PC on
     * the UDF / SVC / BKPT / undefined instruction with nothing done yet, so it simply raises the event again.
     * Checked after slot 2 is clear so a suspender that saw 1 always gets the call. */
    if (*(volatile ULONG64 *)(teb64() + TEB64_TLS_UNSIMULATE)) {
        Wow64NotifyUnsimulateComplete();
        cpu->excl_size = 0;
        return ARM32_EV_INTERRUPT;
    }
    return ev;
}

void BTCpuSimulate(void)
{
    ARM32_CONTEXT *ctx = cpu_area(0);
    arm32_cpu cpu = {0};
    unsigned char *t32 = teb32();
    cpu.ctx = ctx;
    cpu.tpidrurw = (uint32_t)(ULONG64)t32;
    cpu.read_cycles = read_cntvct;
    cpu.read_timer = read_cntvct;          /* ARM32 ntdll's RtlQueryPerformanceCounter reads CNTVCT itself */
    {
        uint64_t f;
        __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
        cpu.cntfrq = (uint32_t)f;
    }
    cpu.interrupt = (const volatile uint64_t *)(teb64() + TEB64_TLS_UNSIMULATE);

    for (;;) {
        arm32_event ev = ARM32_EV_NONE;
        cpu.cache = thread_cache();         /* again each time: a system call may have ended it (BTCpuThreadTerm) */
        __try {
            ev = run_guest(&cpu);
        } __except (guest_filter((EXCEPTION_POINTERS *)_exception_info())) {
            /* the guest context now points at its KiUserExceptionDispatcher */
            cpu.excl_size = 0;
            continue;
        }

        switch (ev) {
        case ARM32_EV_UDF:
            switch (cpu.event_imm) {
            case 0xF8:  /* system call: r12 = service, sp -> pushed r0-r3 then stack arguments */
                skip_udf(ctx);
                ctx->R[0] = (uint32_t)Wow64SystemServiceEx(ctx->R[12], (ULONG *)(ULONG64)ctx->R[13]);
                cpu.excl_size = 0;      /* an exception return clears the local monitor (and the call may have switched context) */
                break;
            case 0xFA:  /* __rdpmccntr64 */
            {
                uint64_t c = read_cntvct(&cpu);
                ctx->R[0] = (uint32_t)c;
                ctx->R[1] = (uint32_t)(c >> 32);
                skip_udf(ctx);
                break;
            }
            case 0xF9:  /* __brkdiv0 */
                raise_guest(ctx, STATUS_INTEGER_DIVIDE_BY_ZERO, 0, 0);
                break;
            case 0xFB:  /* __fastfail(r0): no handlers run */
                NtTerminateProcess((HANDLE)(long long)-1, STATUS_STACK_BUFFER_OVERRUN);
                break;
            case 0xFC:  /* __assertfail */
                raise_guest(ctx, STATUS_ASSERTION_FAILURE, 0, 0);
                break;
            case 0xFD:  /* __debugservice: no kernel debugger, so ignore */
                skip_udf(ctx);
                break;
            case 0xFE:  /* __debugbreak */
                raise_guest(ctx, STATUS_BREAKPOINT, 1, 0);
                break;
            default:
                raise_guest(ctx, STATUS_ILLEGAL_INSTRUCTION, 0, 0);
                break;
            }
            break;
        case ARM32_EV_INTERRUPT:    /* parked for a suspender (run_guest); continue from the context as it is */
            break;
        case ARM32_EV_BKPT:
            raise_guest(ctx, STATUS_BREAKPOINT, 1, 0);
            break;
        case ARM32_EV_SVC:
        case ARM32_EV_UNDEFINED:
        default:
            raise_guest(ctx, STATUS_ILLEGAL_INSTRUCTION, 0, 0);
            break;
        }
    }
}

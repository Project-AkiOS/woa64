/*
 * arm32cpu: a portable ARMv7-A user-mode (Thumb-2 + VFPv3/NEON subset) interpreter.
 *
 * The CPU state *is* the Windows-on-ARM 32-bit CONTEXT record, so a WoW64 backend can
 * point the interpreter straight at the context in the TEB's WoW64 CPU area. That keeps
 * the CPU area current at instruction granularity (GetThreadContext from another thread
 * during suspension, exception dispatch, NtContinue all just work).
 *
 * Guest memory is accessed at arm32_membase + guest_address. In the WoW64 backend
 * arm32_membase is 0 (guest and host share the low 4 GB). In the host test harness it
 * points at a reserved 4 GB region.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef ARM32CPU_H
#define ARM32CPU_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Layout identical to the Windows ARM (32-bit) CONTEXT, sizeof == 0x1A0. */
typedef struct ARM32_CONTEXT {
    uint32_t ContextFlags;      /* 0x000 */
    uint32_t R[16];             /* 0x004: R0..R12, Sp(0x38), Lr(0x3C), Pc(0x40) */
    uint32_t Cpsr;              /* 0x044 */
    uint32_t Fpscr;             /* 0x048 */
    uint32_t Padding;           /* 0x04C */
    uint64_t D[32];             /* 0x050: also S[0..31] / Q[0..15] */
    uint32_t Bvr[8];            /* 0x150 */
    uint32_t Bcr[8];            /* 0x170 */
    uint32_t Wvr[1];            /* 0x190 */
    uint32_t Wcr[1];            /* 0x194 */
    uint32_t Padding2[2];       /* 0x198 */
} ARM32_CONTEXT;

#define ARM32_CONTEXT_ARM      0x00200000u
#define ARM32_CONTEXT_CONTROL  (ARM32_CONTEXT_ARM | 0x1)
#define ARM32_CONTEXT_INTEGER  (ARM32_CONTEXT_ARM | 0x2)
#define ARM32_CONTEXT_FLOATING (ARM32_CONTEXT_ARM | 0x4)
#define ARM32_CONTEXT_FULL     (ARM32_CONTEXT_ARM | 0x7)

/* CPSR bits */
#define CPSR_N (1u << 31)
#define CPSR_Z (1u << 30)
#define CPSR_C (1u << 29)
#define CPSR_V (1u << 28)
#define CPSR_Q (1u << 27)
#define CPSR_T (1u << 5)
#define CPSR_GE_SHIFT 16

/* Why arm32_run() returned. */
typedef enum arm32_event {
    ARM32_EV_NONE = 0,
    ARM32_EV_UDF,        /* Thumb UDF #imm8 (0xDExx) executed; imm in cpu->event_imm; PC = the UDF */
    ARM32_EV_SVC,        /* SVC #imm; PC = the SVC */
    ARM32_EV_BKPT,       /* BKPT #imm; PC = the BKPT */
    ARM32_EV_UNDEFINED,  /* undecodable/unimplemented instruction; PC = it; cpu->event_insn */
    ARM32_EV_LIMIT,      /* instruction budget exhausted */
    ARM32_EV_INTERRUPT,  /* *cpu->interrupt was non-zero at an instruction boundary; PC = the next instruction */
} arm32_event;

typedef struct arm32_cpu {
    ARM32_CONTEXT *ctx;
    uint32_t tpidrurw;          /* CP15 c13,c0,2: user RW thread register (TEB32 on Windows) */
    uint32_t tpidruro;          /* CP15 c13,c0,3 */
    /* exclusive monitor (LDREX/STREX emulated with compare-and-swap) */
    uint32_t excl_addr;
    uint32_t excl_size;         /* 0 = monitor open */
    uint64_t excl_val;
    /* event details */
    uint32_t event_imm;
    uint32_t event_insn;        /* raw encoding (hw1<<16|hw2 for 32-bit Thumb) */
    uint64_t insn_count;
    /* optional hook for the cycle counter / UDF 0xFA, may be NULL */
    uint64_t (*read_cycles)(struct arm32_cpu *);
    /* optional generic timer: CNTVCT/CNTPCT (MRRC p15, c14; RtlQueryPerformanceCounter reads it directly when
     * SharedUserData says so) and CNTFRQ; NULL / 0 = read_cycles (or the instruction count) and 19.2 MHz */
    uint64_t (*read_timer)(struct arm32_cpu *);
    uint32_t cntfrq;
    uint32_t pmselr;            /* PMU event counter selection (reads back) */
    /* optional: polled between instructions (with a block cache: at every block entry, so within MAXN instructions and
     * at every taken branch); non-zero makes arm32_run return ARM32_EV_INTERRUPT with the context complete and
     * consistent (another thread wants this one stopped between instructions) */
    const volatile uint64_t *interrupt;
    /* optional: this thread's predecoded block cache (arm32_cache_new); NULL = the plain interpreter */
    struct arm32_cache *cache;
    /* the block engine's run state (block.c) */
    const volatile uint64_t *bl_intr;
    uint64_t bl_stop;
    void *bl_tab, *bl_patch;
} arm32_cpu;

extern uint8_t *arm32_membase;

/* Run until an event or until max_insns instructions have retired (0 = unlimited). */
arm32_event arm32_run(arm32_cpu *cpu, uint64_t max_insns);

/*
 * The predecoded block cache (block.c). Blocks are per thread; the invalidation state is per process.
 * arm32_host_alloc / arm32_host_free: zero-filled host memory (at least 16-byte aligned), set before arm32_blocks_init.
 * arm32_blocks_init: once per process, 0 if there is no block cache (no memory, or built with ARM32_NO_BLOCKS).
 * arm32_invalidate: guest code in [addr, addr + len) changed or went away; any thread, any time. Every thread stops
 * entering blocks of those pages at its next block boundary.
 */
extern void *(*arm32_host_alloc)(size_t size);
extern void (*arm32_host_free)(void *p, size_t size);
int arm32_blocks_init(void);
struct arm32_cache *arm32_cache_new(void);
void arm32_cache_free(struct arm32_cache *cache);
void arm32_invalidate(uint32_t addr, uint32_t len);
void arm32_invalidate_all(void);
void arm32_cache_stats(struct arm32_cache *cache, uint64_t *builds, uint64_t *resets, uint32_t *bytes);
/* process-wide totals since arm32_blocks_init (all uint64_t; the plain build reports zeros) */
struct arm32_blocks_stats {
    uint64_t caches, freed;             /* thread caches made / freed */
    uint64_t builds, insns, resets;     /* blocks decoded, instructions in them, caches started over when full */
    uint64_t bytes, peak_bytes;         /* block memory held now / at most (thread cache headers not counted) */
    uint64_t inval_calls, inval_pages;  /* arm32_invalidate calls, pages whose blocks they dropped */
    /* the ARM64 translator */
    uint64_t jit_maps, jit_fail;        /* threads that got code memory / that could not (they stay on threaded code) */
    uint64_t jit_status;                /* the host's status of the last failure */
    uint64_t jit_blocks, jit_bytes;     /* blocks translated, code bytes written (with unwind data) */
    uint64_t jit_refused, jit_resets;   /* blocks left threaded (no room for labels), code buffers started over */
    uint64_t jit_calls[8];              /* calls into C handlers by kind: see arm32_jit_kind_names */
};
void arm32_blocks_stats(struct arm32_blocks_stats *st);

/*
 * The ARM64 translator (block.c, aarch64 hosts only): blocks entered arm32_jit_hot times become host code. Off while
 * arm32_jit_hot is 0 or arm32_jit_host is unset; both are set before the first thread runs.
 * map: size bytes of code memory as two views of the same pages, rw (read / write, never executable) and rx (read /
 *      execute, never writable); 0 or a status (the thread then stays on threaded code).
 * flush: make what was written through rw at [rx, rx + len) visible to instruction fetch (clean / invalidate).
 * table_new / table_grow / table_free: optional. Unwind entries for the code: count used of max pairs {code offset,
 *      unwind data offset} from rx (RUNTIME_FUNCTION of ARM64 Windows), sorted, appended to in place.
 */
struct arm32_jit_host {
    uint32_t (*map)(size_t size, void **rw, void **rx);
    void (*unmap)(void *rw, void *rx, size_t size);
    void (*flush)(void *rx, size_t len);
    void *(*table_new)(void *entries, uint32_t count, uint32_t max, uintptr_t base, uintptr_t end);
    void (*table_grow)(void *table, uint32_t count);
    void (*table_free)(void *table);
};
extern const struct arm32_jit_host *arm32_jit_host;
extern uint32_t arm32_jit_hot;
extern uint32_t arm32_jit_count;    /* nonzero: translated code counts its C calls (arm32_blocks_stats) */
extern const char *const arm32_jit_kind_names[8];
/* Entries before a block is translated. Translating costs a few microseconds per block, mostly fixed: the
 * NtFlushInstructionCache system call and the unwind entry, plus about 0.1-0.2 us per guest instruction to emit.
 * Running translated saves roughly 3-5 ns per guest instruction over threaded code on the big core (bench under
 * qemu: integer code 1.5-6x the threaded speed), i.e. 30-50 ns per entry of a typical 10-instruction block. That
 * pays back after about 50-100 entries; 64 keeps the many blocks of a start-up that run a few times threaded. */
#define ARM32_JIT_HOT 64

/* Execute exactly one instruction (ARM32_EV_NONE if it retired normally). Callers of arm32_step bracket it with
 * arm32_fp_enter / arm32_fp_leave (arm32_run does): the host FPU runs in the guest's FPSCR mode in between, and its
 * cumulative flags are FPSCR's. A host fault that leaves arm32_run early must call arm32_fp_leave itself. */
arm32_event arm32_step(arm32_cpu *cpu);
void arm32_fp_enter(arm32_cpu *cpu);
void arm32_fp_leave(arm32_cpu *cpu);

#ifdef __cplusplus
}
#endif
#endif

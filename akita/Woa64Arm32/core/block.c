/*
 * Predecoded blocks: the fast path of arm32_run.
 *
 * A block is a straight run of guest instructions inside one 4 KB page, decoded once into records (a handler and the
 * operands it needs). Handlers run threaded: each ends in a guaranteed tail call of the next record's handler, a
 * block's last record jumps straight into the next block (a direct branch or the fall-through is linked once its
 * target is known; an indirect branch probes the hash table). Only exits that need the decoder, an event or a stop
 * request return to the dispatcher (run_blocks).
 *
 * Common Thumb-2 integer, load / store and VFP / NEON instructions get their own handlers here, also inside an IT
 * block (an h_itc record before them sets ITSTATE and skips them when the condition fails); everything else (and all
 * of A32) runs the existing decoders on the instruction word, so their semantics stay in one place.
 *
 * Precise state, as with arm32_step: while a record that can fault runs, R15 holds its address (handlers store it
 * before the first guest memory access) and the IT bits are its own (h_itc / h_it records and the generic IT path
 * set them exactly as arm32_step does). Outside a fault R15 is brought up to date when a block is left, so the context is complete
 * whenever the dispatcher, an event or a stop request (cpu->interrupt, polled at every block entry) hands it out.
 *
 * Invalidation: every page has a generation (pgen); a block records it when decoded and is entered only while it
 * matches. arm32_invalidate bumps the generation of each page that ever had a block (cmap), from any thread; other
 * threads see it at their next block entry. Blocks are per thread (struct arm32_cache): no locks on the hot path, and
 * a thread frees nothing another one may run. A cache is bounded: CHUNK-sized pieces up to CACHE_CAP, then it starts
 * over (all its blocks dropped at once, between two blocks, where nothing refers to them).
 *
 * On ARM64 hosts hot blocks are also translated to host code (jit_a64.h, off unless arm32_jit_hot is set).
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "arm32int.h"
#include "fpenv.h"

void *(*arm32_host_alloc)(size_t size);
void (*arm32_host_free)(void *p, size_t size);
#if !defined(__aarch64__) || defined(ARM32_NO_BLOCKS)
const struct arm32_jit_host *arm32_jit_host;
uint32_t arm32_jit_hot, arm32_jit_count;
const char *const arm32_jit_kind_names[8] = { "gen16", "gen32", "gena32", "genit", "vfp-neon", "ldm-stm", "other", "tail" };
#endif

#ifdef ARM32_NO_BLOCKS
/* build-time fallback: the plain interpreter only */
int arm32_blocks_init(void) { return 0; }
struct arm32_cache *arm32_cache_new(void) { return 0; }
void arm32_cache_free(struct arm32_cache *k) { (void)k; }
void arm32_invalidate(uint32_t addr, uint32_t len) { (void)addr; (void)len; }
void arm32_invalidate_all(void) {}
void arm32_cache_stats(struct arm32_cache *k, uint64_t *builds, uint64_t *resets, uint32_t *bytes)
{
    (void)k; *builds = *resets = 0; *bytes = 0;
}
void arm32_blocks_stats(struct arm32_blocks_stats *st) { __builtin_memset(st, 0, sizeof *st); }
arm32_event arm32_run_blocks(arm32_cpu *cpu, uint64_t max_insns) { (void)cpu; (void)max_insns; return ARM32_EV_LIMIT; }
#else

#if !defined(__clang__) || !__has_attribute(musttail)
#error "predecoded blocks need clang's musttail (build with -DARM32_NO_BLOCKS otherwise)"
#endif
#define MUSTTAIL __attribute__((musttail))

#define MAXN       64                   /* instructions per block */
#define MAXR       (2 * MAXN + 2)       /* records per block: an IT-conditional instruction takes two, see decode() */
#define TBITS      13                   /* hash buckets: 8192 */
#define CHUNK      (64u << 10)
#define CACHE_CAP  (4u << 20)           /* per thread */
#define NCHUNKS    (CACHE_CAP / CHUNK)
#define NPAGES     (1u << 20)

typedef struct prec prec;
typedef struct blk blk;
typedef uintptr_t (*hfn)(ARM32_CONTEXT *c, const prec *r, arm32_cpu *cpu);

struct prec {
    hfn fn;
    uint32_t pc;            /* the instruction's address */
    uint32_t imm;           /* immediate, absolute address / target, or the instruction word (generic) */
    uint8_t rd, rn, rm, ra; /* registers; ra also a shift amount or a count */
    uint8_t it;             /* its ITSTATE (generic IT path) */
    uint8_t len;            /* 2 or 4 */
    uint8_t left;           /* records after it in the block (instruction count on an early exit) */
    uint8_t x;              /* shift type, condition, carry mode, rotation */
    union {
        blk *link;          /* direct-branch / fall-through successor, filled in lazily */
        uint64_t k64;       /* other records: the instruction word for the decoders, or a constant */
    };
};

struct blk {
    blk *hnext;             /* hash chain */
    uint32_t key;           /* start address | T */
    uint32_t gen;           /* pgen of its page when decoded */
    uint32_t page;
    uint8_t it0;            /* ITSTATE on entry */
    uint8_t n;              /* instructions */
    uint8_t nr;             /* records (the end record follows them) */
    uint32_t hot;           /* entries, while r[0].fn is h_hot */
    hfn fn0;                /* r[0]'s own handler while h_hot counts, and in a translated block */
    prec r[];
};

struct arm32_cache {
    blk *tab[1u << TBITS];
    uint8_t *chunk[NCHUNKS];
    unsigned nchunk, cur;   /* chunks allocated, the one in use */
    uint32_t used;          /* bytes used in chunk[cur] */
    uint64_t builds, resets;
    struct jit *jit;        /* the translator's code buffers (jit_a64.h) */
    int jit_on, jit_off;    /* blocks are counted / the translator failed for this thread */
    blk *jit_req;           /* a block that got hot, for the dispatcher to translate */
    union { blk b; uint8_t raw[sizeof(blk) + (MAXR + 1) * sizeof(prec)]; } tmp;    /* a block cut short by a budget */
};
static void jit_reset(struct arm32_cache *k);

static uint32_t *pgen;      /* NPAGES generations */
static uint64_t *cmap;      /* NPAGES bits: the page had a block */
static struct arm32_blocks_stats gst;  /* process-wide counters (relaxed atomics: none is on a per-instruction path) */
#define GST_ADD(f, v) __atomic_fetch_add(&gst.f, (v), __ATOMIC_RELAXED)

#define HASH(key) (((uint32_t)(key) * 0x9e3779b1u) >> (32 - TBITS))
#define RG(n) (c->R[(n)])
#define NEXT() MUSTTAIL return r[1].fn(c, r + 1, cpu)
#define SYNC() (c->R[15] = r->pc)
#define H(name) static uintptr_t name(ARM32_CONTEXT *c, const prec *r, arm32_cpu *cpu)
#define IT_MASK ((0x3fu << 10) | (3u << 25))

/* condition masks: bit (NZCV) of cond_tab[cond] = ConditionPassed */
static const uint16_t cond_tab[16] = {
    0xf0f0, 0x0f0f, 0xcccc, 0x3333, 0xff00, 0x00ff, 0xaaaa, 0x5555,
    0x0c0c, 0xf3f3, 0xaa55, 0x55aa, 0x0a05, 0xf5fa, 0xffff, 0xffff,
};
#define COND(cpsr, cond) ((cond_tab[(cond)] >> ((cpsr) >> 28)) & 1)

static inline int enter_ok(const blk *b, arm32_cpu *cpu)
{
    return b->gen == __atomic_load_n(&pgen[b->page], __ATOMIC_RELAXED) && !*cpu->bl_intr &&
           cpu->insn_count + b->n <= cpu->bl_stop;
}

/* to a direct successor (R15 already the target): linked block, or back to the dispatcher to find and link it */
#define GOTO_LINK() do {                                                                            \
        blk *nb_ = r->link;                                                                         \
        if (nb_ && enter_ok(nb_, cpu)) {                                                            \
            cpu->insn_count += nb_->n;                                                              \
            MUSTTAIL return nb_->r[0].fn(c, nb_->r, cpu);                                           \
        }                                                                                           \
        cpu->bl_patch = (void *)&r->link;                                                           \
        return 0;                                                                                   \
    } while (0)

/* to a computed target (R15 and CPSR.T already set, ITSTATE zero): probe the hash table */
#define GOTO_IND() do {                                                                             \
        uint32_t key_ = RG(15) | ((c->Cpsr >> 5) & 1);                                              \
        for (blk *b_ = ((blk **)cpu->bl_tab)[HASH(key_)]; b_; b_ = b_->hnext)                       \
            if (b_->key == key_ && !b_->it0) {                                                      \
                if (!enter_ok(b_, cpu)) break;                                                      \
                cpu->insn_count += b_->n;                                                           \
                MUSTTAIL return b_->r[0].fn(c, b_->r, cpu);                                         \
            }                                                                                       \
        return 0;                                                                                   \
    } while (0)

/* the instruction raised an event: nothing of it done, R15 = it */
#define EV_EXIT(ev) do { RG(15) = r->pc; cpu->insn_count -= r->left + 1u; return (ev); } while (0)

static inline void bxw(ARM32_CONTEXT *c, uint32_t a)
{
    if (a & 1) { c->Cpsr |= CPSR_T; RG(15) = a & ~1u; }
    else       { c->Cpsr &= ~CPSR_T; RG(15) = a & ~3u; }
}

/* ---- flags ---- */
static inline void f_nz(ARM32_CONTEXT *c, uint32_t v)
{
    c->Cpsr = (c->Cpsr & ~(CPSR_N | CPSR_Z)) | (v & CPSR_N) | (v ? 0 : CPSR_Z);
}
/* NZ, and C by mode: 0 kept, 1 cleared, 2 set (a modified immediate's carry-out) */
static inline void f_nzk(ARM32_CONTEXT *c, uint32_t v, unsigned mode)
{
    uint32_t clr = CPSR_N | CPSR_Z | (mode ? CPSR_C : 0);
    c->Cpsr = (c->Cpsr & ~clr) | (v & CPSR_N) | (v ? 0 : CPSR_Z) | (mode == 2 ? CPSR_C : 0);
}
static inline void f_nzc(ARM32_CONTEXT *c, uint32_t v, uint32_t cf)
{
    c->Cpsr = (c->Cpsr & ~(CPSR_N | CPSR_Z | CPSR_C)) | (v & CPSR_N) | (v ? 0 : CPSR_Z) | (cf << 29);
}
/* NZCV of a + b and a - b, in CPSR's bit positions */
#if defined(__aarch64__)
/* AArch64 computes them exactly as AArch32 does (C of a subtraction = NOT borrow) and keeps them in the same bits */
static inline uint32_t nzcv_add(uint32_t a, uint32_t b)
{
    uint64_t f; uint32_t v;
    __asm__("adds %w0, %w2, %w3\n\tmrs %1, nzcv" : "=&r"(v), "=r"(f) : "r"(a), "r"(b) : "cc");
    return (uint32_t)f;
}
static inline uint32_t nzcv_sub(uint32_t a, uint32_t b)
{
    uint64_t f; uint32_t v;
    __asm__("subs %w0, %w2, %w3\n\tmrs %1, nzcv" : "=&r"(v), "=r"(f) : "r"(a), "r"(b) : "cc");
    return (uint32_t)f;
}
#else
static inline uint32_t nzcv_add(uint32_t a, uint32_t b)
{
    uint32_t v = a + b, cf = v < a, vf = ((a ^ v) & (b ^ v)) >> 31;
    return (v & CPSR_N) | (v ? 0 : CPSR_Z) | (cf << 29) | (vf << 28);
}
static inline uint32_t nzcv_sub(uint32_t a, uint32_t b)
{
    uint32_t v = a - b, cf = a >= b, vf = ((a ^ b) & (a ^ v)) >> 31;
    return (v & CPSR_N) | (v ? 0 : CPSR_Z) | (cf << 29) | (vf << 28);
}
#endif
static inline uint32_t f_add(ARM32_CONTEXT *c, uint32_t a, uint32_t b)
{
    uint32_t cpsr = (c->Cpsr & 0x0fffffffu) | nzcv_add(a, b);
    c->Cpsr = cpsr;
    return cpsr;
}
static inline uint32_t f_sub(ARM32_CONTEXT *c, uint32_t a, uint32_t b)
{
    uint32_t cpsr = (c->Cpsr & 0x0fffffffu) | nzcv_sub(a, b);
    c->Cpsr = cpsr;
    return cpsr;
}

/* register operand shifted by a constant: x = 0 LSL (0..31), 1 LSR, 2 ASR (1..31) */
static inline uint32_t shv(ARM32_CONTEXT *c, const prec *r)
{
    uint32_t v = RG(r->rm);
    switch (r->x) {
    case 0: return v << r->ra;
    case 1: return v >> r->ra;
    default: return (uint32_t)((int32_t)v >> r->ra);
    }
}

/* ======================= handlers ======================= */
H(h_nop) { (void)c; NEXT(); }
H(h_end) { RG(15) = r->imm; GOTO_LINK(); }

/* generic: the existing decoders on the instruction word */
H(h_gen16)
{
    exec_state es = { r->pc, r->pc + 2, 0 };
    SYNC();
    arm32_event ev = arm32_thumb16(cpu, &es, r->imm, 0);
    if (ev) { if (ev == ARM32_EV_UNDEFINED) cpu->event_insn = r->imm; EV_EXIT(ev); }
    if (es.branched) { cpu->insn_count -= r->left; RG(15) = es.next_pc; GOTO_IND(); }
    NEXT();
}
H(h_gen32)
{
    exec_state es = { r->pc, r->pc + 4, 0 };
    SYNC();
    arm32_event ev = arm32_thumb32(cpu, &es, r->imm);
    if (ev) { if (ev == ARM32_EV_UNDEFINED) cpu->event_insn = r->imm; EV_EXIT(ev); }
    if (es.branched) { cpu->insn_count -= r->left; RG(15) = es.next_pc; GOTO_IND(); }
    NEXT();
}
H(h_gena32)
{
    exec_state es = { r->pc, r->pc + 4, 0 };
    SYNC();
    arm32_event ev = arm32_a32(cpu, &es, r->imm);
    if (ev) { if (ev == ARM32_EV_UNDEFINED) cpu->event_insn = r->imm; EV_EXIT(ev); }
    if (es.branched) { cpu->insn_count -= r->left; RG(15) = es.next_pc; GOTO_IND(); }
    NEXT();
}
/* inside an IT block: condition, then the instruction, ITSTATE advancing either way (as arm32_step) */
H(h_genit)
{
    unsigned it = r->it;
    c->Cpsr = it_set(c->Cpsr, it);
    if (!COND(c->Cpsr, it >> 4)) { c->Cpsr = it_set(c->Cpsr, it_advance(it)); NEXT(); }
    exec_state es = { r->pc, r->pc + r->len, 0 };
    SYNC();
    arm32_event ev = r->len == 4 ? arm32_thumb32(cpu, &es, r->imm) : arm32_thumb16(cpu, &es, r->imm, 1);
    if (ev) { if (ev == ARM32_EV_UNDEFINED) cpu->event_insn = r->imm; EV_EXIT(ev); }
    c->Cpsr = it_set(c->Cpsr, it_advance(it));
    if (es.branched) {
        cpu->insn_count -= r->left;
        RG(15) = es.next_pc;
        if (c->Cpsr & IT_MASK) return 0;    /* a branch not last in its IT block (UNPREDICTABLE): the dispatcher */
        GOTO_IND();
    }
    NEXT();
}
H(h_it) { c->Cpsr = it_set(c->Cpsr, r->imm); NEXT(); }
/* An IT-conditional instruction with a fast handler is two records: this one, then the instruction's own. It sets
 * ITSTATE to the instruction's (imm; 0 before a branch, which ends its IT block) so a fault or an event reports it,
 * and skips the instruction when its condition (x) fails. After the IT block (or at the block's end inside it) an
 * h_it record sets the next ITSTATE. Neither counts as an instruction (len 0). */
H(h_itc)
{
    c->Cpsr = it_set(c->Cpsr, r->imm);
    if (!COND(c->Cpsr, r->x)) MUSTTAIL return r[2].fn(c, r + 2, cpu);
    NEXT();
}

/* ---- moves and arithmetic ---- */
H(h_mov_i)  { RG(r->rd) = r->imm; NEXT(); }
H(h_movt)   { RG(r->rd) = (RG(r->rd) & 0xffffu) | r->imm; NEXT(); }
H(h_movs_i) { RG(r->rd) = r->imm; f_nzk(c, r->imm, r->x); NEXT(); }
H(h_add_ri) { RG(r->rd) = RG(r->rn) + r->imm; NEXT(); }
H(h_rsb_ri) { RG(r->rd) = r->imm - RG(r->rn); NEXT(); }
H(h_and_ri) { RG(r->rd) = RG(r->rn) & r->imm; NEXT(); }
H(h_orr_ri) { RG(r->rd) = RG(r->rn) | r->imm; NEXT(); }
H(h_eor_ri) { RG(r->rd) = RG(r->rn) ^ r->imm; NEXT(); }
H(h_adds_ri) { uint32_t a = RG(r->rn); RG(r->rd) = a + r->imm; f_add(c, a, r->imm); NEXT(); }
H(h_subs_ri) { uint32_t a = RG(r->rn); RG(r->rd) = a - r->imm; f_sub(c, a, r->imm); NEXT(); }
H(h_rsbs_ri) { uint32_t a = RG(r->rn); RG(r->rd) = r->imm - a; f_sub(c, r->imm, a); NEXT(); }
H(h_cmp_ri)  { f_sub(c, RG(r->rn), r->imm); NEXT(); }
H(h_cmn_ri)  { f_add(c, RG(r->rn), r->imm); NEXT(); }
H(h_ands_ri) { uint32_t v = RG(r->rn) & r->imm; RG(r->rd) = v; f_nzk(c, v, r->x); NEXT(); }
H(h_orrs_ri) { uint32_t v = RG(r->rn) | r->imm; RG(r->rd) = v; f_nzk(c, v, r->x); NEXT(); }
H(h_eors_ri) { uint32_t v = RG(r->rn) ^ r->imm; RG(r->rd) = v; f_nzk(c, v, r->x); NEXT(); }
H(h_tst_ri)  { f_nzk(c, RG(r->rn) & r->imm, r->x); NEXT(); }
H(h_teq_ri)  { f_nzk(c, RG(r->rn) ^ r->imm, r->x); NEXT(); }

H(h_mov_rs) { RG(r->rd) = shv(c, r); NEXT(); }
H(h_mvn_rs) { RG(r->rd) = ~shv(c, r); NEXT(); }
H(h_add_rs) { RG(r->rd) = RG(r->rn) + shv(c, r); NEXT(); }
H(h_sub_rs) { RG(r->rd) = RG(r->rn) - shv(c, r); NEXT(); }
H(h_rsb_rs) { RG(r->rd) = shv(c, r) - RG(r->rn); NEXT(); }
H(h_and_rs) { RG(r->rd) = RG(r->rn) & shv(c, r); NEXT(); }
H(h_bic_rs) { RG(r->rd) = RG(r->rn) & ~shv(c, r); NEXT(); }
H(h_orr_rs) { RG(r->rd) = RG(r->rn) | shv(c, r); NEXT(); }
H(h_orn_rs) { RG(r->rd) = RG(r->rn) | ~shv(c, r); NEXT(); }
H(h_eor_rs) { RG(r->rd) = RG(r->rn) ^ shv(c, r); NEXT(); }
H(h_adds_rs) { uint32_t a = RG(r->rn), b = shv(c, r); RG(r->rd) = a + b; f_add(c, a, b); NEXT(); }
H(h_subs_rs) { uint32_t a = RG(r->rn), b = shv(c, r); RG(r->rd) = a - b; f_sub(c, a, b); NEXT(); }
H(h_cmp_rs)  { f_sub(c, RG(r->rn), shv(c, r)); NEXT(); }
H(h_cmn_rs)  { f_add(c, RG(r->rn), shv(c, r)); NEXT(); }
/* flag-setting logical forms are only fast with LSL #0, where the shifter leaves C alone */
H(h_movs_rs) { uint32_t v = RG(r->rm); RG(r->rd) = v; f_nz(c, v); NEXT(); }
H(h_mvns_rs) { uint32_t v = ~RG(r->rm); RG(r->rd) = v; f_nz(c, v); NEXT(); }
H(h_ands_rs) { uint32_t v = RG(r->rn) & RG(r->rm); RG(r->rd) = v; f_nz(c, v); NEXT(); }
H(h_bics_rs) { uint32_t v = RG(r->rn) & ~RG(r->rm); RG(r->rd) = v; f_nz(c, v); NEXT(); }
H(h_orrs_rs) { uint32_t v = RG(r->rn) | RG(r->rm); RG(r->rd) = v; f_nz(c, v); NEXT(); }
H(h_eors_rs) { uint32_t v = RG(r->rn) ^ RG(r->rm); RG(r->rd) = v; f_nz(c, v); NEXT(); }
H(h_tst_rs)  { f_nz(c, RG(r->rn) & RG(r->rm)); NEXT(); }
H(h_teq_rs)  { f_nz(c, RG(r->rn) ^ RG(r->rm)); NEXT(); }
H(h_muls)    { uint32_t v = RG(r->rn) * RG(r->rm); RG(r->rd) = v; f_nz(c, v); NEXT(); }

/* 16-bit shifts by an immediate (flag-setting; amount in ra: LSL 1..31, LSR / ASR 1..32) */
H(h_lsls_i) { uint32_t v = RG(r->rm); unsigned n = r->ra; uint32_t o = v << n; RG(r->rd) = o; f_nzc(c, o, (v >> (32 - n)) & 1); NEXT(); }
H(h_lsrs_i) { uint32_t v = RG(r->rm); unsigned n = r->ra; uint32_t o = n < 32 ? v >> n : 0; RG(r->rd) = o; f_nzc(c, o, (v >> (n - 1)) & 1); NEXT(); }
H(h_asrs_i) { uint32_t v = RG(r->rm); unsigned n = r->ra; uint32_t o = (uint32_t)((int32_t)v >> (n < 32 ? n : 31)); RG(r->rd) = o; f_nzc(c, o, (v >> (n - 1)) & 1); NEXT(); }
/* shifts by a register (no flags) */
H(h_lslv) { unsigned n = RG(r->rm) & 0xff; RG(r->rd) = n < 32 ? RG(r->rn) << n : 0; NEXT(); }
H(h_lsrv) { unsigned n = RG(r->rm) & 0xff; RG(r->rd) = n < 32 ? RG(r->rn) >> n : 0; NEXT(); }
H(h_asrv) { unsigned n = RG(r->rm) & 0xff; RG(r->rd) = (uint32_t)((int32_t)RG(r->rn) >> (n < 32 ? n : 31)); NEXT(); }

/* extends (rotation in x), with an optional add */
H(h_sxth) { RG(r->rd) = (uint32_t)(int16_t)ror32(RG(r->rm), r->x); NEXT(); }
H(h_sxtb) { RG(r->rd) = (uint32_t)(int8_t)ror32(RG(r->rm), r->x); NEXT(); }
H(h_uxth) { RG(r->rd) = ror32(RG(r->rm), r->x) & 0xffffu; NEXT(); }
H(h_uxtb) { RG(r->rd) = ror32(RG(r->rm), r->x) & 0xffu; NEXT(); }
H(h_sxtah) { RG(r->rd) = RG(r->rn) + (uint32_t)(int16_t)ror32(RG(r->rm), r->x); NEXT(); }
H(h_sxtab) { RG(r->rd) = RG(r->rn) + (uint32_t)(int8_t)ror32(RG(r->rm), r->x); NEXT(); }
H(h_uxtah) { RG(r->rd) = RG(r->rn) + (ror32(RG(r->rm), r->x) & 0xffffu); NEXT(); }
H(h_uxtab) { RG(r->rd) = RG(r->rn) + (ror32(RG(r->rm), r->x) & 0xffu); NEXT(); }
H(h_ubfx) { RG(r->rd) = (RG(r->rn) >> r->x) & r->imm; NEXT(); }
H(h_sbfx) { RG(r->rd) = (uint32_t)((int32_t)((RG(r->rn) >> r->x) << r->ra) >> r->ra); NEXT(); }
H(h_clz)  { uint32_t v = RG(r->rm); RG(r->rd) = v ? (uint32_t)__builtin_clz(v) : 32; NEXT(); }
H(h_rev)  { RG(r->rd) = __builtin_bswap32(RG(r->rm)); NEXT(); }

/* ---- multiplies and divides ---- */
H(h_mul) { RG(r->rd) = RG(r->rn) * RG(r->rm); NEXT(); }
H(h_mla) { RG(r->rd) = RG(r->rn) * RG(r->rm) + RG(r->ra); NEXT(); }
H(h_mls) { RG(r->rd) = RG(r->ra) - RG(r->rn) * RG(r->rm); NEXT(); }
H(h_umull) { uint64_t v = (uint64_t)RG(r->rn) * RG(r->rm); RG(r->rd) = (uint32_t)v; RG(r->ra) = (uint32_t)(v >> 32); NEXT(); }
H(h_smull) { uint64_t v = (uint64_t)((int64_t)(int32_t)RG(r->rn) * (int32_t)RG(r->rm)); RG(r->rd) = (uint32_t)v; RG(r->ra) = (uint32_t)(v >> 32); NEXT(); }
H(h_umlal) {
    uint64_t v = (((uint64_t)RG(r->ra) << 32) | RG(r->rd)) + (uint64_t)RG(r->rn) * RG(r->rm);
    RG(r->rd) = (uint32_t)v; RG(r->ra) = (uint32_t)(v >> 32); NEXT();
}
H(h_smlal) {
    uint64_t v = (((uint64_t)RG(r->ra) << 32) | RG(r->rd)) + (uint64_t)((int64_t)(int32_t)RG(r->rn) * (int32_t)RG(r->rm));
    RG(r->rd) = (uint32_t)v; RG(r->ra) = (uint32_t)(v >> 32); NEXT();
}
H(h_sdiv) {
    int32_t a = (int32_t)RG(r->rn), b = (int32_t)RG(r->rm);
    RG(r->rd) = b == 0 ? 0 : (a == INT32_MIN && b == -1) ? (uint32_t)a : (uint32_t)(a / b);
    NEXT();
}
H(h_udiv) { uint32_t a = RG(r->rn), b = RG(r->rm); RG(r->rd) = b ? a / b : 0; NEXT(); }

/* ---- loads and stores: _ri [rn, #imm], _rr [rn, rm, LSL x], _pre [rn, #imm]!, _post [rn], #imm, _a [abs] ---- */
#define LOADS(name, LD)                                                                                      \
    H(h_##name##_ri) { SYNC(); RG(r->rd) = LD(RG(r->rn) + r->imm); NEXT(); }                               \
    H(h_##name##_rr) { SYNC(); RG(r->rd) = LD(RG(r->rn) + (RG(r->rm) << r->x)); NEXT(); }                  \
    H(h_##name##_pre) { SYNC(); uint32_t a = RG(r->rn) + r->imm, v = LD(a); RG(r->rn) = a; RG(r->rd) = v; NEXT(); } \
    H(h_##name##_post) { SYNC(); uint32_t a = RG(r->rn), v = LD(a); RG(r->rn) = a + r->imm; RG(r->rd) = v; NEXT(); }
#define STORES(name, ST)                                                                                     \
    H(h_##name##_ri) { SYNC(); ST(RG(r->rn) + r->imm, RG(r->rd)); NEXT(); }                                \
    H(h_##name##_rr) { SYNC(); ST(RG(r->rn) + (RG(r->rm) << r->x), RG(r->rd)); NEXT(); }                   \
    H(h_##name##_pre) { SYNC(); uint32_t a = RG(r->rn) + r->imm, v = RG(r->rd); ST(a, v); RG(r->rn) = a; NEXT(); } \
    H(h_##name##_post) { SYNC(); uint32_t a = RG(r->rn), v = RG(r->rd); ST(a, v); RG(r->rn) = a + r->imm; NEXT(); }

#define LD32(a)  rd32(a)
#define LD16(a)  ((uint32_t)rd16(a))
#define LD8(a)   ((uint32_t)rd8(a))
#define LDS16(a) ((uint32_t)(int16_t)rd16(a))
#define LDS8(a)  ((uint32_t)(int8_t)rd8(a))
#define ST32(a, v) wr32((a), (v))
#define ST16(a, v) wr16((a), (uint16_t)(v))
#define ST8(a, v)  wr8((a), (uint8_t)(v))
LOADS(ldr, LD32) LOADS(ldrh, LD16) LOADS(ldrb, LD8) LOADS(ldrsh, LDS16) LOADS(ldrsb, LDS8)
STORES(str, ST32) STORES(strh, ST16) STORES(strb, ST8)
H(h_ldr_a) { SYNC(); RG(r->rd) = rd32(r->imm); NEXT(); }
H(h_ldrd_ri) { SYNC(); uint32_t a = RG(r->rn) + r->imm, v1 = rd32(a), v2 = rd32(a + 4); RG(r->rd) = v1; RG(r->ra) = v2; NEXT(); }
H(h_strd_ri) { SYNC(); uint32_t a = RG(r->rn) + r->imm; wr32(a, RG(r->rd)); wr32(a + 4, RG(r->ra)); NEXT(); }

/* PUSH / POP (STMDB SP! / LDMIA SP!, SP not in the list): list in imm, count in ra. Loads all before any register
 * changes, as the decoders do, so a fault leaves the registers as they were. */
H(h_push)
{
    SYNC();
    uint32_t a = RG(13) - 4u * r->ra, p = a;
    for (uint32_t l = r->imm; l; l &= l - 1, p += 4) wr32(p, RG(__builtin_ctz(l)));
    RG(13) = a;
    NEXT();
}
static inline uint32_t pop_regs(ARM32_CONTEXT *c, const prec *r, uint32_t *pcv)
{
    uint32_t vals[16], a = RG(13);
    for (uint32_t l = r->imm; l; l &= l - 1, a += 4) vals[__builtin_ctz(l)] = rd32(a);
    for (uint32_t l = r->imm & 0x7fffu; l; l &= l - 1) RG(__builtin_ctz(l)) = vals[__builtin_ctz(l)];
    RG(13) = a;
    *pcv = vals[15];
    return a;
}
H(h_pop) { uint32_t pcv; SYNC(); pop_regs(c, r, &pcv); NEXT(); }
H(h_pop_pc) { uint32_t pcv; SYNC(); pop_regs(c, r, &pcv); bxw(c, pcv); GOTO_IND(); }

/* ---- branches (always a block's last instruction) ---- */
H(h_b)   { RG(15) = r->imm; GOTO_LINK(); }
H(h_bl)  { RG(14) = (r->pc + 4) | 1; RG(15) = r->imm; GOTO_LINK(); }
/* not taken: through the end record (its own dispatch: a shared indirect jump for both ways predicts worse) */
H(h_bcc) { if (COND(c->Cpsr, r->x)) { RG(15) = r->imm; GOTO_LINK(); } NEXT(); }
/* a compare or a flag-setting subtract fused with the conditional branch after it (the block's last two records):
 * flags written as usual, then the branch decided on them without another dispatch */
#define BCC_TAIL(cpsr) do {                                                                         \
        r++;                                                                                        \
        if (COND((cpsr), r->x)) { RG(15) = r->imm; GOTO_LINK(); }                                   \
        NEXT();                                                                                     \
    } while (0)
H(h_cmp_ri_bcc)  { uint32_t f = f_sub(c, RG(r->rn), r->imm); BCC_TAIL(f); }
H(h_cmp_rs_bcc)  { uint32_t f = f_sub(c, RG(r->rn), shv(c, r)); BCC_TAIL(f); }
H(h_cmn_ri_bcc)  { uint32_t f = f_add(c, RG(r->rn), r->imm); BCC_TAIL(f); }
H(h_subs_ri_bcc) { uint32_t a = RG(r->rn); RG(r->rd) = a - r->imm; uint32_t f = f_sub(c, a, r->imm); BCC_TAIL(f); }
H(h_adds_ri_bcc) { uint32_t a = RG(r->rn); RG(r->rd) = a + r->imm; uint32_t f = f_add(c, a, r->imm); BCC_TAIL(f); }
H(h_cbz) { if (!RG(r->rn)) { RG(15) = r->imm; GOTO_LINK(); } NEXT(); }
H(h_cbnz) { if (RG(r->rn)) { RG(15) = r->imm; GOTO_LINK(); } NEXT(); }
H(h_bx)  { bxw(c, RG(r->rm)); GOTO_IND(); }
H(h_blx) { uint32_t t = RG(r->rm); RG(14) = (r->pc + 2) | 1; bxw(c, t); GOTO_IND(); }

/* ---- VFP / Advanced SIMD (outside IT blocks). The expressions are vfp.c's, evaluated the same way with the host FPU
 * in the guest's mode, so rounding, FZ, DN and the cumulative flags come out identical. Multi-word memory accesses run
 * the decoders when they cross a page end, so a fault there leaves exactly their partial state; within a page an
 * access faults on its first word or not at all. ---- */
#define SW(c) ((uint32_t *)(c)->D)      /* the register file as 32-bit words: S0..S31 = D0..D15 */
#define CROSS(a, n) (((a) & 0xfffu) + (n) > 0x1000u)
/* the instruction (k64, r->len) on the decoders: rare cases of a fast record */
#define GENK() do {                                                                                     \
        exec_state es_ = { r->pc, r->pc + r->len, 0 };                                              \
        uint32_t w_ = (uint32_t)r->k64;                                                              \
        SYNC();                                                                                     \
        arm32_event ev_ = r->len == 4 ? arm32_thumb32(cpu, &es_, w_) : arm32_thumb16(cpu, &es_, w_, 0); \
        if (ev_) { if (ev_ == ARM32_EV_UNDEFINED) cpu->event_insn = w_; EV_EXIT(ev_); }             \
        if (es_.branched) { cpu->insn_count -= r->left; RG(15) = es_.next_pc; GOTO_IND(); }         \
        NEXT();                                                                                     \
    } while (0)

static inline float sget(ARM32_CONTEXT *c, unsigned n) { float f; __builtin_memcpy(&f, SW(c) + n, 4); return f; }
static inline void sput(ARM32_CONTEXT *c, unsigned n, float f) { __builtin_memcpy(SW(c) + n, &f, 4); }
static inline double dget(ARM32_CONTEXT *c, unsigned n) { double d; __builtin_memcpy(&d, &c->D[n], 8); return d; }
static inline void dput(ARM32_CONTEXT *c, unsigned n, double d) { __builtin_memcpy(&c->D[n], &d, 8); }

/* three-operand arithmetic: d (rd) op= n (rn), m (rm); a = Sn/Dn, b = Sm/Dm, d = the old Sd/Dd */
#define VFP3(name, expr)                                                                                    \
    H(name##_s) { float a = sget(c, r->rn), b = sget(c, r->rm), d = sget(c, r->rd); (void)a; (void)d; sput(c, r->rd, expr); NEXT(); } \
    H(name##_d) { double a = dget(c, r->rn), b = dget(c, r->rm), d = dget(c, r->rd); (void)a; (void)d; dput(c, r->rd, expr); NEXT(); }
VFP3(h_vmla, d + a * b)
VFP3(h_vmls, d - a * b)
VFP3(h_vnmls, -d + a * b)
VFP3(h_vnmla, -d - a * b)
VFP3(h_vmul, a * b)
VFP3(h_vnmul, -(a * b))
VFP3(h_vadd, a + b)
VFP3(h_vsub, a - b)
VFP3(h_vdiv, a / b)
/* fused (the type picks __builtin_fma or _fmaf, as vfp.c's fma / fmaf) */
#define VFPF(name, sa, sd)                                                                                  \
    H(name##_s) { float a = sget(c, r->rn), b = sget(c, r->rm), d = sget(c, r->rd); sput(c, r->rd, __builtin_fmaf(sa a, b, sd d)); NEXT(); } \
    H(name##_d) { double a = dget(c, r->rn), b = dget(c, r->rm), d = dget(c, r->rd); dput(c, r->rd, __builtin_fma(sa a, b, sd d)); NEXT(); }
VFPF(h_vfnms, +, -)
VFPF(h_vfnma, -, -)
VFPF(h_vfma, +, +)
VFPF(h_vfms, -, +)
H(h_vsqrt_s) { sput(c, r->rd, __builtin_sqrtf(sget(c, r->rm))); NEXT(); }
H(h_vsqrt_d) { dput(c, r->rd, __builtin_sqrt(dget(c, r->rm))); NEXT(); }

H(h_vmovr_s) { SW(c)[r->rd] = SW(c)[r->rm]; NEXT(); }
H(h_vmovr_d) { c->D[r->rd] = c->D[r->rm]; NEXT(); }
H(h_vabs_s)  { SW(c)[r->rd] = SW(c)[r->rm] & 0x7fffffffu; NEXT(); }
H(h_vabs_d)  { c->D[r->rd] = c->D[r->rm] & ~(1ull << 63); NEXT(); }
H(h_vneg_s)  { SW(c)[r->rd] = SW(c)[r->rm] ^ 0x80000000u; NEXT(); }
H(h_vneg_d)  { c->D[r->rd] = c->D[r->rm] ^ (1ull << 63); NEXT(); }
H(h_vmovi_s) { SW(c)[r->rd] = r->imm; NEXT(); }
H(h_vmovi_d) { c->D[r->rd] = (uint64_t)r->imm << 32; NEXT(); }

/* VCMP / VCMPE: x bit 0 = E (any NaN is invalid), bit 1 = with zero, bit 2 = double */
static void vfp_compare(arm32_cpu *cpu, double a, double b)
{
    uint32_t f;
    if (a != a || b != b) f = 0x3;
    else if (a == b)      f = 0x6;
    else if (a < b)       f = 0x8;
    else                  f = 0x2;
    FPSCR = (FPSCR & 0x0fffffffu) | (f << 28);
}
H(h_vcmp)
{
    unsigned dbl = r->x & 4;
    double a = dbl ? dget(c, r->rd) : (double)sget(c, r->rd), b = (r->x & 2) ? 0.0 : dbl ? dget(c, r->rm) : (double)sget(c, r->rm);
    if ((r->x & 1) && (a != a || b != b)) FPSCR |= 1;
    vfp_compare(cpu, a, b);
    NEXT();
}
/* VCVT */
H(h_vcvt_ds) { dput(c, r->rd, (double)sget(c, r->rm)); NEXT(); }
H(h_vcvt_sd) { sput(c, r->rd, (float)dget(c, r->rm)); NEXT(); }
H(h_vcvt_if)                                    /* x bit 0 = signed source, bit 1 = double result */
{
    uint32_t v32 = SW(c)[r->rm];
    double v = (r->x & 1) ? (double)(int32_t)v32 : (double)v32;
    if (r->x & 2) dput(c, r->rd, v); else sput(c, r->rd, (float)v);
    NEXT();
}
H(h_vcvt_fi)                                    /* x bit 0 = signed result, bit 1 = double source, bit 2 = towards zero */
{
    unsigned rmode = (r->x & 4) ? 3 : BITS(FPSCR, 23, 22);
    SW(c)[r->rd] = arm32_vfp_to_int(cpu, (r->x >> 1) & 1, r->rm, r->x & 1, rmode);
    NEXT();
}
/* VMRS Rt, FPSCR / APSR_nzcv: the host holds the cumulative flags */
H(h_vmrs)      { FPSCR |= host_fp_flags(); RG(r->rd) = FPSCR; NEXT(); }
H(h_vmrs_apsr) { FPSCR |= host_fp_flags(); c->Cpsr = (c->Cpsr & 0x0fffffffu) | (FPSCR & 0xf0000000u); NEXT(); }
/* core <-> extension register moves (rd / ra = core registers, rm = word or D index) */
H(h_vmov_rs)  { RG(r->rd) = SW(c)[r->rm]; NEXT(); }
H(h_vmov_sr)  { SW(c)[r->rm] = RG(r->rd); NEXT(); }
H(h_vmov_rrd) { uint64_t v = c->D[r->rm]; RG(r->rd) = (uint32_t)v; RG(r->ra) = (uint32_t)(v >> 32); NEXT(); }
H(h_vmov_drr) { c->D[r->rm] = RG(r->rd) | ((uint64_t)RG(r->ra) << 32); NEXT(); }
H(h_vmov_rss) { uint32_t a = SW(c)[r->rm], b = SW(c)[r->rm + 1]; RG(r->rd) = a; RG(r->ra) = b; NEXT(); }
H(h_vmov_ssr) { SW(c)[r->rm] = RG(r->rd); SW(c)[r->rm + 1] = RG(r->ra); NEXT(); }

/* VLDR / VSTR: rd = word (S) or D index, imm = offset (or the address, _a) */
H(h_vldr_s)   { SYNC(); SW(c)[r->rd] = rd32(RG(r->rn) + r->imm); NEXT(); }
H(h_vldr_s_a) { SYNC(); SW(c)[r->rd] = rd32(r->imm); NEXT(); }
H(h_vldr_d)   { SYNC(); uint32_t a = RG(r->rn) + r->imm; uint64_t lo = rd32(a), hi = rd32(a + 4); c->D[r->rd] = lo | (hi << 32); NEXT(); }
H(h_vldr_d_a) { SYNC(); uint32_t a = r->imm; uint64_t lo = rd32(a), hi = rd32(a + 4); c->D[r->rd] = lo | (hi << 32); NEXT(); }
H(h_vstr_s)   { SYNC(); wr32(RG(r->rn) + r->imm, SW(c)[r->rd]); NEXT(); }
H(h_vstr_d)
{
    uint32_t a = RG(r->rn) + r->imm;
    if (CROSS(a, 8)) GENK();
    SYNC();
    wr32(a, (uint32_t)c->D[r->rd]); wr32(a + 4, (uint32_t)(c->D[r->rd] >> 32));
    NEXT();
}
/* VLDM / VSTM / VPUSH / VPOP: rd = first word, ra = words, x bit 0 = writeback, bit 1 = decrement before */
H(h_vldm)
{
    uint32_t base = RG(r->rn), n = r->ra * 4u, a = (r->x & 2) ? base - n : base;
    if (CROSS(a, n)) GENK();
    SYNC();
    __builtin_memcpy(SW(c) + r->rd, gptr(a), n);
    if (r->x & 1) RG(r->rn) = (r->x & 2) ? base - n : base + n;
    NEXT();
}
H(h_vstm)
{
    uint32_t base = RG(r->rn), n = r->ra * 4u, a = (r->x & 2) ? base - n : base;
    if (CROSS(a, n)) GENK();
    SYNC();
    __builtin_memcpy(gptr(a), SW(c) + r->rd, n);
    if (r->x & 1) RG(r->rn) = (r->x & 2) ? base - n : base + n;
    NEXT();
}
/* VLD1 / VST1 (multiple, any element size: the bytes are in memory order either way): rd = first D, ra = registers,
 * x = 0 no writeback, 1 by the size, 2 by Rm */
H(h_vld1)
{
    uint32_t a = RG(r->rn), n = r->ra * 8u;
    if (CROSS(a, n)) GENK();
    SYNC();
    __builtin_memcpy(&c->D[r->rd], gptr(a), n);
    if (r->x) RG(r->rn) = a + (r->x == 1 ? n : RG(r->rm));
    NEXT();
}
H(h_vst1)
{
    uint32_t a = RG(r->rn), n = r->ra * 8u;
    if (CROSS(a, n)) GENK();
    SYNC();
    __builtin_memcpy(gptr(a), &c->D[r->rd], n);
    if (r->x) RG(r->rn) = a + (r->x == 1 ? n : RG(r->rm));
    NEXT();
}
/* VMOV.32 between a core register (rd) and a D lane (word index rm) */
H(h_vmov_rsc) { RG(r->rd) = SW(c)[r->rm]; NEXT(); }
H(h_vmov_scr) { SW(c)[r->rm] = RG(r->rd); NEXT(); }

/* Advanced SIMD data processing: the decoder's own entry on the A32 form (imm; the Thumb word in k64 for events) */
H(h_neondp)
{
    arm32_event ev = arm32_neon_dp_a32(cpu, r->imm);
    if (ev) { if (ev == ARM32_EV_UNDEFINED) cpu->event_insn = (uint32_t)r->k64; EV_EXIT(ev); }
    NEXT();
}
/* and its most common integer forms: ra = registers (1 or 2, even numbers for 2), k64 = lane sign bits (add / sub) */
#define NEON3(name, expr)                                                                                    \
    H(name) { for (unsigned i = 0; i < r->ra; i++) { uint64_t x = c->D[r->rn + i], y = c->D[r->rm + i], d = c->D[r->rd + i]; (void)d; c->D[r->rd + i] = (expr); } NEXT(); }
NEON3(h_vand, x & y)
NEON3(h_vbic, x & ~y)
NEON3(h_vorr, x | y)
NEON3(h_veor, x ^ y)
NEON3(h_vbsl, (d & x) | (~d & y))
NEON3(h_vadd_i, ((x & ~r->k64) + (y & ~r->k64)) ^ ((x ^ y) & r->k64))
NEON3(h_vsub_i, ((x | r->k64) - (y & ~r->k64)) ^ ((x ^ ~y) & r->k64))

/* LDM / STM (IA or DB; not SP-only PUSH / POP, not with PC): imm = list, ra = count, x bit 0 = writeback,
 * bit 1 = decrement before. Loads read everything before any register changes, as the decoders do. */
H(h_ldm)
{
    uint32_t base = RG(r->rn), n = r->ra * 4u, a = (r->x & 2) ? base - n : base, vals[15];
    SYNC();
    for (uint32_t l = r->imm; l; l &= l - 1, a += 4) vals[__builtin_ctz(l)] = rd32(a);
    if ((r->x & 1) && !(r->imm & (1u << r->rn))) RG(r->rn) = (r->x & 2) ? base - n : base + n;
    for (uint32_t l = r->imm; l; l &= l - 1) RG(__builtin_ctz(l)) = vals[__builtin_ctz(l)];
    NEXT();
}
H(h_stm)
{
    uint32_t base = RG(r->rn), n = r->ra * 4u, a = (r->x & 2) ? base - n : base;
    if (CROSS(a, n)) GENK();
    SYNC();
    for (uint32_t l = r->imm; l; l &= l - 1, a += 4) wr32(a, RG(__builtin_ctz(l)));
    if (r->x & 1) RG(r->rn) = (r->x & 2) ? base - n : base + n;
    NEXT();
}
/* MRC p15 TPIDRURW / TPIDRURO: the TEB pointer reads of every API call */
/* DMB (any option): the host's full barrier covers every guest domain and type */
H(h_dmb) { __atomic_thread_fence(__ATOMIC_SEQ_CST); NEXT(); }
H(h_mrc_tpidrurw) { RG(r->rd) = cpu->tpidrurw; NEXT(); }
H(h_mrc_tpidruro) { RG(r->rd) = cpu->tpidruro; NEXT(); }

/* ======================= decoding into records ======================= */
static inline void set3(prec *p, hfn fn, unsigned rd, unsigned rn, unsigned rm)
{
    p->fn = fn; p->rd = (uint8_t)rd; p->rn = (uint8_t)rn; p->rm = (uint8_t)rm;
}
static inline void seti(prec *p, hfn fn, unsigned rd, unsigned rn, uint32_t imm)
{
    p->fn = fn; p->rd = (uint8_t)rd; p->rn = (uint8_t)rn; p->imm = imm;
}

/* VFP / Advanced SIMD / coprocessor space (T32 outside IT): the fast records, else the generic one (p->fn stays) */
#define SNUM(v, b) (((v) << 1) | (b))
#define DNUM(v, b) (((b) << 4) | (v))
static void cls_cp(prec *p, uint32_t insn)
{
    uint32_t pcv = p->pc + 4;
    p->k64 = insn;
    if ((insn & 0xef000000u) == 0xef000000u) {          /* Advanced SIMD data processing */
        uint32_t a32 = 0xf2000000u | (BIT(insn, 28) << 24) | (insn & 0x00ffffffu);
        unsigned U = BIT(a32, 24), D = BIT(a32, 22), N = BIT(a32, 7), Q = BIT(a32, 6), M = BIT(a32, 5);
        unsigned d = DNUM(BITS(a32, 15, 12), D), n = DNUM(BITS(a32, 19, 16), N), m = DNUM(a32 & 15, M);
        p->fn = h_neondp; p->imm = a32;
        if (!BIT(a32, 23) && !(Q && ((d | n | m) & 1))) {   /* 3 registers of the same length */
            unsigned A = BITS(a32, 11, 8), B = BIT(a32, 4), C = BITS(a32, 21, 20);
            static const uint64_t sign[4] = { 0x8080808080808080ull, 0x8000800080008000ull, 0x8000000080000000ull, 0x8000000000000000ull };
            hfn f = 0;
            if (A == 1 && B == 1) {
                static const hfn lg[8] = { h_vand, h_vbic, h_vorr, 0, h_veor, h_vbsl, 0, 0 };
                f = lg[(U << 2) | C];
            } else if (A == 8 && B == 0) {
                f = U ? h_vsub_i : h_vadd_i;
                p->k64 = sign[C];
            }
            if (f) { set3(p, f, d, n, m); p->ra = (uint8_t)(Q ? 2 : 1); }
            else p->k64 = insn;
        }
        return;
    }
    if ((insn & 0xff100000u) == 0xf9000000u) {          /* element / structure load / store: VLD1 / VST1 multiple */
        unsigned type = BITS(insn, 11, 8), align = BITS(insn, 5, 4), rn = BITS(insn, 19, 16), rm = insn & 15;
        unsigned d = DNUM(BITS(insn, 15, 12), BIT(insn, 22)), nregs;
        if (BIT(insn, 23) || rn == 15) return;
        switch (type) {
        case 7:  nregs = 1; if (align & 2) return; break;
        case 10: nregs = 2; if (align == 3) return; break;
        case 6:  nregs = 3; if (align & 2) return; break;
        case 2:  nregs = 4; break;
        default: return;
        }
        if (d + nregs > 32) return;
        set3(p, BIT(insn, 21) ? h_vld1 : h_vst1, d, rn, rm);
        p->ra = (uint8_t)nregs;
        p->x = (uint8_t)(rm == 15 ? 0 : rm == 13 ? 1 : 2);
        return;
    }
    unsigned coproc = BITS(insn, 11, 8), rt = BITS(insn, 15, 12);
    if (coproc == 15) {                                 /* MRC p15, 0, Rt, c13, c0, 2 / 3 */
        if ((insn & 0xffff0fffu) == 0xee1d0f50u && rt != 15) { p->fn = h_mrc_tpidrurw; p->rd = (uint8_t)rt; }
        if ((insn & 0xffff0fffu) == 0xee1d0f70u && rt != 15) { p->fn = h_mrc_tpidruro; p->rd = (uint8_t)rt; }
        return;
    }
    if ((coproc & 0xe) != 0xa || BIT(insn, 28)) return;
    unsigned dbl = BIT(insn, 8), D = BIT(insn, 22), N = BIT(insn, 7), M = BIT(insn, 5);
    unsigned vd = BITS(insn, 15, 12), vn = BITS(insn, 19, 16), vm = insn & 15;
    if ((insn & 0xffe00000u) == 0xec400000u) {          /* VMOV two core registers <-> D / two S */
        unsigned rt2 = vn;
        if ((insn & 0xd0) != 0x10 || rt == 15 || rt2 == 15) return;
        if (dbl) set3(p, BIT(insn, 20) ? h_vmov_rrd : h_vmov_drr, rt, 0, DNUM(vm, M));
        else {
            if (SNUM(vm, M) == 31) return;
            set3(p, BIT(insn, 20) ? h_vmov_rss : h_vmov_ssr, rt, 0, SNUM(vm, M));
        }
        p->ra = (uint8_t)rt2;
        return;
    }
    if ((insn & 0xfe000000u) == 0xec000000u) {          /* VLDR / VSTR / VLDM / VSTM */
        unsigned pp = BIT(insn, 24), u = BIT(insn, 23), w = BIT(insn, 21), l = BIT(insn, 20), rn = vn;
        uint32_t imm8 = insn & 0xff, off = u ? imm8 * 4 : 0u - imm8 * 4;
        unsigned reg = dbl ? DNUM(vd, D) : SNUM(vd, D);
        if (pp && !w) {
            if (rn == 15) {
                if (l) seti(p, dbl ? h_vldr_d_a : h_vldr_s_a, reg, 0, (pcv & ~3u) + off);
                return;
            }
            seti(p, l ? (dbl ? h_vldr_d : h_vldr_s) : (dbl ? h_vstr_d : h_vstr_s), reg, rn, off);
            return;
        }
        if (rn == 15 || !imm8 || !((!pp && u) || (pp && !u && w))) return;
        if (dbl ? ((imm8 & 1) || reg + imm8 / 2 > 32) : reg + imm8 > 32) return;
        set3(p, l ? h_vldm : h_vstm, dbl ? 2 * reg : reg, rn, 0);
        p->ra = (uint8_t)imm8;
        p->x = (uint8_t)(w | (pp << 1));
        return;
    }
    if ((insn & 0xff000000u) != 0xee000000u) return;
    if (!BIT(insn, 4)) {                                /* data processing */
        unsigned opc1 = (BIT(insn, 23) << 2) | BITS(insn, 21, 20), op = BIT(insn, 6), opc3 = BITS(insn, 7, 6);
        unsigned d = dbl ? DNUM(vd, D) : SNUM(vd, D), n = dbl ? DNUM(vn, N) : SNUM(vn, N), m = dbl ? DNUM(vm, M) : SNUM(vm, M);
        static const hfn ar[7][2][2] = {
            { { h_vmla_s, h_vmla_d }, { h_vmls_s, h_vmls_d } }, { { h_vnmls_s, h_vnmls_d }, { h_vnmla_s, h_vnmla_d } },
            { { h_vmul_s, h_vmul_d }, { h_vnmul_s, h_vnmul_d } }, { { h_vadd_s, h_vadd_d }, { h_vsub_s, h_vsub_d } },
            { { h_vdiv_s, h_vdiv_d }, { 0, 0 } }, { { h_vfnms_s, h_vfnms_d }, { h_vfnma_s, h_vfnma_d } },
            { { h_vfma_s, h_vfma_d }, { h_vfms_s, h_vfms_d } } };
        if (opc1 < 7) { if (ar[opc1][op][dbl]) set3(p, ar[opc1][op][dbl], d, n, m); return; }
        if (opc1 != 7) return;
        if (!op) {                                      /* VMOV immediate (VFPExpandImm) */
            unsigned imm8 = (vn << 4) | vm, sign = BIT(imm8, 7), b6 = BIT(imm8, 6);
            if (dbl) {
                uint32_t e = ((uint32_t)!b6 << 10) | (b6 ? 0x3fcu : 0) | BITS(imm8, 5, 4);
                seti(p, h_vmovi_d, d, 0, (sign << 31) | (e << 20) | ((imm8 & 15) << 16));
            } else {
                uint32_t e = ((uint32_t)!b6 << 7) | (b6 ? 0x7cu : 0) | BITS(imm8, 5, 4);
                seti(p, h_vmovi_s, d, 0, (sign << 31) | (e << 23) | ((imm8 & 15) << 19));
            }
            return;
        }
        switch (vn) {                                   /* opc2 */
        case 0: set3(p, opc3 == 1 ? (dbl ? h_vmovr_d : h_vmovr_s) : (dbl ? h_vabs_d : h_vabs_s), d, 0, m); return;
        case 1: set3(p, opc3 == 1 ? (dbl ? h_vneg_d : h_vneg_s) : (dbl ? h_vsqrt_d : h_vsqrt_s), d, 0, m); return;
        case 4: case 5:
            set3(p, h_vcmp, d, 0, m);
            p->x = (uint8_t)(BIT(insn, 7) | ((vn == 5) << 1) | (dbl << 2));
            return;
        case 7:
            if (opc3 == 3) { if (dbl) set3(p, h_vcvt_sd, SNUM(vd, D), 0, m); else set3(p, h_vcvt_ds, DNUM(vd, D), 0, m); }
            return;
        case 8:
            set3(p, h_vcvt_if, d, 0, SNUM(vm, M));
            p->x = (uint8_t)(BIT(insn, 7) | (dbl << 1));
            return;
        case 12: case 13:
            set3(p, h_vcvt_fi, SNUM(vd, D), 0, m);
            p->x = (uint8_t)((vn == 13) | (dbl << 1) | (BIT(insn, 7) << 2));
            return;
        }
        return;
    }
    unsigned l = BIT(insn, 20), a = BITS(insn, 23, 21);
    if (rt == 15 && !(l && a == 7 && vn == 1 && !dbl)) return;
    if (!dbl) {
        if (a == 0) { set3(p, l ? h_vmov_rs : h_vmov_sr, rt, 0, SNUM(vn, N)); return; }
        if (a == 7 && l && vn == 1) { p->fn = rt == 15 ? h_vmrs_apsr : h_vmrs; p->rd = (uint8_t)rt; }
        return;
    }
    /* VMOV.32 core <-> scalar: opc = 0 or 4 (bit 21 = the lane), not VDUP (bit 23 when storing, U when loading) */
    if (BIT(insn, 23) || BIT(insn, 22) || BITS(insn, 6, 5)) return;
    set3(p, l ? h_vmov_rsc : h_vmov_scr, rt, 0, 2 * DNUM(vn, N) + BIT(insn, 21));
}

/* 16-bit Thumb outside IT blocks (thumb16.c with in_it = 0). *term: the block ends after it. */
static void cls_t16(prec *p, uint32_t hw, int *term)
{
    unsigned op = hw >> 10;
    uint32_t pcv = p->pc + 4;
    p->fn = h_gen16; p->imm = hw;

    if ((hw >> 12) == 0xc) {                            /* LDM / STM rn!, {list}: LDM writes back unless rn is listed */
        unsigned rn = (hw >> 8) & 7, l = BIT(hw, 11);
        uint32_t list = hw & 0xff;
        if (list && (l || !(list & (1u << rn)))) {
            seti(p, l ? h_ldm : h_stm, 0, rn, list);
            p->ra = (uint8_t)__builtin_popcount(list);
            p->x = 1;
            p->k64 = hw;
        }
        return;
    }
    if ((op & 0x30) == 0x00) {
        unsigned rd = hw & 7, rn = (hw >> 3) & 7, imm5 = (hw >> 6) & 31;
        switch ((hw >> 11) & 7) {
        case 0:
            if (!imm5) set3(p, h_movs_rs, rd, 0, rn);
            else { set3(p, h_lsls_i, rd, 0, rn); p->ra = (uint8_t)imm5; }
            return;
        case 1: set3(p, h_lsrs_i, rd, 0, rn); p->ra = (uint8_t)(imm5 ? imm5 : 32); return;
        case 2: set3(p, h_asrs_i, rd, 0, rn); p->ra = (uint8_t)(imm5 ? imm5 : 32); return;
        case 3: {
            unsigned rm = (hw >> 6) & 7;
            if (BIT(hw, 10)) seti(p, BIT(hw, 9) ? h_subs_ri : h_adds_ri, rd, rn, rm);
            else { set3(p, BIT(hw, 9) ? h_subs_rs : h_adds_rs, rd, rn, rm); p->x = 0; p->ra = 0; }
            return;
        }
        case 4: seti(p, h_movs_i, (hw >> 8) & 7, 0, hw & 0xff); p->x = 0; return;
        case 5: seti(p, h_cmp_ri, 0, (hw >> 8) & 7, hw & 0xff); return;
        case 6: seti(p, h_adds_ri, (hw >> 8) & 7, (hw >> 8) & 7, hw & 0xff); return;
        case 7: seti(p, h_subs_ri, (hw >> 8) & 7, (hw >> 8) & 7, hw & 0xff); return;
        }
    }
    if (op == 0x10) {
        unsigned rdn = hw & 7, rm = (hw >> 3) & 7;
        p->x = 0; p->ra = 0;
        switch ((hw >> 6) & 15) {
        case 0x0: set3(p, h_ands_rs, rdn, rdn, rm); return;
        case 0x1: set3(p, h_eors_rs, rdn, rdn, rm); return;
        case 0x8: set3(p, h_tst_rs, 0, rdn, rm); return;
        case 0x9: seti(p, h_rsbs_ri, rdn, rm, 0); return;
        case 0xa: set3(p, h_cmp_rs, 0, rdn, rm); return;
        case 0xb: set3(p, h_cmn_rs, 0, rdn, rm); return;
        case 0xc: set3(p, h_orrs_rs, rdn, rdn, rm); return;
        case 0xd: set3(p, h_muls, rdn, rdn, rm); return;
        case 0xe: set3(p, h_bics_rs, rdn, rdn, rm); return;
        case 0xf: set3(p, h_mvns_rs, rdn, 0, rm); return;
        }
        return;                                         /* register shifts, ADC, SBC, ROR */
    }
    if (op == 0x11) {
        unsigned rdn = (hw & 7) | (BIT(hw, 7) << 3), rm = (hw >> 3) & 15;
        p->x = 0; p->ra = 0;
        switch ((hw >> 8) & 3) {
        case 0: if (rdn != 15 && rm != 15) set3(p, h_add_rs, rdn, rdn, rm); return;
        case 1: if (rdn != 15 && rm != 15) set3(p, h_cmp_rs, 0, rdn, rm); return;
        case 2: if (rdn != 15 && rm != 15) set3(p, h_mov_rs, rdn, 0, rm); return;
        default:
            *term = 1;
            if (rm != 15) set3(p, BIT(hw, 7) ? h_blx : h_bx, 0, 0, rm);
            return;
        }
    }
    if ((op & 0x3e) == 0x12) { seti(p, h_ldr_a, (hw >> 8) & 7, 0, (pcv & ~3u) + ((hw & 0xff) << 2)); return; }
    if ((op & 0x3c) == 0x14) {
        static const hfn f[8] = { h_str_rr, h_strh_rr, h_strb_rr, h_ldrsb_rr, h_ldr_rr, h_ldrh_rr, h_ldrb_rr, h_ldrsh_rr };
        set3(p, f[(hw >> 9) & 7], hw & 7, (hw >> 3) & 7, (hw >> 6) & 7);
        p->x = 0;
        return;
    }
    if ((op & 0x38) == 0x18 || (op & 0x38) == 0x20) {
        unsigned rt = hw & 7, rn = (hw >> 3) & 7, imm5 = (hw >> 6) & 31;
        switch ((hw >> 11) & 0x1f) {
        case 0x0c: seti(p, h_str_ri, rt, rn, imm5 * 4); return;
        case 0x0d: seti(p, h_ldr_ri, rt, rn, imm5 * 4); return;
        case 0x0e: seti(p, h_strb_ri, rt, rn, imm5); return;
        case 0x0f: seti(p, h_ldrb_ri, rt, rn, imm5); return;
        case 0x10: seti(p, h_strh_ri, rt, rn, imm5 * 2); return;
        case 0x11: seti(p, h_ldrh_ri, rt, rn, imm5 * 2); return;
        case 0x12: seti(p, h_str_ri, (hw >> 8) & 7, 13, (hw & 0xff) * 4); return;
        case 0x13: seti(p, h_ldr_ri, (hw >> 8) & 7, 13, (hw & 0xff) * 4); return;
        }
    }
    if ((op & 0x3e) == 0x28) { seti(p, h_mov_i, (hw >> 8) & 7, 0, (pcv & ~3u) + ((hw & 0xff) << 2)); return; }
    if ((op & 0x3e) == 0x2a) { seti(p, h_add_ri, (hw >> 8) & 7, 13, (hw & 0xff) << 2); return; }
    if ((op & 0x3c) == 0x2c) {
        unsigned sub = (hw >> 5) & 0x7f;
        if ((sub & 0x7c) == 0x00) { seti(p, h_add_ri, 13, 13, (hw & 0x7f) << 2); return; }
        if ((sub & 0x7c) == 0x04) { seti(p, h_add_ri, 13, 13, 0u - ((hw & 0x7f) << 2)); return; }
        if ((hw & 0x0500) == 0x0100) {
            uint32_t off = (BIT(hw, 9) << 6) | (((hw >> 3) & 31) << 1);
            seti(p, BIT(hw, 11) ? h_cbnz : h_cbz, 0, hw & 7, pcv + off);
            *term = 1;
            return;
        }
        if ((sub & 0x78) == 0x10) {
            static const hfn f[4] = { h_sxth, h_sxtb, h_uxth, h_uxtb };
            set3(p, f[(hw >> 6) & 3], hw & 7, 0, (hw >> 3) & 7);
            p->x = 0;
            return;
        }
        if ((sub & 0x70) == 0x20) {
            uint32_t list = (hw & 0xff) | (BIT(hw, 8) << 14);
            if (list) { p->fn = h_push; p->imm = list; p->ra = (uint8_t)__builtin_popcount(list); }
            return;
        }
        if ((sub & 0x70) == 0x60) {
            uint32_t list = (hw & 0xff) | (BIT(hw, 8) << 15);
            if (list) { p->fn = (list & 0x8000) ? h_pop_pc : h_pop; p->imm = list; }
            if (list & 0x8000) *term = 1;
            return;
        }
        if ((sub & 0x78) == 0x50) {
            if (((hw >> 6) & 3) == 0) set3(p, h_rev, hw & 7, 0, (hw >> 3) & 7);
            return;
        }
        if ((sub & 0x78) == 0x70) { *term = 1; return; }    /* BKPT */
        if ((sub & 0x78) == 0x78) {
            if (hw & 0xf) { p->fn = h_it; p->imm = hw & 0xff; }
            else p->fn = h_nop;
            return;
        }
        return;
    }
    if ((op & 0x3c) == 0x34) {
        unsigned cond = (hw >> 8) & 15;
        *term = 1;
        if (cond < 14) { seti(p, h_bcc, 0, 0, pcv + ((uint32_t)sext(hw & 0xff, 8) << 1)); p->x = (uint8_t)cond; }
        return;                                         /* UDF, SVC */
    }
    if ((op & 0x3e) == 0x38) { seti(p, h_b, 0, 0, pcv + ((uint32_t)sext(hw & 0x7ff, 11) << 1)); *term = 1; return; }
}

/* ThumbExpandImm_C: the value, and the carry mode for f_nzk */
static uint32_t t32_imm(uint32_t insn, unsigned *mode)
{
    uint32_t imm12 = (BIT(insn, 26) << 11) | (BITS(insn, 14, 12) << 8) | (insn & 0xff), b = imm12 & 0xff, v;
    if ((imm12 >> 10) == 0) {
        *mode = 0;
        switch ((imm12 >> 8) & 3) {
        case 0: return b;
        case 1: return b | (b << 16);
        case 2: return (b << 8) | (b << 24);
        default: return b | (b << 8) | (b << 16) | (b << 24);
        }
    }
    v = ror32(0x80 | (imm12 & 0x7f), imm12 >> 7);
    *mode = (v >> 31) ? 2 : 1;
    return v;
}

static void cls_t32(prec *p, uint32_t insn, int *term)
{
    unsigned op1 = BITS(insn, 28, 27), op2 = BITS(insn, 26, 20);
    uint32_t pcv = p->pc + 4;
    p->fn = h_gen32; p->imm = insn;
    if ((insn & 0xfffffff0u) == 0xf3bf8f50u) { p->fn = h_dmb; return; }

    if (op1 == 1) {
        if ((op2 & 0x64) == 0x00) {                     /* LDM / STM: PUSH.W / POP.W */
            unsigned op = BITS(insn, 24, 23), w = BIT(insn, 21), l = BIT(insn, 20), rn = BITS(insn, 19, 16);
            uint32_t list = insn & 0xffff;
            if (rn == 13 && w && list && !(list & (1u << 13))) {
                if (!l && op == 2 && !(list & 0x8000)) { p->fn = h_push; p->imm = list; p->ra = (uint8_t)__builtin_popcount(list); }
                if (l && op == 1) {
                    p->fn = (list & 0x8000) ? h_pop_pc : h_pop; p->imm = list;
                    if (list & 0x8000) *term = 1;
                }
                if (p->fn != h_gen32) return;
            }
            if ((op == 1 || op == 2) && rn != 15 && list && !(list & 0x8000)) {
                seti(p, l ? h_ldm : h_stm, 0, rn, list);
                p->ra = (uint8_t)__builtin_popcount(list);
                p->x = (uint8_t)(w | ((op == 2) << 1));
                p->k64 = insn;
            }
            return;
        }
        if ((op2 & 0x64) == 0x04) {                     /* LDRD / STRD, exclusives, TBB / TBH */
            unsigned p_ = BIT(insn, 24), u = BIT(insn, 23), w = BIT(insn, 21), l = BIT(insn, 20);
            unsigned rn = BITS(insn, 19, 16), rt = BITS(insn, 15, 12), rt2 = BITS(insn, 11, 8);
            if (p_ && !w) {
                if (rn == 15 || rt == 15 || rt2 == 15) return;
                uint32_t imm = (insn & 0xff) << 2;
                seti(p, l ? h_ldrd_ri : h_strd_ri, rt, rn, u ? imm : 0u - imm);
                p->ra = (uint8_t)rt2;
                return;
            }
            if (!p_ && !w && u && l && BITS(insn, 7, 4) <= 1) *term = 1;   /* TBB / TBH */
            return;
        }
        if ((op2 & 0x60) == 0x20) {                     /* data processing (shifted register) */
            unsigned dop = BITS(insn, 24, 21), s = BIT(insn, 20);
            unsigned rn = BITS(insn, 19, 16), rd = BITS(insn, 11, 8), rm = insn & 15;
            unsigned imm5 = (BITS(insn, 14, 12) << 2) | BITS(insn, 7, 6), t = BITS(insn, 5, 4);
            if (dop == 6 || rm == 15 || t == 3 || (t && !imm5)) return;
            int lsl0 = t == 0 && imm5 == 0;
            hfn f = 0;
            switch (dop) {
            case 0x0:
                if (rn == 15) break;
                if (s) { if (lsl0) f = rd == 15 ? h_tst_rs : h_ands_rs; }
                else if (rd != 15) f = h_and_rs;
                break;
            case 0x1:
                if (rn == 15 || rd == 15) break;
                f = s ? (lsl0 ? h_bics_rs : 0) : h_bic_rs;
                break;
            case 0x2:
                if (rd == 15) break;
                if (rn == 15) f = s ? (lsl0 ? h_movs_rs : 0) : h_mov_rs;
                else f = s ? (lsl0 ? h_orrs_rs : 0) : h_orr_rs;
                break;
            case 0x3:
                if (rd == 15) break;
                if (rn == 15) f = s ? (lsl0 ? h_mvns_rs : 0) : h_mvn_rs;
                else if (!s) f = h_orn_rs;
                break;
            case 0x4:
                if (rn == 15) break;
                if (s) { if (lsl0) f = rd == 15 ? h_teq_rs : h_eors_rs; }
                else if (rd != 15) f = h_eor_rs;
                break;
            case 0x8:
                if (rn == 15) break;
                if (s) f = rd == 15 ? h_cmn_rs : h_adds_rs;
                else if (rd != 15) f = h_add_rs;
                break;
            case 0xd:
                if (rn == 15) break;
                if (s) f = rd == 15 ? h_cmp_rs : h_subs_rs;
                else if (rd != 15) f = h_sub_rs;
                break;
            case 0xe:
                if (rn != 15 && rd != 15 && !s) f = h_rsb_rs;
                break;
            }
            if (f) { set3(p, f, rd, rn, rm); p->x = (uint8_t)t; p->ra = (uint8_t)imm5; }
            return;
        }
        cls_cp(p, insn);                                /* coprocessor / SIMD */
        return;
    }

    if (op1 == 2) {
        if (BIT(insn, 15) == 0) {
            unsigned rn = BITS(insn, 19, 16), rd = BITS(insn, 11, 8);
            if ((op2 & 0x20) == 0) {                    /* data processing (modified immediate) */
                unsigned dop = BITS(insn, 24, 21), s = BIT(insn, 20), mode;
                uint32_t v = t32_imm(insn, &mode);
                hfn f = 0;
                switch (dop) {
                case 0x0:
                    if (rn == 15) break;
                    if (s) f = rd == 15 ? h_tst_ri : h_ands_ri;
                    else if (rd != 15) f = h_and_ri;
                    break;
                case 0x1:
                    if (rn == 15 || rd == 15) break;
                    v = ~v; f = s ? h_ands_ri : h_and_ri;
                    break;
                case 0x2:
                case 0x3:
                    if (rd == 15) break;
                    if (dop == 3) v = ~v;
                    if (rn == 15) f = s ? h_movs_i : h_mov_i;
                    else f = s ? h_orrs_ri : h_orr_ri;
                    break;
                case 0x4:
                    if (rn == 15) break;
                    if (s) f = rd == 15 ? h_teq_ri : h_eors_ri;
                    else if (rd != 15) f = h_eor_ri;
                    break;
                case 0x8:
                    if (rn == 15) break;
                    if (s) f = rd == 15 ? h_cmn_ri : h_adds_ri;
                    else if (rd != 15) f = h_add_ri;
                    break;
                case 0xd:
                    if (rn == 15) break;
                    if (s) f = rd == 15 ? h_cmp_ri : h_subs_ri;
                    else if (rd != 15) { f = h_add_ri; v = 0u - v; }
                    break;
                case 0xe:
                    if (rn == 15 || rd == 15) break;
                    f = s ? h_rsbs_ri : h_rsb_ri;
                    break;
                }
                if (f) { seti(p, f, rd, rn, v); p->x = (uint8_t)mode; }
                return;
            }
            /* plain binary immediate */
            uint32_t imm12 = (BIT(insn, 26) << 11) | (BITS(insn, 14, 12) << 8) | (insn & 0xff);
            uint32_t imm16 = (BITS(insn, 19, 16) << 12) | imm12;
            unsigned imm5 = (BITS(insn, 14, 12) << 2) | BITS(insn, 7, 6), wm1 = insn & 0x1f;
            if (rd == 15) return;
            switch (BITS(insn, 24, 20)) {
            case 0x00:
                if (rn == 15) seti(p, h_mov_i, rd, 0, (pcv & ~3u) + imm12);
                else seti(p, h_add_ri, rd, rn, imm12);
                return;
            case 0x0a:
                if (rn == 15) seti(p, h_mov_i, rd, 0, (pcv & ~3u) - imm12);
                else seti(p, h_add_ri, rd, rn, 0u - imm12);
                return;
            case 0x04: seti(p, h_mov_i, rd, 0, imm16); return;
            case 0x0c: seti(p, h_movt, rd, 0, imm16 << 16); return;
            case 0x1c:
                if (rn == 15) return;
                seti(p, h_ubfx, rd, rn, wm1 + 1 >= 32 ? 0xffffffffu : (1u << (wm1 + 1)) - 1);
                p->x = (uint8_t)imm5;
                return;
            case 0x14:
                if (rn == 15) return;
                seti(p, h_sbfx, rd, rn, 0);
                p->x = (uint8_t)imm5; p->ra = (uint8_t)(31 - wm1);
                return;
            }
            return;
        }
        /* branches and miscellaneous control */
        unsigned b1 = BITS(insn, 14, 12), s = BIT(insn, 26);
        if ((b1 & 5) == 0) {
            if ((op2 & 0x38) != 0x38) {                 /* B<c>.W */
                uint32_t off = (s << 20) | (BIT(insn, 11) << 19) | (BIT(insn, 13) << 18) |
                               (BITS(insn, 21, 16) << 12) | ((insn & 0x7ff) << 1);
                seti(p, h_bcc, 0, 0, pcv + (uint32_t)sext(off, 21));
                p->x = (uint8_t)BITS(insn, 25, 22);
                *term = 1;
            }
            return;
        }
        unsigned j1 = BIT(insn, 13), j2 = BIT(insn, 11), i1 = !(j1 ^ s), i2 = !(j2 ^ s);
        uint32_t off = (s << 24) | (i1 << 23) | (i2 << 22) | (BITS(insn, 25, 16) << 12) | ((insn & 0x7ff) << 1);
        uint32_t target = pcv + (uint32_t)sext(off, 25);
        *term = 1;
        if ((b1 & 5) == 1) seti(p, h_b, 0, 0, target);
        else if ((b1 & 5) == 5) seti(p, h_bl, 0, 0, target);
        return;                                         /* BLX imm */
    }

    /* op1 == 3 */
    if ((op2 & 0x71) == 0x00 || (op2 & 0x67) == 0x01 || (op2 & 0x67) == 0x03 || (op2 & 0x67) == 0x05) {
        unsigned sgn = BIT(insn, 24), size = BITS(insn, 22, 21), l = BIT(insn, 20);
        unsigned rn = BITS(insn, 19, 16), rt = BITS(insn, 15, 12), k = l ? (sgn ? 2 + size : size) : 5 + size;
        /* k: 0 ldrb 1 ldrh 2 ldrsb 3 ldrsh 4 ldr(unused: 2 = word) 5 strb 6 strh 7 str */
        static const hfn ri[8] = { h_ldrb_ri, h_ldrh_ri, h_ldrsb_ri, h_ldrsh_ri, h_ldr_ri, h_strb_ri, h_strh_ri, h_str_ri };
        static const hfn rr[8] = { h_ldrb_rr, h_ldrh_rr, h_ldrsb_rr, h_ldrsh_rr, h_ldr_rr, h_strb_rr, h_strh_rr, h_str_rr };
        static const hfn pre[8] = { h_ldrb_pre, h_ldrh_pre, h_ldrsb_pre, h_ldrsh_pre, h_ldr_pre, h_strb_pre, h_strh_pre, h_str_pre };
        static const hfn post[8] = { h_ldrb_post, h_ldrh_post, h_ldrsb_post, h_ldrsh_post, h_ldr_post, h_strb_post, h_strh_post, h_str_post };
        if (rt == 15 && l && size < 2 && (rn == 15 || BIT(insn, 23) || BIT(insn, 11) || BITS(insn, 11, 6) == 0)) {
            p->fn = h_nop;                              /* PLD / PLI */
            return;
        }
        if (size == 3 || (!l && sgn) || rt == 15) return;
        if (l && !sgn && size == 2) k = 4;
        if (l && sgn && size == 2) return;              /* no LDRSW */
        if (rn == 15) {
            if (l && k == 4) {
                uint32_t imm = insn & 0xfff;
                seti(p, h_ldr_a, rt, 0, BIT(insn, 23) ? (pcv & ~3u) + imm : (pcv & ~3u) - imm);
            }
            return;
        }
        if (BIT(insn, 23)) { seti(p, ri[k], rt, rn, insn & 0xfff); return; }
        if (BIT(insn, 11)) {
            unsigned pp = BIT(insn, 10), u = BIT(insn, 9), w = BIT(insn, 8);
            uint32_t imm = u ? (insn & 0xff) : 0u - (insn & 0xff);
            if (pp && !w) seti(p, ri[k], rt, rn, imm);
            else if (pp) seti(p, pre[k], rt, rn, imm);
            else if (w) seti(p, post[k], rt, rn, imm);
            return;
        }
        if (BITS(insn, 11, 6) == 0 && (insn & 15) != 15) {
            set3(p, rr[k], rt, rn, insn & 15);
            p->x = (uint8_t)BITS(insn, 5, 4);
        }
        return;
    }
    if ((op2 & 0x71) == 0x10) { cls_cp(p, insn); return; }   /* SIMD element / structure load / store */
    if ((op2 & 0x70) == 0x20) {                         /* data processing (register) */
        unsigned o1 = BITS(insn, 23, 20), o2 = BITS(insn, 7, 4);
        unsigned rn = BITS(insn, 19, 16), rd = BITS(insn, 11, 8), rm = insn & 15;
        if ((insn & 0xf000) != 0xf000 || rd == 15 || rm == 15) return;
        if ((o1 & 8) == 0 && o2 == 0) {
            static const hfn f[3] = { h_lslv, h_lsrv, h_asrv };
            unsigned t = (o1 >> 1) & 3;
            if (!(o1 & 1) && t < 3 && rn != 15) set3(p, f[t], rd, rn, rm);
            return;
        }
        if ((o1 & 8) == 0 && (o2 & 8)) {
            hfn f = 0;
            switch (o1) {
            case 0: f = rn == 15 ? h_sxth : h_sxtah; break;
            case 1: f = rn == 15 ? h_uxth : h_uxtah; break;
            case 4: f = rn == 15 ? h_sxtb : h_sxtab; break;
            case 5: f = rn == 15 ? h_uxtb : h_uxtab; break;
            }
            if (f) { set3(p, f, rd, rn, rm); p->x = (uint8_t)(BITS(insn, 5, 4) * 8); }
            return;
        }
        if ((o1 & 0xc) == 8 && (o2 & 0xc) == 8) {
            unsigned sub = ((o1 & 3) << 2) | (o2 & 3);
            if (sub == 0x4) set3(p, h_rev, rd, 0, rm);
            if (sub == 0xc) set3(p, h_clz, rd, 0, rm);
        }
        return;
    }
    if ((op2 & 0x78) == 0x30) {                         /* multiply, multiply accumulate */
        unsigned rn = BITS(insn, 19, 16), ra = BITS(insn, 15, 12), rd = BITS(insn, 11, 8), rm = insn & 15;
        if (BITS(insn, 22, 20) != 0 || rn == 15 || rd == 15 || rm == 15) return;
        if (BITS(insn, 5, 4) == 0) { set3(p, ra == 15 ? h_mul : h_mla, rd, rn, rm); p->ra = (uint8_t)ra; }
        else if (BITS(insn, 5, 4) == 1 && ra != 15) { set3(p, h_mls, rd, rn, rm); p->ra = (uint8_t)ra; }
        return;
    }
    if ((op2 & 0x78) == 0x38) {                         /* long multiply, divide */
        unsigned o1 = BITS(insn, 22, 20), o2 = BITS(insn, 7, 4);
        unsigned rn = BITS(insn, 19, 16), rlo = BITS(insn, 15, 12), rhi = BITS(insn, 11, 8), rm = insn & 15;
        if (rn == 15 || rm == 15 || rhi == 15) return;
        if (o1 == 1 && o2 == 0xf) { set3(p, h_sdiv, rhi, rn, rm); return; }
        if (o1 == 3 && o2 == 0xf) { set3(p, h_udiv, rhi, rn, rm); return; }
        if (o2 != 0 || rlo == 15) return;
        hfn f = o1 == 0 ? h_smull : o1 == 2 ? h_umull : o1 == 4 ? h_smlal : o1 == 6 ? h_umlal : 0;
        if (f) { set3(p, f, rlo, rn, rm); p->ra = (uint8_t)rhi; }
        return;
    }
    if (op2 & 0x40) cls_cp(p, insn);                    /* Advanced SIMD data processing, coprocessor */
}

/* A32: all generic; the block ends at what is (or is likely to be) a branch or an event */
static void cls_a32(prec *p, uint32_t insn, int *term)
{
    p->fn = h_gena32; p->imm = insn;
    if ((insn & 0x0e000000u) == 0x0a000000u ||                          /* B, BL, BLX imm */
        (insn & 0x0f000000u) == 0x0f000000u ||                          /* SVC */
        (insn & 0x0ff000f0u) == 0x07f000f0u || (insn & 0x0ff000f0u) == 0x01200070u ||  /* UDF, BKPT */
        (insn & 0x0ffffff0u) == 0x012fff10u || (insn & 0x0ffffff0u) == 0x012fff30u ||  /* BX, BLX */
        ((insn & 0x0e108000u) == 0x08108000u) ||                        /* LDM with PC */
        (BITS(insn, 15, 12) == 15 && (insn & 0x0c000000u) != 0x0c000000u)) /* Rd = PC */
        *term = 1;
}

/* ======================= the cache ======================= */
static void mark_page(uint32_t page)
{
    uint64_t bit = 1ull << (page & 63);
    if (!(__atomic_load_n(&cmap[page >> 6], __ATOMIC_RELAXED) & bit))
        __atomic_fetch_or(&cmap[page >> 6], bit, __ATOMIC_SEQ_CST);
}

/* a record that sets ITSTATE (no instruction) */
static void set_it_rec(prec *p, uint32_t pc, unsigned it)
{
    __builtin_memset(p, 0, sizeof *p);
    p->fn = h_it; p->pc = pc; p->imm = it;
}

/* Inside an IT block the 16-bit forms that set flags outside one do not: the plain counterparts (0: none here) */
static hfn unflag16(prec *p)
{
    hfn f = p->fn;
    if (f == h_movs_rs) return h_mov_rs;
    if (f == h_lsls_i) { p->x = 0; return h_mov_rs; }
    if (f == h_lsrs_i) { if (p->ra >= 32) return 0; p->x = 1; return h_mov_rs; }
    if (f == h_asrs_i) { if (p->ra >= 32) return 0; p->x = 2; return h_mov_rs; }
    if (f == h_adds_ri) return h_add_ri;
    if (f == h_subs_ri) { p->imm = 0u - p->imm; return h_add_ri; }
    if (f == h_adds_rs) return h_add_rs;
    if (f == h_subs_rs) return h_sub_rs;
    if (f == h_movs_i) return h_mov_i;
    if (f == h_ands_rs) return h_and_rs;
    if (f == h_eors_rs) return h_eor_rs;
    if (f == h_orrs_rs) return h_orr_rs;
    if (f == h_bics_rs) return h_bic_rs;
    if (f == h_mvns_rs) return h_mvn_rs;
    if (f == h_rsbs_ri) return h_rsb_ri;
    if (f == h_muls) return h_mul;
    return f;
}

/* An instruction inside an IT block at *p (pc, len, it set; myit = its ITSTATE, last: the IT block's last one).
 * With a fast handler: an h_itc record at p, the instruction's at p + 1, returns 1. Otherwise h_genit at p, 0.
 * Branches are fast only as the IT block's last instruction and when they cannot fault (*term set then). */
static int it_fast(prec *p, uint32_t insn, unsigned myit, int last, int *term)
{
    prec q = *p;
    int tq = 0;
    if (q.len == 4) cls_t32(&q, insn, &tq);
    else { cls_t16(&q, insn, &tq); q.fn = unflag16(&q); }
    int br = q.fn == h_bx || q.fn == h_blx || q.fn == h_b || q.fn == h_bl;
    q.it = (uint8_t)myit;
    if (!q.fn || q.fn == h_gen16 || q.fn == h_gen32 || q.fn == h_it || q.fn == h_bcc || (tq && !(br && last))) {
        p->fn = h_genit; p->imm = insn;
        return 0;
    }
    __builtin_memset(p, 0, sizeof *p);
    p->fn = h_itc; p->pc = q.pc; p->it = (uint8_t)myit; p->x = (uint8_t)(myit >> 4);
    p->imm = br ? 0 : myit;
    p[1] = q;
    if (br) *term = 1;
    return 1;
}

/* Decode from pc into b (room for MAXR + 1 records). 0 if the first instruction is a 32-bit one across the page end
 * (arm32_step runs those). A fetch fault can only come from the first instruction: the rest is in the same page. */
static unsigned decode(blk *b, uint32_t pc, int thumb, unsigned it, unsigned maxn)
{
    uint32_t a = pc;
    unsigned n = 0;
    b->key = pc | (thumb ? 1u : 0u);
    b->it0 = (uint8_t)it;
    b->page = pc >> 12;
    mark_page(b->page);         /* before the generation and the code are read: see arm32_invalidate */
    b->gen = __atomic_load_n(&pgen[b->page], __ATOMIC_SEQ_CST);
    unsigned nr = 0, pend = 0;  /* pend: the last record was a fast IT-conditional one, ITSTATE not advanced yet */
    while (n < maxn) {
        uint32_t insn;
        int term = 0;
        unsigned len = 4;
        if (thumb) {
            uint32_t hw = rd16(a);
            len = (hw >> 11) >= 0x1d ? 4 : 2;
            if (len == 4 && (a & 0xfff) == 0xffe) break;
            insn = len == 4 ? (hw << 16) | rd16(a + 2) : hw;
            if (pend && !it) { set_it_rec(&b->r[nr++], a, 0); pend = 0; }
            prec *p = &b->r[nr];
            __builtin_memset(p, 0, sizeof *p);
            p->pc = a;
            p->len = (uint8_t)len;
            p->it = (uint8_t)it;
            if (it) {
                unsigned myit = it;
                it = it_advance(it);
                pend = 0;
                if (it_fast(p, insn, myit, !it, &term)) { nr++; pend = !term; }
            } else if (p->len == 4) {
                cls_t32(p, insn, &term);
            } else {
                cls_t16(p, insn, &term);
                if (p->fn == h_it) it = p->imm;
            }
        } else {
            prec *p = &b->r[nr];
            __builtin_memset(p, 0, sizeof *p);
            p->pc = a;
            insn = rd32(a);
            p->len = 4;
            cls_a32(p, insn, &term);
        }
        a += len;
        n++;
        nr++;
        if (term || (a & 0xfff) == 0) break;
    }
    if (pend) set_it_rec(&b->r[nr++], a, it);
    for (unsigned i = nr, left = 0; i-- > 0; ) {
        b->r[i].left = (uint8_t)left;
        if (b->r[i].len) left++;
    }
    if (nr >= 2 && b->r[nr - 1].fn == h_bcc && b->r[nr - 2].len && !b->r[nr - 2].it) {
        prec *f = &b->r[nr - 2];
        if (f->fn == h_cmp_ri) f->fn = h_cmp_ri_bcc;
        else if (f->fn == h_cmp_rs) f->fn = h_cmp_rs_bcc;
        else if (f->fn == h_cmn_ri) f->fn = h_cmn_ri_bcc;
        else if (f->fn == h_subs_ri) f->fn = h_subs_ri_bcc;
        else if (f->fn == h_adds_ri) f->fn = h_adds_ri_bcc;
    }
    prec *e = &b->r[nr];
    __builtin_memset(e, 0, sizeof *e);
    e->fn = h_end; e->pc = a; e->imm = a;
    b->n = (uint8_t)n;
    b->nr = (uint8_t)nr;
    return n;
}

static void cache_reset(struct arm32_cache *k)
{
    __builtin_memset(k->tab, 0, sizeof k->tab);
    k->cur = 0;
    k->used = 0;
    k->resets++;
    GST_ADD(resets, 1);
    jit_reset(k);           /* its code is reached only through the dropped blocks */
}

/* room for one more block of the largest size in the arena, starting over when the cap is reached */
static blk *arena_room(struct arm32_cache *k, arm32_cpu *cpu)
{
    const uint32_t need = (uint32_t)(sizeof(blk) + (MAXR + 1) * sizeof(prec));
    if (k->nchunk && k->used + need <= CHUNK) return (blk *)(k->chunk[k->cur] + k->used);
    if (k->nchunk && k->cur + 1 < k->nchunk) { k->cur++; k->used = 0; return (blk *)k->chunk[k->cur]; }
    if (k->nchunk < NCHUNKS) {
        uint8_t *m = arm32_host_alloc ? arm32_host_alloc(CHUNK) : 0;
        if (m) {
            uint64_t now = GST_ADD(bytes, CHUNK) + CHUNK, peak = __atomic_load_n(&gst.peak_bytes, __ATOMIC_RELAXED);
            while (now > peak && !__atomic_compare_exchange_n(&gst.peak_bytes, &peak, now, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) ;
            k->chunk[k->nchunk] = m;
            k->cur = k->nchunk++;
            k->used = 0;
            return (blk *)m;
        }
        if (!k->nchunk) return 0;
    }
    cache_reset(k);
    cpu->bl_patch = 0;          /* it pointed into a dropped block */
    return (blk *)k->chunk[0];
}

static blk *lookup(struct arm32_cache *k, uint32_t key, unsigned it)
{
    for (blk **pp = &k->tab[HASH(key)], *b; (b = *pp); ) {
        if (b->gen != __atomic_load_n(&pgen[b->page], __ATOMIC_RELAXED)) { *pp = b->hnext; continue; }   /* stale */
        if (b->key == key && b->it0 == it) return b;
        pp = &b->hnext;
    }
    return 0;
}

#if defined(__aarch64__)
#include "jit_a64.h"
#else
static void jit_reset(struct arm32_cache *k) { (void)k; }
static void jit_free(struct arm32_cache *k) { (void)k; }
static int jit_block(struct arm32_cache *k, blk *b) { (void)k; (void)b; return 0; }
H(h_hot) { (void)c; (void)r; (void)cpu; return 0; }
#endif

/* the dispatcher: find or decode the block at the context's PC and run it until it returns */
arm32_event arm32_run_blocks(arm32_cpu *cpu, uint64_t max_insns)
{
    static const volatile uint64_t never = 0;
    ARM32_CONTEXT *c = cpu->ctx;
    struct arm32_cache *k = cpu->cache;
    cpu->bl_intr = cpu->interrupt ? cpu->interrupt : &never;
    cpu->bl_stop = max_insns ? cpu->insn_count + max_insns : ~0ull;
    cpu->bl_tab = k->tab;
    cpu->bl_patch = 0;
    k->jit_on = arm32_jit_host && arm32_jit_hot && !k->jit_off;
    for (;;) {
        if (*cpu->bl_intr) return ARM32_EV_INTERRUPT;
        if (cpu->insn_count >= cpu->bl_stop) return ARM32_EV_LIMIT;
        int thumb = (c->Cpsr >> 5) & 1;
        uint32_t pc = c->R[15] & (thumb ? ~1u : ~3u), key = pc | (uint32_t)thumb;
        unsigned it = thumb ? it_state(c->Cpsr) : 0;
        blk *b = lookup(k, key, it);
        if (!b) {
            b = arena_room(k, cpu);
            if (b) {
                if (!decode(b, pc, thumb, it, MAXN)) b = 0;
                else {
                    k->used += (uint32_t)(sizeof(blk) + (b->nr + 1u) * sizeof(prec));
                    k->used = (k->used + 15) & ~15u;
                    b->hnext = k->tab[HASH(key)];
                    k->tab[HASH(key)] = b;
                    k->builds++;
                    if (k->jit_on) { b->hot = 0; b->fn0 = b->r[0].fn; b->r[0].fn = h_hot; }
                    GST_ADD(builds, 1);
                    GST_ADD(insns, b->n);
                }
            }
        }
        if (cpu->bl_patch) {
            blk **pl = (blk **)cpu->bl_patch;
            if (b && !((uint8_t *)pl >= k->tmp.raw && (uint8_t *)pl < k->tmp.raw + sizeof k->tmp)) *pl = b;
            cpu->bl_patch = 0;
        }
        if (b && b->n > cpu->bl_stop - cpu->insn_count) {     /* a budget ends inside it: a shorter copy */
            b = &k->tmp.b;
            if (!decode(b, pc, thumb, it, (unsigned)(cpu->bl_stop - cpu->insn_count))) b = 0;
        }
        if (!b) {                               /* a 32-bit instruction across a page end, or no memory */
            arm32_event ev = arm32_step(cpu);
            if (ev != ARM32_EV_NONE) return ev;
            continue;
        }
        cpu->insn_count += b->n;
        uintptr_t ev = b->r[0].fn(c, b->r, cpu);
        if (ev) return (arm32_event)ev;
        if (k->jit_req) {                       /* h_hot: translate here, where no block is running */
            blk *h = k->jit_req;
            k->jit_req = 0;
            int rc = jit_block(k, h);
            if (rc == 0) h->r[0].fn = h->fn0;
            if (rc < 0) { cache_reset(k); cpu->bl_patch = 0; }
            if (k->jit_off) k->jit_on = 0;
        }
    }
}

/* ======================= process / thread interface ======================= */
int arm32_blocks_init(void)
{
    if (pgen) return 1;
    if (!arm32_host_alloc) return 0;
    uint32_t *g = arm32_host_alloc(NPAGES * sizeof(uint32_t));
    uint64_t *m = arm32_host_alloc(NPAGES / 8);
    if (!g || !m) {
        if (arm32_host_free) { if (g) arm32_host_free(g, NPAGES * sizeof(uint32_t)); if (m) arm32_host_free(m, NPAGES / 8); }
        return 0;
    }
    cmap = m;
    __atomic_store_n(&pgen, g, __ATOMIC_RELEASE);
    return 1;
}

struct arm32_cache *arm32_cache_new(void)
{
    if (!pgen || !arm32_host_alloc) return 0;
    struct arm32_cache *k = arm32_host_alloc(sizeof(struct arm32_cache));
    if (k) GST_ADD(caches, 1);
    return k;
}

void arm32_cache_free(struct arm32_cache *k)
{
    if (!k || !arm32_host_free) return;
    jit_free(k);
    for (unsigned i = 0; i < k->nchunk; i++) arm32_host_free(k->chunk[i], CHUNK);
    GST_ADD(bytes, -(uint64_t)k->nchunk * CHUNK);
    GST_ADD(freed, 1);
    arm32_host_free(k, sizeof *k);
}

/* Guest code in [addr, addr + len) may have changed. Any thread, any time; blocks of those pages stop being entered
 * at the next block boundary of every thread. Pages that never had a block are skipped (a whole-heap decommit is a
 * walk over cmap). Ordering against decode(): it marks the page, then reads the generation, then the code; here the
 * code was written before, the mark is read, then the generation bumped. Either decode sees the mark-time order and
 * reads the new code, or its block holds the old generation and is never entered. */
void arm32_invalidate(uint32_t addr, uint32_t len)
{
    if (!pgen || !len) return;
    GST_ADD(inval_calls, 1);
    uint32_t first = addr >> 12;
    uint64_t last = ((uint64_t)addr + len - 1) >> 12;
    if (last >= NPAGES) last = NPAGES - 1;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    for (uint64_t pg = first; pg <= last; ) {
        uint64_t w = __atomic_load_n(&cmap[pg >> 6], __ATOMIC_SEQ_CST) >> (pg & 63);
        if (!w) { pg = (pg | 63) + 1; continue; }
        if (w & 1) { __atomic_fetch_add(&pgen[pg], 1, __ATOMIC_SEQ_CST); GST_ADD(inval_pages, 1); }
        pg++;
    }
}

void arm32_invalidate_all(void) { arm32_invalidate(0, 0xffffffffu); }

void arm32_cache_stats(struct arm32_cache *k, uint64_t *builds, uint64_t *resets, uint32_t *bytes)
{
    *builds = k ? k->builds : 0;
    *resets = k ? k->resets : 0;
    *bytes = k ? k->nchunk * CHUNK + (uint32_t)sizeof *k : 0;
}

void arm32_blocks_stats(struct arm32_blocks_stats *st)
{
    uint64_t *d = (uint64_t *)st, *g = (uint64_t *)&gst;
    for (unsigned i = 0; i < sizeof *st / 8; i++) d[i] = __atomic_load_n(&g[i], __ATOMIC_RELAXED);
}
#endif

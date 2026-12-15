/*
 * Predecoded blocks: the fast path of arm32_run.
 *
 * A block is a straight run of guest instructions inside one 4 KB page, decoded once into records (a handler and the
 * operands it needs). Handlers run threaded: each ends in a guaranteed tail call of the next record's handler, a
 * block's last record jumps straight into the next block (a direct branch or the fall-through is linked once its
 * target is known; an indirect branch probes the hash table). Only exits that need the decoder, an event or a stop
 * request return to the dispatcher (run_blocks).
 *
 * Common Thumb-2 integer instructions get their own handlers here; everything else (and every instruction inside an
 * IT block, and all of A32) runs the existing decoders on the instruction word, so their semantics stay in one place.
 *
 * Precise state, as with arm32_step: while a record that can fault runs, R15 holds its address (handlers store it
 * before the first guest memory access) and the IT bits are its own (only the generic IT path changes them, exactly
 * as arm32_step does). Outside a fault R15 is brought up to date when a block is left, so the context is complete
 * whenever the dispatcher, an event or a stop request (cpu->interrupt, polled at every block entry) hands it out.
 *
 * Invalidation: every page has a generation (pgen); a block records it when decoded and is entered only while it
 * matches. arm32_invalidate bumps the generation of each page that ever had a block (cmap), from any thread; other
 * threads see it at their next block entry. Blocks are per thread (struct arm32_cache): no locks on the hot path, and
 * a thread frees nothing another one may run. A cache is bounded: CHUNK-sized pieces up to CACHE_CAP, then it starts
 * over (all its blocks dropped at once, between two blocks, where nothing refers to them).
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "arm32int.h"

void *(*arm32_host_alloc)(size_t size);
void (*arm32_host_free)(void *p, size_t size);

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
    blk *link;              /* direct-branch / fall-through successor, filled in lazily */
};

struct blk {
    blk *hnext;             /* hash chain */
    uint32_t key;           /* start address | T */
    uint32_t gen;           /* pgen of its page when decoded */
    uint32_t page;
    uint8_t it0;            /* ITSTATE on entry */
    uint8_t n;              /* instructions (the end record follows them) */
    prec r[];
};

struct arm32_cache {
    blk *tab[1u << TBITS];
    uint8_t *chunk[NCHUNKS];
    unsigned nchunk, cur;   /* chunks allocated, the one in use */
    uint32_t used;          /* bytes used in chunk[cur] */
    uint64_t builds, resets;
    union { blk b; uint8_t raw[sizeof(blk) + (MAXN + 1) * sizeof(prec)]; } tmp;    /* a block cut short by a budget */
};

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

/* ======================= decoding into records ======================= */
static inline void set3(prec *p, hfn fn, unsigned rd, unsigned rn, unsigned rm)
{
    p->fn = fn; p->rd = (uint8_t)rd; p->rn = (uint8_t)rn; p->rm = (uint8_t)rm;
}
static inline void seti(prec *p, hfn fn, unsigned rd, unsigned rn, uint32_t imm)
{
    p->fn = fn; p->rd = (uint8_t)rd; p->rn = (uint8_t)rn; p->imm = imm;
}

/* 16-bit Thumb outside IT blocks (thumb16.c with in_it = 0). *term: the block ends after it. */
static void cls_t16(prec *p, uint32_t hw, int *term)
{
    unsigned op = hw >> 10;
    uint32_t pcv = p->pc + 4;
    p->fn = h_gen16; p->imm = hw;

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

    if (op1 == 1) {
        if ((op2 & 0x64) == 0x00) {                     /* LDM / STM: PUSH.W / POP.W */
            unsigned op = BITS(insn, 24, 23), w = BIT(insn, 21), l = BIT(insn, 20), rn = BITS(insn, 19, 16);
            uint32_t list = insn & 0xffff;
            if (rn != 13 || !w || !list || (list & (1u << 13))) return;
            if (!l && op == 2 && !(list & 0x8000)) { p->fn = h_push; p->imm = list; p->ra = (uint8_t)__builtin_popcount(list); }
            if (l && op == 1) {
                p->fn = (list & 0x8000) ? h_pop_pc : h_pop; p->imm = list;
                if (list & 0x8000) *term = 1;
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
        return;                                         /* coprocessor / SIMD */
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
    if ((op2 & 0x71) == 0x10) return;                   /* SIMD element / structure load / store */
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

/* Decode from pc into b (room for MAXN + 1 records). 0 if the first instruction is a 32-bit one across the page end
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
    while (n < maxn) {
        prec *p = &b->r[n];
        uint32_t insn;
        int term = 0;
        __builtin_memset(p, 0, sizeof *p);
        p->pc = a;
        if (thumb) {
            uint32_t hw = rd16(a);
            if ((hw >> 11) >= 0x1d) {
                if ((a & 0xfff) == 0xffe) break;
                insn = (hw << 16) | rd16(a + 2);
                p->len = 4;
            } else {
                insn = hw;
                p->len = 2;
            }
            p->it = (uint8_t)it;
            if (it) {
                p->fn = h_genit; p->imm = insn;
                it = it_advance(it);
            } else if (p->len == 4) {
                cls_t32(p, insn, &term);
            } else {
                cls_t16(p, insn, &term);
                if (p->fn == h_it) it = p->imm;
            }
        } else {
            insn = rd32(a);
            p->len = 4;
            cls_a32(p, insn, &term);
        }
        n++;
        a += p->len;
        if (term || (a & 0xfff) == 0) break;
    }
    for (unsigned i = 0; i < n; i++) b->r[i].left = (uint8_t)(n - 1 - i);
    if (n >= 2 && b->r[n - 1].fn == h_bcc) {
        prec *f = &b->r[n - 2];
        if (f->fn == h_cmp_ri) f->fn = h_cmp_ri_bcc;
        else if (f->fn == h_cmp_rs) f->fn = h_cmp_rs_bcc;
        else if (f->fn == h_cmn_ri) f->fn = h_cmn_ri_bcc;
        else if (f->fn == h_subs_ri) f->fn = h_subs_ri_bcc;
        else if (f->fn == h_adds_ri) f->fn = h_adds_ri_bcc;
    }
    prec *e = &b->r[n];
    __builtin_memset(e, 0, sizeof *e);
    e->fn = h_end; e->pc = a; e->imm = a;
    b->n = (uint8_t)n;
    return n;
}

static void cache_reset(struct arm32_cache *k)
{
    __builtin_memset(k->tab, 0, sizeof k->tab);
    k->cur = 0;
    k->used = 0;
    k->resets++;
    GST_ADD(resets, 1);
}

/* room for one more block of the largest size in the arena, starting over when the cap is reached */
static blk *arena_room(struct arm32_cache *k, arm32_cpu *cpu)
{
    const uint32_t need = (uint32_t)(sizeof(blk) + (MAXN + 1) * sizeof(prec));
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
                    k->used += (uint32_t)(sizeof(blk) + (b->n + 1u) * sizeof(prec));
                    k->used = (k->used + 15) & ~15u;
                    b->hnext = k->tab[HASH(key)];
                    k->tab[HASH(key)] = b;
                    k->builds++;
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

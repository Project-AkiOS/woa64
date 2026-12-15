/* Internal helpers shared by the decoder files. SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef ARM32INT_H
#define ARM32INT_H

#include "arm32cpu.h"

#define R(n)    (cpu->ctx->R[(n)])
#define CPSR    (cpu->ctx->Cpsr)
#define FPSCR   (cpu->ctx->Fpscr)

/* ---- guest memory ---------------------------------------------------- */
#ifdef ARM32_MEMBASE_ZERO
/* WoW64: the guest's addresses are the host's, so no base to load on every access */
static inline uint8_t *gptr(uint32_t a) { return (uint8_t *)(uintptr_t)a; }
#else
static inline uint8_t *gptr(uint32_t a) { return arm32_membase + a; }
#endif
static inline uint8_t  rd8(uint32_t a)  { return *(volatile uint8_t *)gptr(a); }
static inline uint16_t rd16(uint32_t a) { uint16_t v; __builtin_memcpy(&v, gptr(a), 2); return v; }
static inline uint32_t rd32(uint32_t a) { uint32_t v; __builtin_memcpy(&v, gptr(a), 4); return v; }
static inline uint64_t rd64(uint32_t a) { uint64_t v; __builtin_memcpy(&v, gptr(a), 8); return v; }
static inline void wr8(uint32_t a, uint8_t v)   { *(volatile uint8_t *)gptr(a) = v; }
static inline void wr16(uint32_t a, uint16_t v) { __builtin_memcpy(gptr(a), &v, 2); }
static inline void wr32(uint32_t a, uint32_t v) { __builtin_memcpy(gptr(a), &v, 4); }
static inline void wr64(uint32_t a, uint64_t v) { __builtin_memcpy(gptr(a), &v, 8); }

/* ---- bit helpers ---------------------------------------------------- */
#define BIT(x, n)       (((x) >> (n)) & 1u)
#define BITS(x, hi, lo) (((x) >> (lo)) & ((2u << ((hi) - (lo))) - 1u))

static inline uint32_t ror32(uint32_t v, unsigned n) { n &= 31; return n ? (v >> n) | (v << (32 - n)) : v; }
static inline int32_t sext(uint32_t v, unsigned bits) { return (int32_t)(v << (32 - bits)) >> (32 - bits); }

static inline unsigned flag_c(arm32_cpu *cpu) { return BIT(CPSR, 29); }

static inline void set_nz(arm32_cpu *cpu, uint32_t r) {
    CPSR = (CPSR & ~(CPSR_N | CPSR_Z)) | (r & CPSR_N) | (r ? 0 : CPSR_Z);
}
static inline void set_nzc(arm32_cpu *cpu, uint32_t r, unsigned c) {
    CPSR = (CPSR & ~(CPSR_N | CPSR_Z | CPSR_C)) | (r & CPSR_N) | (r ? 0 : CPSR_Z) | (c ? CPSR_C : 0);
}
static inline void set_nzcv(arm32_cpu *cpu, uint32_t r, unsigned c, unsigned v) {
    CPSR = (CPSR & 0x0fffffffu) | (r & CPSR_N) | (r ? 0 : CPSR_Z) | (c ? CPSR_C : 0) | (v ? CPSR_V : 0);
}

/* AddWithCarry from the ARM ARM */
static inline uint32_t addc(uint32_t x, uint32_t y, unsigned cin, unsigned *c, unsigned *v) {
    uint64_t u = (uint64_t)x + y + cin;
    int64_t s = (int64_t)(int32_t)x + (int32_t)y + cin;
    uint32_t r = (uint32_t)u;
    *c = (u >> 32) & 1;
    *v = (s != (int32_t)r);
    return r;
}

static inline int cond_pass(uint32_t cpsr, unsigned cond) {
    unsigned n = BIT(cpsr, 31), z = BIT(cpsr, 30), c = BIT(cpsr, 29), v = BIT(cpsr, 28);
    int r;
    switch (cond >> 1) {
    case 0: r = z; break;
    case 1: r = c; break;
    case 2: r = n; break;
    case 3: r = v; break;
    case 4: r = c && !z; break;
    case 5: r = n == v; break;
    case 6: r = !z && n == v; break;
    default: return 1; /* AL (and 0b1111 treated as AL) */
    }
    return (cond & 1) ? !r : r;
}

/* Shift_C. type: 0 LSL 1 LSR 2 ASR 3 ROR (amount 0 with ROR = RRX handled by caller via type 4) */
enum { SR_LSL = 0, SR_LSR = 1, SR_ASR = 2, SR_ROR = 3, SR_RRX = 4 };
static inline uint32_t shift_c(uint32_t v, unsigned type, unsigned n, unsigned cin, unsigned *cout) {
    if (type == SR_RRX) { *cout = v & 1; return (v >> 1) | (cin << 31); }
    if (n == 0) { *cout = cin; return v; }
    switch (type) {
    case SR_LSL:
        if (n < 32) { *cout = BIT(v, 32 - n); return v << n; }
        *cout = (n == 32) ? (v & 1) : 0; return 0;
    case SR_LSR:
        if (n < 32) { *cout = BIT(v, n - 1); return v >> n; }
        *cout = (n == 32) ? BIT(v, 31) : 0; return 0;
    case SR_ASR:
        if (n < 32) { *cout = BIT(v, n - 1); return (uint32_t)((int32_t)v >> n); }
        *cout = BIT(v, 31); return (uint32_t)((int32_t)v >> 31);
    default: { /* ROR */
        uint32_t r = ror32(v, n & 31);
        *cout = BIT(r, 31);
        return r;
    }
    }
}

/* DecodeImmShift: imm5 encoding to (type, amount) */
static inline void decode_imm_shift(unsigned type, unsigned imm5, unsigned *t, unsigned *n) {
    switch (type) {
    case 0: *t = SR_LSL; *n = imm5; break;
    case 1: *t = SR_LSR; *n = imm5 ? imm5 : 32; break;
    case 2: *t = SR_ASR; *n = imm5 ? imm5 : 32; break;
    default: if (imm5) { *t = SR_ROR; *n = imm5; } else { *t = SR_RRX; *n = 1; } break;
    }
}

/* ---- PC writes ------------------------------------------------------ */
/* the run loop keeps R(15) = address of the current instruction until it retires;
   decoders set cpu-local next_pc via these helpers */
typedef struct exec_state {
    uint32_t pc;        /* address of current instruction */
    uint32_t next_pc;   /* default: pc + size */
    int branched;
} exec_state;

static inline void branch_to(exec_state *es, uint32_t a) { es->next_pc = a & ~1u; es->branched = 1; }
static inline void bx_write_pc(arm32_cpu *cpu, exec_state *es, uint32_t a) {
    if (a & 1) { CPSR |= CPSR_T; es->next_pc = a & ~1u; }
    else       { CPSR &= ~CPSR_T; es->next_pc = a & ~3u; }
    es->branched = 1;
}

/* ---- IT state ------------------------------------------------------- */
static inline unsigned it_state(uint32_t cpsr) {
    return (BITS(cpsr, 15, 10) << 2) | BITS(cpsr, 26, 25);
}
static inline uint32_t it_set(uint32_t cpsr, unsigned it) {
    cpsr &= ~((0x3fu << 10) | (3u << 25));
    return cpsr | ((it >> 2) << 10) | ((it & 3) << 25);
}
static inline unsigned it_advance(unsigned it) {
    if ((it & 7) == 0) return 0;
    return (it & 0xe0) | ((it << 1) & 0x1f);
}

/* ---- semantics shared by the T32 and A32 decoders ------------------------ */
/* SignedSatQ / UnsignedSatQ to n bits; *q set on saturation */
static inline uint32_t sat_signed(int64_t v, unsigned n, int *q) {
    int64_t mx = ((int64_t)1 << (n - 1)) - 1, mn = -((int64_t)1 << (n - 1));
    if (v > mx) { *q = 1; return (uint32_t)mx; }
    if (v < mn) { *q = 1; return (uint32_t)mn; }
    return (uint32_t)v;
}
static inline uint32_t sat_unsigned(int64_t v, unsigned n, int *q) {
    int64_t mx = ((int64_t)1 << n) - 1;
    if (v > mx) { *q = 1; return (uint32_t)mx; }
    if (v < 0) { *q = 1; return 0; }
    return (uint32_t)v;
}
/* CRC32{B,H,W} / CRC32C{B,H,W}: bits = 8, 16 or 32 of v, reflected polynomials */
static inline uint32_t crc32_update(uint32_t crc, uint32_t v, unsigned bits, int castagnoli) {
    uint32_t poly = castagnoli ? 0x82f63b78u : 0xedb88320u;
    crc ^= bits == 32 ? v : (v & ((1u << bits) - 1));
    for (unsigned i = 0; i < bits; i++) crc = (crc >> 1) ^ (poly & (0u - (crc & 1)));
    return crc;
}
static inline uint32_t rbit32(uint32_t x) {
    uint32_t r = 0;
    for (int i = 0; i < 32; i++) r |= BIT(x, i) << (31 - i);
    return r;
}
static inline uint32_t rev16_32(uint32_t x) { return ((x & 0x00ff00ffu) << 8) | ((x >> 8) & 0x00ff00ffu); }
static inline uint32_t revsh32(uint32_t x) { return (uint32_t)(int16_t)(((x & 0xff) << 8) | ((x >> 8) & 0xff)); }
static inline uint32_t sel_ge(uint32_t cpsr, uint32_t a, uint32_t b) {
    uint32_t r = 0;
    for (int i = 0; i < 4; i++) r |= ((BIT(cpsr, 16 + i) ? a : b) & (0xffu << (8 * i)));
    return r;
}

uint32_t arm32_excl_load(arm32_cpu *cpu, uint32_t a, unsigned size);
uint32_t arm32_excl_store(arm32_cpu *cpu, uint32_t a, unsigned size, uint64_t nv);
int arm32_par_addsub(arm32_cpu *cpu, unsigned op1, unsigned op2, unsigned uns, uint32_t a, uint32_t b, uint32_t *out);
arm32_event arm32_cp15(arm32_cpu *cpu, uint32_t insn);
arm32_event arm32_run_blocks(arm32_cpu *cpu, uint64_t max_insns);

/* decoders */
arm32_event arm32_thumb16(arm32_cpu *cpu, exec_state *es, uint32_t hw, int in_it);
arm32_event arm32_thumb32(arm32_cpu *cpu, exec_state *es, uint32_t insn);
arm32_event arm32_a32(arm32_cpu *cpu, exec_state *es, uint32_t insn);
/* coprocessor, VFP and Advanced SIMD space, in the T32 layout (A32 callers convert: a32.c) */
arm32_event arm32_vfp_neon(arm32_cpu *cpu, exec_state *es, uint32_t insn, int thumb);
/* VCVT to a 32-bit integer from S/D register r (dbl) and Advanced SIMD data processing on the A32 form (vfp.c) */
uint32_t arm32_vfp_to_int(arm32_cpu *cpu, unsigned dbl, unsigned r, int is_signed, unsigned rmode);
arm32_event arm32_neon_dp_a32(arm32_cpu *cpu, uint32_t a32);

#endif

/* 32-bit Thumb-2 instructions (ARMv7-A ARM, A6.3), integer part. SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "arm32int.h"

#define PCV (es->pc + 4)
#define UNDEF() return ARM32_EV_UNDEFINED

static inline uint32_t rdreg(arm32_cpu *cpu, exec_state *es, unsigned n) { return n == 15 ? PCV : R(n); }
static inline void load_write(arm32_cpu *cpu, exec_state *es, unsigned rt, uint32_t v) {
    if (rt == 15) bx_write_pc(cpu, es, v); else R(rt) = v;
}

/* ThumbExpandImm_C */
static uint32_t thumb_expand_imm_c(uint32_t imm12, unsigned cin, unsigned *cout) {
    uint32_t b = imm12 & 0xff;
    if ((imm12 >> 10) == 0) {
        *cout = cin;
        switch ((imm12 >> 8) & 3) {
        case 0: return b;
        case 1: return b | (b << 16);
        case 2: return (b << 8) | (b << 24);
        default: return b | (b << 8) | (b << 16) | (b << 24);
        }
    }
    uint32_t v = ror32(0x80 | (imm12 & 0x7f), imm12 >> 7);
    *cout = BIT(v, 31);
    return v;
}

/* shared data-processing core for modified-immediate and shifted-register forms */
static arm32_event dp_op(arm32_cpu *cpu, exec_state *es, unsigned op, unsigned s, unsigned rn,
                         unsigned rd, uint32_t b, unsigned shc)
{
    uint32_t a = rdreg(cpu, es, rn), r;
    unsigned c = shc, v = BIT(CPSR, 28);
    int logical = 1, write = 1;
    switch (op) {
    case 0x0: r = a & b; if (rd == 15) { write = 0; if (!s) UNDEF(); } break;   /* AND / TST */
    case 0x1: r = a & ~b; break;                                                 /* BIC */
    case 0x2: r = (rn == 15) ? b : (a | b); break;                               /* ORR / MOV */
    case 0x3: r = (rn == 15) ? ~b : (a | ~b); break;                             /* ORN / MVN */
    case 0x4: r = a ^ b; if (rd == 15) { write = 0; if (!s) UNDEF(); } break;   /* EOR / TEQ */
    case 0x8: r = addc(a, b, 0, &c, &v); logical = 0;                            /* ADD / CMN */
        if (rd == 15) { write = 0; if (!s) UNDEF(); } break;
    case 0xa: r = addc(a, b, flag_c(cpu), &c, &v); logical = 0; break;           /* ADC */
    case 0xb: r = addc(a, ~b, flag_c(cpu), &c, &v); logical = 0; break;          /* SBC */
    case 0xd: r = addc(a, ~b, 1, &c, &v); logical = 0;                           /* SUB / CMP */
        if (rd == 15) { write = 0; if (!s) UNDEF(); } break;
    case 0xe: r = addc(~a, b, 1, &c, &v); logical = 0; break;                    /* RSB */
    default: UNDEF();
    }
    if (write) {
        if (rd == 15) UNDEF();
        R(rd) = r;
    }
    if (s) {
        if (logical) set_nzc(cpu, r, c); else set_nzcv(cpu, r, c, v);
    }
    return ARM32_EV_NONE;
}

/* ---------------- load/store multiple ---------------- */
static arm32_event ldm_stm(arm32_cpu *cpu, exec_state *es, uint32_t insn)
{
    unsigned op = BITS(insn, 24, 23), w = BIT(insn, 21), l = BIT(insn, 20), rn = BITS(insn, 19, 16);
    unsigned list = insn & 0xffff, cnt = __builtin_popcount(list);
    uint32_t base = R(rn), a;
    if (op == 1)      a = base;              /* IA */
    else if (op == 2) a = base - 4 * cnt;    /* DB */
    else UNDEF();                            /* SRS/RFE: privileged */
    uint32_t wb = (op == 1) ? base + 4 * cnt : base - 4 * cnt;
    if (l) {
        uint32_t vals[16], p = a;
        for (unsigned i = 0; i < 16; i++) if (list & (1u << i)) { vals[i] = rd32(p); p += 4; }
        if (w && !(list & (1u << rn))) R(rn) = wb;
        for (unsigned i = 0; i < 15; i++) if (list & (1u << i)) R(i) = vals[i];
        if (list & 0x8000) bx_write_pc(cpu, es, vals[15]);
    } else {
        uint32_t p = a;
        for (unsigned i = 0; i < 15; i++) if (list & (1u << i)) { wr32(p, R(i)); p += 4; }
        if (w) R(rn) = wb;
    }
    return ARM32_EV_NONE;
}

/* ---------------- exclusive monitor (shared with a32.c) ---------------- */
#define excl_load arm32_excl_load
#define excl_store arm32_excl_store
uint32_t excl_load(arm32_cpu *cpu, uint32_t a, unsigned size) {
    uint64_t v;
    switch (size) {
    case 1: v = rd8(a); break;
    case 2: v = rd16(a); break;
    case 4: v = rd32(a); break;
    default: v = rd64(a); break;
    }
    cpu->excl_addr = a; cpu->excl_size = size; cpu->excl_val = v;
    return (uint32_t)v;
}
/* returns 0 on success (STREX status) */
uint32_t excl_store(arm32_cpu *cpu, uint32_t a, unsigned size, uint64_t nv) {
    if (cpu->excl_size != size || cpu->excl_addr != a) { cpu->excl_size = 0; return 1; }
    cpu->excl_size = 0;
    int ok;
    switch (size) {
    case 1: { uint8_t e = (uint8_t)cpu->excl_val;
        ok = __atomic_compare_exchange_n((uint8_t *)gptr(a), &e, (uint8_t)nv, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); break; }
    case 2: { uint16_t e = (uint16_t)cpu->excl_val;
        ok = __atomic_compare_exchange_n((uint16_t *)gptr(a), &e, (uint16_t)nv, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); break; }
    case 4: { uint32_t e = (uint32_t)cpu->excl_val;
        ok = __atomic_compare_exchange_n((uint32_t *)gptr(a), &e, (uint32_t)nv, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); break; }
    default: { uint64_t e = cpu->excl_val;
        ok = __atomic_compare_exchange_n((uint64_t *)gptr(a), &e, nv, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); break; }
    }
    return ok ? 0 : 1;
}

/* ---------------- load/store dual, exclusive, table branch ---------------- */
static arm32_event ldrd_strd_excl(arm32_cpu *cpu, exec_state *es, uint32_t insn)
{
    unsigned p = BIT(insn, 24), u = BIT(insn, 23), w = BIT(insn, 21), l = BIT(insn, 20);
    unsigned rn = BITS(insn, 19, 16), rt = BITS(insn, 15, 12), rt2 = BITS(insn, 11, 8);
    if (p || w) {                                /* LDRD / STRD (immediate / literal) */
        uint32_t imm = (insn & 0xff) << 2;
        uint32_t base = (rn == 15) ? (PCV & ~3u) : R(rn);
        uint32_t off = u ? base + imm : base - imm;
        uint32_t a = p ? off : base;
        if (l) {
            uint32_t v1 = rd32(a), v2 = rd32(a + 4);
            if (w) R(rn) = off;
            R(rt) = v1; R(rt2) = v2;
        } else {
            wr32(a, R(rt)); wr32(a + 4, R(rt2));
            if (w) R(rn) = off;
        }
        return ARM32_EV_NONE;
    }
    if (!u) {                                    /* LDREX / STREX */
        uint32_t a = R(rn) + ((insn & 0xff) << 2);
        if (l) R(rt) = excl_load(cpu, a, 4);
        else   R(rt2) = excl_store(cpu, a, 4, R(rt));   /* STREX Rd is bits 11:8 */
        return ARM32_EV_NONE;
    }
    unsigned op3 = BITS(insn, 7, 4), rd = insn & 15;
    if (l) {
        switch (op3) {
        case 0: /* TBB */
            branch_to(es, PCV + 2 * rd8(rdreg(cpu, es, rn) + R(rd)));
            return ARM32_EV_NONE;
        case 1: /* TBH */
            branch_to(es, PCV + 2 * rd16(rdreg(cpu, es, rn) + 2 * R(rd)));
            return ARM32_EV_NONE;
        case 4: R(rt) = excl_load(cpu, R(rn), 1); return ARM32_EV_NONE;
        case 5: R(rt) = excl_load(cpu, R(rn), 2); return ARM32_EV_NONE;
        case 7: { excl_load(cpu, R(rn), 8);
            R(rt) = (uint32_t)cpu->excl_val; R(rt2) = (uint32_t)(cpu->excl_val >> 32);
            return ARM32_EV_NONE; }
        /* ARMv8 load-acquire: LDAB / LDAH / LDA, LDAEXB / LDAEXH / LDAEX / LDAEXD */
        case 8: R(rt) = rd8(R(rn)); __atomic_thread_fence(__ATOMIC_SEQ_CST); return ARM32_EV_NONE;
        case 9: R(rt) = rd16(R(rn)); __atomic_thread_fence(__ATOMIC_SEQ_CST); return ARM32_EV_NONE;
        case 10: R(rt) = rd32(R(rn)); __atomic_thread_fence(__ATOMIC_SEQ_CST); return ARM32_EV_NONE;
        case 12: R(rt) = excl_load(cpu, R(rn), 1); return ARM32_EV_NONE;
        case 13: R(rt) = excl_load(cpu, R(rn), 2); return ARM32_EV_NONE;
        case 14: R(rt) = excl_load(cpu, R(rn), 4); return ARM32_EV_NONE;
        case 15: { excl_load(cpu, R(rn), 8);
            R(rt) = (uint32_t)cpu->excl_val; R(rt2) = (uint32_t)(cpu->excl_val >> 32);
            return ARM32_EV_NONE; }
        }
    } else {
        switch (op3) {
        case 4: R(rd) = excl_store(cpu, R(rn), 1, R(rt)); return ARM32_EV_NONE;
        case 5: R(rd) = excl_store(cpu, R(rn), 2, R(rt)); return ARM32_EV_NONE;
        case 7: R(rd) = excl_store(cpu, R(rn), 8, R(rt) | ((uint64_t)R(rt2) << 32)); return ARM32_EV_NONE;
        /* ARMv8 store-release: STLB / STLH / STL, STLEXB / STLEXH / STLEX / STLEXD (CAS-based, so already ordered) */
        case 8: __atomic_thread_fence(__ATOMIC_SEQ_CST); wr8(R(rn), (uint8_t)R(rt)); return ARM32_EV_NONE;
        case 9: __atomic_thread_fence(__ATOMIC_SEQ_CST); wr16(R(rn), (uint16_t)R(rt)); return ARM32_EV_NONE;
        case 10: __atomic_thread_fence(__ATOMIC_SEQ_CST); wr32(R(rn), R(rt)); return ARM32_EV_NONE;
        case 12: R(rd) = excl_store(cpu, R(rn), 1, R(rt)); return ARM32_EV_NONE;
        case 13: R(rd) = excl_store(cpu, R(rn), 2, R(rt)); return ARM32_EV_NONE;
        case 14: R(rd) = excl_store(cpu, R(rn), 4, R(rt)); return ARM32_EV_NONE;
        case 15: R(rd) = excl_store(cpu, R(rn), 8, R(rt) | ((uint64_t)R(rt2) << 32)); return ARM32_EV_NONE;
        }
    }
    UNDEF();
}

/* ---------------- data processing (plain binary immediate) ---------------- */
static arm32_event dp_plain_imm(arm32_cpu *cpu, exec_state *es, uint32_t insn)
{
    unsigned op = BITS(insn, 24, 20), rn = BITS(insn, 19, 16), rd = BITS(insn, 11, 8);
    uint32_t imm12 = (BIT(insn, 26) << 11) | (BITS(insn, 14, 12) << 8) | (insn & 0xff);
    uint32_t imm16 = (BITS(insn, 19, 16) << 12) | imm12;
    unsigned imm5 = (BITS(insn, 14, 12) << 2) | BITS(insn, 7, 6);
    unsigned sat = insn & 0x1f, widthm1 = insn & 0x1f;
    int q = 0;
    switch (op) {
    case 0x00: R(rd) = (rn == 15 ? (PCV & ~3u) : R(rn)) + imm12; return ARM32_EV_NONE;   /* ADDW / ADR */
    case 0x0a: R(rd) = (rn == 15 ? (PCV & ~3u) : R(rn)) - imm12; return ARM32_EV_NONE;   /* SUBW / ADR */
    case 0x04: R(rd) = imm16; return ARM32_EV_NONE;                                      /* MOVW */
    case 0x0c: R(rd) = (R(rd) & 0xffff) | (imm16 << 16); return ARM32_EV_NONE;           /* MOVT */
    case 0x10: case 0x12: {                                                              /* SSAT / SSAT16 */
        if (op == 0x12 && imm5 == 0) {
            int32_t lo = (int16_t)R(rn), hi = (int32_t)R(rn) >> 16;
            R(rd) = (sat_signed(lo, sat + 1, &q) & 0xffff) | (sat_signed(hi, sat + 1, &q) << 16);
        } else {
            unsigned t, n;
            decode_imm_shift(BIT(insn, 21) << 1, imm5, &t, &n);
            unsigned cc;
            int32_t v = (int32_t)shift_c(R(rn), t, n, 0, &cc);
            R(rd) = sat_signed(v, sat + 1, &q);
        }
        if (q) CPSR |= CPSR_Q;
        return ARM32_EV_NONE;
    }
    case 0x18: case 0x1a: {                                                              /* USAT / USAT16 */
        if (op == 0x1a && imm5 == 0) {
            int32_t lo = (int16_t)R(rn), hi = (int32_t)R(rn) >> 16;
            R(rd) = (sat_unsigned(lo, sat, &q) & 0xffff) | (sat_unsigned(hi, sat, &q) << 16);
        } else {
            unsigned t, n, cc;
            decode_imm_shift(BIT(insn, 21) << 1, imm5, &t, &n);
            int32_t v = (int32_t)shift_c(R(rn), t, n, 0, &cc);
            R(rd) = sat_unsigned(v, sat, &q);
        }
        if (q) CPSR |= CPSR_Q;
        return ARM32_EV_NONE;
    }
    case 0x14: {                                                                         /* SBFX */
        unsigned lsb = imm5;
        uint32_t x = R(rn) >> lsb;
        R(rd) = (uint32_t)sext(x, widthm1 + 1);
        return ARM32_EV_NONE;
    }
    case 0x1c: {                                                                         /* UBFX */
        unsigned lsb = imm5, w = widthm1 + 1;
        uint32_t x = R(rn) >> lsb;
        R(rd) = w >= 32 ? x : (x & ((1u << w) - 1));
        return ARM32_EV_NONE;
    }
    case 0x16: {                                                                         /* BFI / BFC */
        unsigned lsb = imm5, msb = insn & 0x1f;
        if (msb < lsb) UNDEF();
        unsigned w = msb - lsb + 1;
        uint32_t mask = (w >= 32 ? 0xffffffffu : ((1u << w) - 1)) << lsb;
        uint32_t src = rn == 15 ? 0 : (R(rn) << lsb);
        R(rd) = (R(rd) & ~mask) | (src & mask);
        return ARM32_EV_NONE;
    }
    }
    UNDEF();
}

/* ---------------- branches and miscellaneous control ---------------- */
static arm32_event branch_misc(arm32_cpu *cpu, exec_state *es, uint32_t insn)
{
    unsigned op1 = BITS(insn, 14, 12), op = BITS(insn, 26, 20);
    unsigned s = BIT(insn, 26);
    if ((op1 & 5) == 0) {
        if ((op & 0x38) != 0x38) {              /* B<c>.W (T3) */
            unsigned cond = BITS(insn, 25, 22);
            uint32_t off = (s << 20) | (BIT(insn, 11) << 19) | (BIT(insn, 13) << 18) |
                           (BITS(insn, 21, 16) << 12) | ((insn & 0x7ff) << 1);
            if (cond_pass(CPSR, cond)) branch_to(es, PCV + sext(off, 21));
            return ARM32_EV_NONE;
        }
        if (op == 0x3a) return ARM32_EV_NONE;   /* hints: NOP.W, YIELD.W, WFE, WFI, SEV, DBG */
        if (op == 0x3b) {                       /* misc control */
            switch (BITS(insn, 7, 4)) {
            case 2: cpu->excl_size = 0; return ARM32_EV_NONE;              /* CLREX */
            case 4: case 5: case 6: __atomic_thread_fence(__ATOMIC_SEQ_CST); return ARM32_EV_NONE; /* DSB DMB ISB */
            }
            UNDEF();
        }
        if ((op & 0x7e) == 0x38) {              /* MSR (register), APSR only */
            unsigned rn = BITS(insn, 19, 16), mask = BITS(insn, 11, 10);
            if (BIT(insn, 20)) UNDEF();         /* SPSR */
            uint32_t v = R(rn);
            if (mask & 2) CPSR = (CPSR & 0x07ffffffu) | (v & 0xf8000000u);
            if (mask & 1) CPSR = (CPSR & ~0x000f0000u) | (v & 0x000f0000u);
            return ARM32_EV_NONE;
        }
        if (op == 0x3c) {                       /* BXJ: ARMv8 has only the trivial Jazelle, so BXJ is BX */
            bx_write_pc(cpu, es, R(BITS(insn, 19, 16)));
            return ARM32_EV_NONE;
        }
        if ((op & 0x7e) == 0x3e) {              /* MRS APSR */
            if (BIT(insn, 20)) UNDEF();
            R(BITS(insn, 11, 8)) = (CPSR & 0xf80f0000u) | 0x10;   /* User mode; IT and T read as zero */
            return ARM32_EV_NONE;
        }
        if (op == 0x7f && op1 == 2) {           /* UDF.W (permanently undefined) */
            cpu->event_imm = (BITS(insn, 19, 16) << 12) | (insn & 0xfff);
            UNDEF();
        }
        UNDEF();
    }
    /* B.W (T4), BL, BLX */
    unsigned j1 = BIT(insn, 13), j2 = BIT(insn, 11);
    unsigned i1 = !(j1 ^ s), i2 = !(j2 ^ s);
    uint32_t off = (s << 24) | (i1 << 23) | (i2 << 22) | (BITS(insn, 25, 16) << 12) | ((insn & 0x7ff) << 1);
    int32_t soff = sext(off, 25);
    if ((op1 & 5) == 1) { branch_to(es, PCV + soff); return ARM32_EV_NONE; }     /* B.W */
    if ((op1 & 5) == 5) {                                                         /* BL */
        R(14) = es->next_pc | 1;
        branch_to(es, PCV + soff);
        return ARM32_EV_NONE;
    }
    /* BLX imm: switch to ARM state */
    R(14) = es->next_pc | 1;
    CPSR &= ~CPSR_T;
    es->next_pc = ((PCV & ~3u) + soff) & ~3u;
    es->branched = 1;
    return ARM32_EV_NONE;
}

/* ---------------- single loads / stores ---------------- */
static arm32_event ldst_single(arm32_cpu *cpu, exec_state *es, uint32_t insn)
{
    unsigned sgn = BIT(insn, 24), size = BITS(insn, 22, 21), l = BIT(insn, 20);
    unsigned rn = BITS(insn, 19, 16), rt = BITS(insn, 15, 12);
    uint32_t addr, wbval = 0;
    int wb = 0;

    if (size == 3) UNDEF();
    if (!l && sgn) UNDEF();
    if (rn == 15) {                              /* literal */
        if (!l) UNDEF();
        uint32_t imm = insn & 0xfff;
        addr = BIT(insn, 23) ? (PCV & ~3u) + imm : (PCV & ~3u) - imm;
    } else if (BIT(insn, 23)) {                  /* imm12 */
        addr = R(rn) + (insn & 0xfff);
    } else if (BIT(insn, 11)) {                  /* imm8 with P U W */
        unsigned p = BIT(insn, 10), u = BIT(insn, 9), w = BIT(insn, 8);
        uint32_t imm = insn & 0xff;
        uint32_t off = u ? R(rn) + imm : R(rn) - imm;
        addr = p ? off : R(rn);
        if (w) { wb = 1; wbval = off; }
        /* P=1 U=1 W=0 is the unprivileged form (LDRT etc.): same at user level */
    } else if (BITS(insn, 11, 6) == 0) {         /* register */
        unsigned rm = insn & 15;
        addr = R(rn) + (R(rm) << BITS(insn, 5, 4));
    } else UNDEF();

    if (l) {
        uint32_t v;
        if (rt == 15 && size != 2) return ARM32_EV_NONE;   /* PLD / PLI: hints */
        switch (size) {
        case 0: v = sgn ? (uint32_t)(int8_t)rd8(addr) : rd8(addr); break;
        case 1: v = sgn ? (uint32_t)(int16_t)rd16(addr) : rd16(addr); break;
        default: v = rd32(addr); break;
        }
        if (wb) R(rn) = wbval;
        load_write(cpu, es, rt, v);
    } else {
        uint32_t v = R(rt);
        switch (size) {
        case 0: wr8(addr, (uint8_t)v); break;
        case 1: wr16(addr, (uint16_t)v); break;
        default: wr32(addr, v); break;
        }
        if (wb) R(rn) = wbval;
    }
    return ARM32_EV_NONE;
}

/* ---------------- parallel add/subtract ---------------- */
static int32_t sat_s(int32_t v, int bits) { int32_t mx = (1 << (bits - 1)) - 1, mn = -(1 << (bits - 1)); return v > mx ? mx : v < mn ? mn : v; }
static int32_t sat_u(int32_t v, int bits) { int32_t mx = (1 << bits) - 1; return v > mx ? mx : v < 0 ? 0 : v; }

static arm32_event parallel_addsub(arm32_cpu *cpu, uint32_t insn)
{
    uint32_t res;
    if (!arm32_par_addsub(cpu, BITS(insn, 22, 20), BITS(insn, 5, 4), BIT(insn, 6), R(BITS(insn, 19, 16)), R(insn & 15), &res))
        return ARM32_EV_UNDEFINED;
    R(BITS(insn, 11, 8)) = res;
    return ARM32_EV_NONE;
}

/* the parallel add / subtract family (shared with a32.c). op1: 001 ADD16, 010 ASX, 110 SAX, 101 SUB16, 000 ADD8,
 * 100 SUB8; op2: 0 modular (sets GE), 1 saturating, 2 halving; 0 = no such instruction */
int arm32_par_addsub(arm32_cpu *cpu, unsigned op1, unsigned op2, unsigned uns, uint32_t a, uint32_t b, uint32_t *out)
{
    uint32_t res = 0, ge = 0;
    int lanes8 = (op1 == 0 || op1 == 4);
    int n = lanes8 ? 4 : 2, w = lanes8 ? 8 : 16;
    for (int i = 0; i < n; i++) {
        int32_t x, y, r;
        unsigned sh = i * w;
        uint32_t m = (1u << w) - 1;
        uint32_t xu = (a >> sh) & m, yu = (b >> sh) & m;
        if (!lanes8 && (op1 == 2 || op1 == 6)) {     /* exchange: use the other halfword of b */
            yu = (b >> ((1 - i) * 16)) & 0xffff;
        }
        x = uns ? (int32_t)xu : sext(xu, w);
        y = uns ? (int32_t)yu : sext(yu, w);
        int add;
        switch (op1) {
        case 0: case 1: add = 1; break;
        case 4: case 5: add = 0; break;
        case 2: add = (i == 1); break;   /* ASX: lo = a.lo - b.hi, hi = a.hi + b.lo */
        case 6: add = (i == 0); break;   /* SAX: lo = a.lo + b.hi, hi = a.hi - b.lo */
        default: return 0;
        }
        r = add ? x + y : x - y;
        uint32_t lane;
        switch (op2) {
        case 0: /* plain: sets GE */
            lane = (uint32_t)r & m;
            if (uns ? (add ? (r >= (1 << w)) : (r >= 0)) : (r >= 0)) ge |= (lanes8 ? 1u : 3u) << (lanes8 ? i : 2 * i);
            break;
        case 1: lane = (uint32_t)(uns ? sat_u(r, w) : sat_s(r, w)) & m; break;   /* Q / UQ */
        case 2: lane = (uint32_t)(r >> 1) & m; break;                             /* SH / UH */
        default: return 0;
        }
        res |= lane << sh;
    }
    *out = res;
    if (op2 == 0) CPSR = (CPSR & ~(0xfu << 16)) | (ge << 16);
    return 1;
}

/* ---------------- data processing (register) ---------------- */
static arm32_event dp_register(arm32_cpu *cpu, exec_state *es, uint32_t insn)
{
    unsigned op1 = BITS(insn, 23, 20), op2 = BITS(insn, 7, 4);
    unsigned rn = BITS(insn, 19, 16), rd = BITS(insn, 11, 8), rm = insn & 15;
    (void)es;
    if ((insn & 0xf000) != 0xf000) UNDEF();
    if ((op1 & 8) == 0 && op2 == 0) {            /* LSL/LSR/ASR/ROR (register) */
        unsigned c;
        unsigned t = (op1 >> 1) & 3, amt = R(rm) & 0xff;
        uint32_t r = shift_c(R(rn), t, amt, flag_c(cpu), &c);
        if (t == SR_ROR && amt == 0) c = flag_c(cpu);
        R(rd) = r;
        if (op1 & 1) set_nzc(cpu, r, c);
        return ARM32_EV_NONE;
    }
    if ((op1 & 8) == 0 && (op2 & 8)) {           /* extend (and add) */
        unsigned rot = BITS(insn, 5, 4) * 8;
        uint32_t x = ror32(R(rm), rot), r;
        uint32_t base = rn == 15 ? 0 : R(rn);
        switch (op1) {
        case 0: r = base + (uint32_t)(int16_t)x; break;                         /* SXTAH/SXTH */
        case 1: r = base + (x & 0xffff); break;                                  /* UXTAH/UXTH */
        case 2: r = (((base & 0xffff) + (uint32_t)(int8_t)x) & 0xffff) |
                    (((base >> 16) + (uint32_t)(int8_t)(x >> 16)) << 16); break; /* SXTAB16 */
        case 3: r = (((base & 0xffff) + (x & 0xff)) & 0xffff) |
                    (((base >> 16) + ((x >> 16) & 0xff)) << 16); break;          /* UXTAB16 */
        case 4: r = base + (uint32_t)(int8_t)x; break;                          /* SXTAB/SXTB */
        case 5: r = base + (x & 0xff); break;                                    /* UXTAB/UXTB */
        default: UNDEF();
        }
        R(rd) = r;
        return ARM32_EV_NONE;
    }
    if ((op1 & 8) && (op2 & 0xc) == 0) return parallel_addsub(cpu, insn);           /* signed */
    if ((op1 & 8) && (op2 & 0xc) == 4) return parallel_addsub(cpu, insn);           /* unsigned */
    if ((op1 & 0xc) == 8 && (op2 & 0xc) == 8) {  /* misc */
        uint32_t x = R(rm);
        int q = 0;
        switch (((op1 & 3) << 2) | (op2 & 3)) {
        case 0x0: { int64_t r = (int64_t)(int32_t)x + (int32_t)R(rn); R(rd) = sat_signed(r, 32, &q); break; }  /* QADD */
        case 0x1: { int64_t d = (int64_t)(int32_t)R(rn) * 2; uint32_t dd = sat_signed(d, 32, &q);
                    R(rd) = sat_signed((int64_t)(int32_t)x + (int32_t)dd, 32, &q); break; }               /* QDADD */
        case 0x2: { int64_t r = (int64_t)(int32_t)x - (int32_t)R(rn); R(rd) = sat_signed(r, 32, &q); break; }  /* QSUB */
        case 0x3: { int64_t d = (int64_t)(int32_t)R(rn) * 2; uint32_t dd = sat_signed(d, 32, &q);
                    R(rd) = sat_signed((int64_t)(int32_t)x - (int32_t)dd, 32, &q); break; }               /* QDSUB */
        case 0x4: R(rd) = __builtin_bswap32(x); break;                                                   /* REV */
        case 0x5: R(rd) = rev16_32(x); break;                                                            /* REV16 */
        case 0x6: R(rd) = rbit32(x); break;                                                              /* RBIT */
        case 0x7: R(rd) = revsh32(x); break;                                                             /* REVSH */
        case 0x8: R(rd) = sel_ge(CPSR, R(rn), x); break;                                                 /* SEL */
        case 0xc: R(rd) = x ? __builtin_clz(x) : 32; break;                                              /* CLZ */
        default: UNDEF();
        }
        if (q) CPSR |= CPSR_Q;
        return ARM32_EV_NONE;
    }
    if ((op1 == 0xc || op1 == 0xd) && (op2 & 0xc) == 8 && (op2 & 3) != 3) {   /* ARMv8 CRC32{B,H,W} / CRC32C */
        R(rd) = crc32_update(R(rn), R(rm), 8u << (op2 & 3), op1 == 0xd);
        return ARM32_EV_NONE;
    }
    UNDEF();
}

/* ---------------- multiply ---------------- */
static int32_t half(uint32_t v, unsigned top) { return top ? (int32_t)v >> 16 : (int16_t)v; }

static arm32_event multiply(arm32_cpu *cpu, uint32_t insn)
{
    unsigned op1 = BITS(insn, 22, 20), op2 = BITS(insn, 5, 4);
    unsigned rn = BITS(insn, 19, 16), ra = BITS(insn, 15, 12), rd = BITS(insn, 11, 8), rm = insn & 15;
    uint32_t a = R(rn), b = R(rm), acc = ra == 15 ? 0 : R(ra);
    switch (op1) {
    case 0:
        if (op2 == 0) { R(rd) = a * b + acc; return ARM32_EV_NONE; }     /* MUL / MLA */
        if (op2 == 1) { R(rd) = R(ra) - a * b; return ARM32_EV_NONE; }   /* MLS */
        break;
    case 1: {                                                             /* SMULxy / SMLAxy */
        int64_t p = (int64_t)half(a, BIT(insn, 5)) * half(b, BIT(insn, 4));
        int64_t r = p + (ra == 15 ? 0 : (int32_t)acc);
        if (r != (int32_t)r) CPSR |= CPSR_Q;
        R(rd) = (uint32_t)r;
        return ARM32_EV_NONE;
    }
    case 2: case 4: {                                                     /* SMUAD/SMLAD, SMUSD/SMLSD */
        uint32_t bb = BIT(insn, 4) ? ror32(b, 16) : b;
        int64_t p1 = (int64_t)(int16_t)a * (int16_t)bb;
        int64_t p2 = (int64_t)((int32_t)a >> 16) * ((int32_t)bb >> 16);
        int64_t r = (op1 == 2 ? p1 + p2 : p1 - p2) + (ra == 15 ? 0 : (int32_t)acc);
        if (r != (int32_t)r) CPSR |= CPSR_Q;
        R(rd) = (uint32_t)r;
        return ARM32_EV_NONE;
    }
    case 3: {                                                             /* SMULWy / SMLAWy */
        int64_t p = ((int64_t)(int32_t)a * half(b, BIT(insn, 4))) >> 16;
        int64_t r = p + (ra == 15 ? 0 : (int32_t)acc);
        if (r != (int32_t)r) CPSR |= CPSR_Q;
        R(rd) = (uint32_t)r;
        return ARM32_EV_NONE;
    }
    case 5: case 6: {                                                     /* SMMUL/SMMLA, SMMLS */
        int64_t p = (int64_t)(int32_t)a * (int32_t)b;
        int64_t r = (op1 == 5) ? ((int64_t)(ra == 15 ? 0 : acc) << 32) + p : ((int64_t)acc << 32) - p;
        if (BIT(insn, 4)) r += 0x80000000LL;
        R(rd) = (uint32_t)(r >> 32);
        return ARM32_EV_NONE;
    }
    case 7:                                                               /* USAD8 / USADA8 */
        if (op2 == 0) {
            uint32_t s = 0;
            for (int i = 0; i < 4; i++) {
                int d = (int)((a >> (8 * i)) & 0xff) - (int)((b >> (8 * i)) & 0xff);
                s += d < 0 ? -d : d;
            }
            R(rd) = s + acc;
            return ARM32_EV_NONE;
        }
        break;
    }
    return ARM32_EV_UNDEFINED;
}

static arm32_event long_multiply(arm32_cpu *cpu, uint32_t insn)
{
    unsigned op1 = BITS(insn, 22, 20), op2 = BITS(insn, 7, 4);
    unsigned rn = BITS(insn, 19, 16), rlo = BITS(insn, 15, 12), rhi = BITS(insn, 11, 8), rm = insn & 15;
    uint32_t a = R(rn), b = R(rm);
    uint64_t acc = ((uint64_t)R(rhi) << 32) | R(rlo), r;
    switch (op1) {
    case 0: if (op2) break; r = (uint64_t)((int64_t)(int32_t)a * (int32_t)b); goto store;       /* SMULL */
    case 1: if (op2 != 0xf) break;                                                              /* SDIV */
        R(rhi) = b == 0 ? 0 : ((int32_t)a == INT32_MIN && (int32_t)b == -1) ? a : (uint32_t)((int32_t)a / (int32_t)b);
        return ARM32_EV_NONE;
    case 2: if (op2) break; r = (uint64_t)a * b; goto store;                                    /* UMULL */
    case 3: if (op2 != 0xf) break; R(rhi) = b ? a / b : 0; return ARM32_EV_NONE;               /* UDIV */
    case 4:
        if (op2 == 0) { r = acc + (uint64_t)((int64_t)(int32_t)a * (int32_t)b); goto store; }  /* SMLAL */
        if ((op2 & 0xc) == 8) { r = acc + (uint64_t)((int64_t)half(a, BIT(insn, 5)) * half(b, BIT(insn, 4))); goto store; } /* SMLALxy */
        if ((op2 & 0xe) == 0xc) {                                                               /* SMLALD */
            uint32_t bb = BIT(insn, 4) ? ror32(b, 16) : b;
            r = acc + (uint64_t)((int64_t)(int16_t)a * (int16_t)bb + (int64_t)((int32_t)a >> 16) * ((int32_t)bb >> 16));
            goto store;
        }
        break;
    case 5:
        if ((op2 & 0xe) == 0xc) {                                                               /* SMLSLD */
            uint32_t bb = BIT(insn, 4) ? ror32(b, 16) : b;
            r = acc + (uint64_t)((int64_t)(int16_t)a * (int16_t)bb - (int64_t)((int32_t)a >> 16) * ((int32_t)bb >> 16));
            goto store;
        }
        break;
    case 6:
        if (op2 == 0) { r = acc + (uint64_t)a * b; goto store; }                               /* UMLAL */
        if (op2 == 6) { r = (uint64_t)a * b + R(rlo) + R(rhi); goto store; }                   /* UMAAL */
        break;
    }
    return ARM32_EV_UNDEFINED;
store:
    R(rlo) = (uint32_t)r;
    R(rhi) = (uint32_t)(r >> 32);
    return ARM32_EV_NONE;
}

/* ---------------- coprocessor 15 (user-visible registers only) ---------------- */
static uint64_t arm32_timer_count(arm32_cpu *cpu)
{
    if (cpu->read_timer) return cpu->read_timer(cpu);
    if (cpu->read_cycles) return cpu->read_cycles(cpu);
    return cpu->insn_count;
}

static arm32_event cp15(arm32_cpu *cpu, uint32_t insn)
{
    unsigned l = BIT(insn, 20), opc1 = BITS(insn, 23, 21), crn = BITS(insn, 19, 16);
    unsigned rt = BITS(insn, 15, 12), opc2 = BITS(insn, 7, 5), crm = insn & 15;
    if (BIT(insn, 28)) return ARM32_EV_UNDEFINED;                 /* MCR2 / MRC2 / MCRR2 / MRRC2 */
    if ((insn & 0x0fe00000u) == 0x0c400000u) {                     /* MCRR / MRRC: 64-bit registers */
        unsigned rt2 = BITS(insn, 19, 16), op = BITS(insn, 7, 4);
        if (l && crm == 14 && op <= 1) {           /* MRRC p15, 1, ..., c14: CNTVCT; opc1 0: CNTPCT (same count) */
            uint64_t v = arm32_timer_count(cpu);
            R(rt) = (uint32_t)v;
            R(rt2) = (uint32_t)(v >> 32);
            return ARM32_EV_NONE;
        }
        return ARM32_EV_UNDEFINED;
    }
    if (BITS(insn, 27, 24) != 0xe || !BIT(insn, 4)) return ARM32_EV_UNDEFINED;
    if (opc1 == 0 && crn == 13 && crm == 0) {
        if (opc2 == 2) { if (l) R(rt) = cpu->tpidrurw; else cpu->tpidrurw = R(rt); return ARM32_EV_NONE; }
        if (opc2 == 3 && l) { R(rt) = cpu->tpidruro; return ARM32_EV_NONE; }
    }
    if (opc1 == 0 && crn == 14 && crm == 0 && opc2 == 0 && l) {   /* CNTFRQ */
        R(rt) = cpu->cntfrq ? cpu->cntfrq : 19200000u;
        return ARM32_EV_NONE;
    }
    if (opc1 == 0 && crn == 9 && (crm == 12 || crm == 13 || crm == 14)) {
        /* user-visible PMU (Windows enables PMUSERENR for its thread profiling, RtlReadThreadProfilingData):
         * the cycle counter and the event counters all read the host's virtual count; writes are ignored except
         * PMSELR, which reads back */
        if (crm == 12 && opc2 == 5) { if (l) R(rt) = cpu->pmselr; else cpu->pmselr = R(rt) & 31; return ARM32_EV_NONE; }
        if (crm == 13 && (opc2 == 0 || opc2 == 2)) {               /* PMCCNTR / PMXEVCNTR */
            if (l) R(rt) = cpu->read_cycles ? (uint32_t)cpu->read_cycles(cpu) : (uint32_t)cpu->insn_count;
            return ARM32_EV_NONE;
        }
        if (l) { R(rt) = 0; return ARM32_EV_NONE; }                /* PMCR, PMCNTEN*, PMOVSR, PMXEVTYPER, ... */
        return ARM32_EV_NONE;
    }
    return ARM32_EV_UNDEFINED;
}

/* ================================================================== */
arm32_event arm32_thumb32(arm32_cpu *cpu, exec_state *es, uint32_t insn)
{
    unsigned op1 = BITS(insn, 28, 27), op2 = BITS(insn, 26, 20), op = BIT(insn, 15);

    if (op1 == 1) {
        if ((op2 & 0x64) == 0x00) return ldm_stm(cpu, es, insn);
        if ((op2 & 0x64) == 0x04) return ldrd_strd_excl(cpu, es, insn);
        if ((op2 & 0x60) == 0x20) {          /* data processing (shifted register) */
            unsigned dop = BITS(insn, 24, 21), s = BIT(insn, 20);
            unsigned rn = BITS(insn, 19, 16), rd = BITS(insn, 11, 8), rm = insn & 15;
            unsigned imm5 = (BITS(insn, 14, 12) << 2) | BITS(insn, 7, 6), t, n, c;
            if (dop == 6) {                  /* PKHBT / PKHTB */
                unsigned tb = BIT(insn, 5);
                if (s || BIT(insn, 4)) return ARM32_EV_UNDEFINED;
                decode_imm_shift(tb << 1, imm5, &t, &n);
                uint32_t sh = shift_c(R(rm), t, n, 0, &c);
                R(rd) = tb ? (R(rn) & 0xffff0000u) | (sh & 0xffff) : (sh & 0xffff0000u) | (R(rn) & 0xffff);
                return ARM32_EV_NONE;
            }
            decode_imm_shift(BITS(insn, 5, 4), imm5, &t, &n);
            uint32_t b = shift_c(R(rm), t, n, flag_c(cpu), &c);
            return dp_op(cpu, es, dop, s, rn, rd, b, c);
        }
        return arm32_vfp_neon(cpu, es, insn, 1);   /* coprocessor / SIMD */
    }

    if (op1 == 2) {
        if (op == 0) {
            if ((op2 & 0x20) == 0) {         /* data processing (modified immediate) */
                unsigned c;
                uint32_t imm12 = (BIT(insn, 26) << 11) | (BITS(insn, 14, 12) << 8) | (insn & 0xff);
                uint32_t b = thumb_expand_imm_c(imm12, flag_c(cpu), &c);
                return dp_op(cpu, es, BITS(insn, 24, 21), BIT(insn, 20), BITS(insn, 19, 16),
                             BITS(insn, 11, 8), b, c);
            }
            return dp_plain_imm(cpu, es, insn);
        }
        return branch_misc(cpu, es, insn);
    }

    /* op1 == 3 */
    if ((op2 & 0x71) == 0x00 || (op2 & 0x67) == 0x01 || (op2 & 0x67) == 0x03 || (op2 & 0x67) == 0x05)
        return ldst_single(cpu, es, insn);
    if ((op2 & 0x71) == 0x10)                /* SIMD element / structure load/store */
        return arm32_vfp_neon(cpu, es, insn, 1);
    if ((op2 & 0x70) == 0x20) return dp_register(cpu, es, insn);
    if ((op2 & 0x78) == 0x30) return multiply(cpu, insn);
    if ((op2 & 0x78) == 0x38) return long_multiply(cpu, insn);
    if (op2 & 0x40)                          /* NEON data processing (U=1) or coprocessor: NEON is decoded first, */
        return arm32_vfp_neon(cpu, es, insn, 1);   /* its bits 11:8 = 1111 are not "coproc 15" (VPMIN.F32, VCVT) */
    return ARM32_EV_UNDEFINED;
}

/* coprocessor 15 accesses reached from the coprocessor space of op1 == 1 */
arm32_event arm32_cp15(arm32_cpu *cpu, uint32_t insn) { return cp15(cpu, insn); }

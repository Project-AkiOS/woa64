/*
 * A32 (ARM state) instructions as an ARMv8-A AArch32 EL0 program sees them: every encoding class of the A32 decode
 * tables, with the interworking rules of ARM state (a write of PC by a data-processing instruction or a load is
 * BXWritePC). The coprocessor, VFP and Advanced SIMD space is converted to its T32 layout and run by vfp.c.
 *
 * At EL0 these are UNDEFINED here: SWP / SWPB (removed in ARMv8), SETEND (SCTLR.SED), the exception returns
 * (SUBS PC, LR / LDM with ^ / RFE / ERET) and SRS, banked MRS / MSR and SPSR accesses, HVC / SMC / HLT, SB and
 * the ARMv8.1+ encodings. CPS is a NOP, as in User mode.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "arm32int.h"

#define PCV (es->pc + 8)
#define UNDEF() return ARM32_EV_UNDEFINED

static inline uint32_t rdreg(arm32_cpu *cpu, exec_state *es, unsigned n) { return n == 15 ? PCV : R(n); }
/* a register operand (PC reads as the instruction's address + 8, also where using it is UNPREDICTABLE) */
#define RD(n) rdreg(cpu, es, (n))

/* a result written where Rd = PC is UNPREDICTABLE (multiplies, media, extra loads, base write-back): a plain branch */
static inline void setr(arm32_cpu *cpu, exec_state *es, unsigned n, uint32_t v) {
    if (n == 15) branch_to(es, v); else R(n) = v;
}
#define SET(n, v) setr(cpu, es, (n), (v))

/* ALUWritePC and LoadWritePC in ARM state: both interwork */
static inline void wr_reg(arm32_cpu *cpu, exec_state *es, unsigned n, uint32_t v) {
    if (n == 15) bx_write_pc(cpu, es, v); else R(n) = v;
}

/* A32ExpandImm_C */
static uint32_t expand_imm_c(uint32_t imm12, unsigned cin, unsigned *cout) {
    unsigned rot = 2 * (imm12 >> 8);
    uint32_t v = ror32(imm12 & 0xff, rot);
    *cout = rot ? BIT(v, 31) : cin;
    return v;
}

/* ---------------- data processing (immediate, register, register-shifted register) ---------------- */
static arm32_event dp(arm32_cpu *cpu, exec_state *es, unsigned op, unsigned s, unsigned rn, unsigned rd,
                      uint32_t b, unsigned shc)
{
    uint32_t a = rdreg(cpu, es, rn), r;
    unsigned c = shc, v = BIT(CPSR, 28), cin = flag_c(cpu), logical = 0, test = 0;
    switch (op) {
    case 0x0: r = a & b; logical = 1; break;                    /* AND */
    case 0x1: r = a ^ b; logical = 1; break;                    /* EOR */
    case 0x2: r = addc(a, ~b, 1, &c, &v); break;                /* SUB */
    case 0x3: r = addc(~a, b, 1, &c, &v); break;                /* RSB */
    case 0x4: r = addc(a, b, 0, &c, &v); break;                 /* ADD */
    case 0x5: r = addc(a, b, cin, &c, &v); break;               /* ADC */
    case 0x6: r = addc(a, ~b, cin, &c, &v); break;              /* SBC */
    case 0x7: r = addc(~a, b, cin, &c, &v); break;              /* RSC */
    case 0x8: r = a & b; logical = 1; test = 1; break;          /* TST */
    case 0x9: r = a ^ b; logical = 1; test = 1; break;          /* TEQ */
    case 0xa: r = addc(a, ~b, 1, &c, &v); test = 1; break;      /* CMP */
    case 0xb: r = addc(a, b, 0, &c, &v); test = 1; break;       /* CMN */
    case 0xc: r = a | b; logical = 1; break;                    /* ORR */
    case 0xd: r = b; logical = 1; break;                        /* MOV and the shifts */
    case 0xe: r = a & ~b; logical = 1; break;                   /* BIC */
    default:  r = ~b; logical = 1; break;                       /* MVN */
    }
    if (!test) {
        if (rd == 15) {
            if (s) UNDEF();                                     /* SUBS PC, LR etc.: an exception return */
            bx_write_pc(cpu, es, r);
            return ARM32_EV_NONE;
        }
        R(rd) = r;
    }
    if (s) {
        if (logical) set_nzc(cpu, r, c); else set_nzcv(cpu, r, c, v);
    }
    return ARM32_EV_NONE;
}

/* ---------------- miscellaneous (cond 0001 0xx0 .... with bit 7 = 0) ---------------- */
static arm32_event misc(arm32_cpu *cpu, exec_state *es, uint32_t insn)
{
    unsigned op = BITS(insn, 22, 21), op2 = BITS(insn, 6, 4);
    unsigned rn = BITS(insn, 19, 16), rd = BITS(insn, 15, 12), rm = insn & 15;
    int q = 0;
    switch (op2) {
    case 0:
        if (BIT(insn, 9) || BIT(insn, 22)) UNDEF();             /* banked registers, SPSR */
        if (!(op & 1)) {                                        /* MRS Rd, APSR */
            SET(rd, (CPSR & 0xf80f0000u) | 0x10);       /* User mode; the execution state bits read as zero */
            return ARM32_EV_NONE;
        }
        {                                                       /* MSR APSR_<fields>, Rn: only nzcvq and g at EL0 */
            uint32_t val = RD(rm), mask = BITS(insn, 19, 16);
            if (mask & 8) CPSR = (CPSR & 0x07ffffffu) | (val & 0xf8000000u);
            if (mask & 4) CPSR = (CPSR & ~0x000f0000u) | (val & 0x000f0000u);
            return ARM32_EV_NONE;
        }
    case 1:
        if (op == 1) { bx_write_pc(cpu, es, RD(rm)); return ARM32_EV_NONE; }                /* BX */
        if (op == 3) { SET(rd, RD(rm) ? __builtin_clz(RD(rm)) : 32); return ARM32_EV_NONE; } /* CLZ */
        UNDEF();
    case 2:
        if (op == 1) { bx_write_pc(cpu, es, RD(rm)); return ARM32_EV_NONE; }                /* BXJ: as BX */
        UNDEF();
    case 3:
        if (op == 1) {                                                                      /* BLX (register) */
            uint32_t t = RD(rm);
            R(14) = es->pc + 4;
            bx_write_pc(cpu, es, t);
            return ARM32_EV_NONE;
        }
        UNDEF();
    case 4:                                                     /* CRC32 / CRC32C (bit 9) */
        if (op == 3) UNDEF();
        SET(rd, crc32_update(RD(rn), RD(rm), 8u << op, BIT(insn, 9)));
        return ARM32_EV_NONE;
    case 5: {                                                   /* QADD / QSUB / QDADD / QDSUB */
        int64_t x = (int32_t)RD(rm), y = (int32_t)RD(rn);
        if (op & 2) y = (int32_t)sat_signed(2 * y, 32, &q);
        SET(rd, sat_signed((op & 1) ? x - y : x + y, 32, &q));
        if (q) CPSR |= CPSR_Q;
        return ARM32_EV_NONE;
    }
    case 7:
        if (op == 1) {                                          /* BKPT */
            cpu->event_imm = (BITS(insn, 19, 8) << 4) | (insn & 15);
            return ARM32_EV_BKPT;
        }
        UNDEF();                                                /* HLT, HVC, SMC */
    }
    UNDEF();                                                    /* ERET and the rest */
}

/* halfword multiplies: cond 0001 0op0 Rd Ra Rm 1yx0 Rn */
static int32_t half(uint32_t v, unsigned top) { return top ? (int32_t)v >> 16 : (int16_t)v; }

static arm32_event mul_half(arm32_cpu *cpu, exec_state *es, uint32_t insn)
{
    unsigned op = BITS(insn, 22, 21), x = BIT(insn, 5), y = BIT(insn, 6);
    unsigned rd = BITS(insn, 19, 16), ra = BITS(insn, 15, 12), rm = BITS(insn, 11, 8), rn = insn & 15;
    switch (op) {
    case 0: {                                                   /* SMLA<x><y> */
        int64_t r = (int64_t)half(RD(rn), x) * half(RD(rm), y) + (int32_t)RD(ra);
        if (r != (int32_t)r) CPSR |= CPSR_Q;
        SET(rd, (uint32_t)r);
        return ARM32_EV_NONE;
    }
    case 1: {                                                   /* SMLAW<y> (x = 0) / SMULW<y> (x = 1) */
        int64_t r = ((int64_t)(int32_t)RD(rn) * half(RD(rm), y)) >> 16;
        if (!x) {
            r += (int32_t)RD(ra);
            if (r != (int32_t)r) CPSR |= CPSR_Q;
        }
        SET(rd, (uint32_t)r);
        return ARM32_EV_NONE;
    }
    case 2: {                                                   /* SMLAL<x><y>: RdHi = Rd, RdLo = Ra */
        uint64_t acc = ((uint64_t)RD(rd) << 32) | RD(ra);
        acc += (uint64_t)((int64_t)half(RD(rn), x) * half(RD(rm), y));
        SET(ra, (uint32_t)acc);
        SET(rd, (uint32_t)(acc >> 32));
        return ARM32_EV_NONE;
    }
    default:                                                    /* SMUL<x><y> */
        SET(rd, (uint32_t)(half(RD(rn), x) * half(RD(rm), y)));
        return ARM32_EV_NONE;
    }
}

/* ---------------- multiply (cond 0000 xxxx .... .... 1001) ---------------- */
static arm32_event multiply(arm32_cpu *cpu, exec_state *es, uint32_t insn)
{
    unsigned op = BITS(insn, 23, 21), s = BIT(insn, 20);
    unsigned rd = BITS(insn, 19, 16), ra = BITS(insn, 15, 12), rm = BITS(insn, 11, 8), rn = insn & 15;
    uint32_t a = RD(rn), b = RD(rm), r;
    uint64_t l;
    switch (op) {
    case 0: r = a * b; goto w32;                                /* MUL */
    case 1: r = a * b + RD(ra); goto w32;                       /* MLA */
    case 2:                                                     /* UMAAL */
        if (s) break;
        l = (uint64_t)a * b + RD(ra) + RD(rd);
        goto w64;
    case 3:                                                     /* MLS */
        if (s) break;
        SET(rd, RD(ra) - a * b);
        return ARM32_EV_NONE;
    case 4: l = (uint64_t)a * b; goto w64;                                                  /* UMULL */
    case 5: l = (uint64_t)a * b + (((uint64_t)RD(rd) << 32) | RD(ra)); goto w64;            /* UMLAL */
    case 6: l = (uint64_t)((int64_t)(int32_t)a * (int32_t)b); goto w64;                     /* SMULL */
    case 7: l = (uint64_t)((int64_t)(int32_t)a * (int32_t)b) + (((uint64_t)RD(rd) << 32) | RD(ra)); goto w64; /* SMLAL */
    }
    UNDEF();
w32:
    SET(rd, r);
    if (s) set_nz(cpu, r);
    return ARM32_EV_NONE;
w64:
    SET(ra, (uint32_t)l);                                       /* RdLo */
    SET(rd, (uint32_t)(l >> 32));                               /* RdHi */
    if (s) CPSR = (CPSR & ~(CPSR_N | CPSR_Z)) | ((uint32_t)(l >> 32) & CPSR_N) | (l ? 0 : CPSR_Z);
    return ARM32_EV_NONE;
}

/* ---------------- synchronization primitives (cond 0001 1xxx .... 11xx 1001 ....) ---------------- */
static arm32_event sync_prim(arm32_cpu *cpu, uint32_t insn)
{
    unsigned sz = BITS(insn, 22, 21), l = BIT(insn, 20), kind = BITS(insn, 9, 8);
    unsigned rn = BITS(insn, 19, 16), rd = BITS(insn, 15, 12), rt = insn & 15;
    static const unsigned bytes[4] = { 4, 8, 1, 2 };            /* word, doubleword, byte, halfword */
    unsigned n = bytes[sz];
    uint32_t a = R(rn);
    if (BITS(insn, 11, 10) != 3 || kind == 1) UNDEF();
    if (kind == 0) {                                            /* LDA / STL (and B / H): no doubleword form */
        if (sz == 1) UNDEF();
        if (l) {
            uint32_t v = n == 4 ? rd32(a) : n == 2 ? rd16(a) : rd8(a);
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            R(rd) = v;
        } else {
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            if (n == 4) wr32(a, R(rt)); else if (n == 2) wr16(a, (uint16_t)R(rt)); else wr8(a, (uint8_t)R(rt));
        }
        return ARM32_EV_NONE;
    }
    /* LDREX / STREX family (kind 3) and its acquire / release forms LDAEX / STLEX (kind 2): the compare-and-swap
     * monitor is sequentially consistent, which covers both */
    if (l) {
        if (n == 8) {                                           /* Rt must be even, Rt2 = Rt + 1 */
            if ((rd & 1) || rd == 14) UNDEF();
            arm32_excl_load(cpu, a, 8);
            R(rd) = (uint32_t)cpu->excl_val;
            R(rd + 1) = (uint32_t)(cpu->excl_val >> 32);
        } else {
            R(rd) = arm32_excl_load(cpu, a, n);
        }
    } else {                                                    /* Rd = status, Rt = value */
        uint64_t v = R(rt);
        if (n == 8) {
            if ((rt & 1) || rt == 14) UNDEF();
            v |= (uint64_t)R(rt + 1) << 32;
        }
        R(rd) = arm32_excl_store(cpu, a, n, v);
    }
    return ARM32_EV_NONE;
}

/* ---------------- extra loads / stores: halfword, signed byte / halfword, doubleword ---------------- */
static arm32_event ldst_extra(arm32_cpu *cpu, exec_state *es, uint32_t insn)
{
    unsigned p = BIT(insn, 24), u = BIT(insn, 23), i = BIT(insn, 22), w = BIT(insn, 21), l = BIT(insn, 20);
    unsigned rn = BITS(insn, 19, 16), rt = BITS(insn, 15, 12), op2 = BITS(insn, 6, 5);
    uint32_t off = i ? (BITS(insn, 11, 8) << 4) | (insn & 15) : RD(insn & 15);
    uint32_t base = rdreg(cpu, es, rn);
    uint32_t oa = u ? base + off : base - off, a = p ? oa : base;
    int wb = !p || w;
    int dual = !l && op2 >= 2;                                  /* LDRD (op2 = 2) / STRD (op2 = 3) */
    if (dual) {
        if ((rt & 1) || rt == 14 || (!p && w)) UNDEF();
        if (op2 == 2) {
            uint32_t v1 = rd32(a), v2 = rd32(a + 4);
            if (wb) SET(rn, oa);
            R(rt) = v1; R(rt + 1) = v2;
        } else {
            wr32(a, RD(rt)); wr32(a + 4, R(rt + 1));
            if (wb) SET(rn, oa);
        }
        return ARM32_EV_NONE;
    }
    if (!l) {                                                   /* STRH / STRHT */
        wr16(a, (uint16_t)RD(rt));
        if (wb) SET(rn, oa);
        return ARM32_EV_NONE;
    }
    uint32_t v;
    switch (op2) {
    case 1: v = rd16(a); break;                                 /* LDRH */
    case 2: v = (uint32_t)(int8_t)rd8(a); break;                /* LDRSB */
    default: v = (uint32_t)(int16_t)rd16(a); break;             /* LDRSH */
    }
    if (wb) SET(rn, oa);
    SET(rt, v);                                                 /* Rt = PC is UNPREDICTABLE */
    return ARM32_EV_NONE;
}

/* ---------------- load / store word and unsigned byte ---------------- */
static arm32_event ldst_word(arm32_cpu *cpu, exec_state *es, uint32_t insn)
{
    unsigned reg = BIT(insn, 25), p = BIT(insn, 24), u = BIT(insn, 23), byte = BIT(insn, 22), w = BIT(insn, 21);
    unsigned l = BIT(insn, 20), rn = BITS(insn, 19, 16), rt = BITS(insn, 15, 12);
    uint32_t off;
    if (reg) {
        unsigned t, n, c;
        decode_imm_shift(BITS(insn, 6, 5), BITS(insn, 11, 7), &t, &n);
        off = shift_c(RD(insn & 15), t, n, flag_c(cpu), &c);
    } else off = insn & 0xfff;
    uint32_t base = rdreg(cpu, es, rn);
    uint32_t oa = u ? base + off : base - off, a = p ? oa : base;
    int wb = !p || w;                                           /* P = 0, W = 1: LDRT / STRT, the same at EL0 */
    if (l) {
        uint32_t v = byte ? rd8(a) : rd32(a);
        if (wb) SET(rn, oa);
        if (byte) SET(rt, v); else wr_reg(cpu, es, rt, v);     /* LDR PC interworks; LDRB PC is UNPREDICTABLE */
    } else {
        uint32_t v = RD(rt);
        if (byte) wr8(a, (uint8_t)v); else wr32(a, v);
        if (wb) SET(rn, oa);
    }
    return ARM32_EV_NONE;
}

/* ---------------- media instructions (cond 011x xxxx .... .... xxx1) ---------------- */
static arm32_event media(arm32_cpu *cpu, exec_state *es, uint32_t insn)
{
    unsigned op1 = BITS(insn, 24, 20), op2 = BITS(insn, 7, 5);
    unsigned rn16 = BITS(insn, 19, 16), rd = BITS(insn, 15, 12), r8 = BITS(insn, 11, 8), rm = insn & 15;
    int q = 0;

    if ((op1 & 0x18) == 0x00) {                                 /* parallel add / subtract */
        static const signed char kind[8] = { 1, 2, 6, 5, 0, -1, -1, 4 };   /* ADD16 ASX SAX SUB16 ADD8 - - SUB8 */
        static const signed char mode[4] = { -1, 0, 1, 2 };                /* -, modular, saturating, halving */
        unsigned uns = BIT(op1, 2);
        uint32_t res;
        if (kind[op2] < 0 || mode[op1 & 3] < 0 || r8 != 15) UNDEF();
        if (!arm32_par_addsub(cpu, (unsigned)kind[op2], (unsigned)mode[op1 & 3], uns, RD(rn16), RD(rm), &res)) UNDEF();
        SET(rd, res);
        return ARM32_EV_NONE;
    }

    if ((op1 & 0x18) == 0x08) {                                 /* packing, unpacking, saturation, reversal */
        unsigned sub = op1 & 7;
        if (!(op2 & 1)) {
            unsigned imm5 = BITS(insn, 11, 7), t, n, c;
            if (sub == 0) {                                     /* PKHBT / PKHTB (bit 6) */
                unsigned tb = BIT(insn, 6);
                decode_imm_shift(tb << 1, imm5, &t, &n);
                uint32_t sh = shift_c(RD(rm), t, n, 0, &c);
                SET(rd, tb ? (RD(rn16) & 0xffff0000u) | (sh & 0xffff) : (sh & 0xffff0000u) | (RD(rn16) & 0xffff));
                return ARM32_EV_NONE;
            }
            if ((sub & 6) == 2 || (sub & 6) == 6) {             /* SSAT / USAT: sat_imm in bits 20:16 */
                unsigned sat = BITS(insn, 20, 16);
                decode_imm_shift(BIT(insn, 6) << 1, imm5, &t, &n);
                int32_t v = (int32_t)shift_c(RD(rm), t, n, 0, &c);
                SET(rd, (sub & 4) ? sat_unsigned(v, sat, &q) : sat_signed(v, sat + 1, &q));
                if (q) CPSR |= CPSR_Q;
                return ARM32_EV_NONE;
            }
            UNDEF();
        }
        if (op2 == 3) {                                         /* extend and add: Rn = 15 is the plain extend */
            uint32_t x = ror32(RD(rm), BITS(insn, 11, 10) * 8), base = rn16 == 15 ? 0 : RD(rn16), r;
            if (BITS(insn, 9, 8)) UNDEF();
            switch (sub) {
            case 0: r = (((base & 0xffff) + (uint32_t)(int8_t)x) & 0xffff) |
                        (((base >> 16) + (uint32_t)(int8_t)(x >> 16)) << 16); break;          /* SXTAB16 */
            case 2: r = base + (uint32_t)(int8_t)x; break;                                    /* SXTAB */
            case 3: r = base + (uint32_t)(int16_t)x; break;                                   /* SXTAH */
            case 4: r = (((base & 0xffff) + (x & 0xff)) & 0xffff) |
                        (((base >> 16) + ((x >> 16) & 0xff)) << 16); break;                   /* UXTAB16 */
            case 6: r = base + (x & 0xff); break;                                             /* UXTAB */
            case 7: r = base + (x & 0xffff); break;                                           /* UXTAH */
            default: UNDEF();
            }
            SET(rd, r);
            return ARM32_EV_NONE;
        }
        if (op2 == 5 && sub == 0) {                             /* SEL */
            if (r8 != 15) UNDEF();
            SET(rd, sel_ge(CPSR, RD(rn16), RD(rm)));
            return ARM32_EV_NONE;
        }
        if (op2 == 1 && (sub == 2 || sub == 6)) {               /* SSAT16 / USAT16: sat_imm in bits 19:16 */
            unsigned sat = rn16;
            int32_t lo = (int16_t)RD(rm), hi = (int32_t)RD(rm) >> 16;
            if (r8 != 15) UNDEF();
            if (sub == 2) SET(rd, (sat_signed(lo, sat + 1, &q) & 0xffff) | (sat_signed(hi, sat + 1, &q) << 16));
            else          SET(rd, (sat_unsigned(lo, sat, &q) & 0xffff) | (sat_unsigned(hi, sat, &q) << 16));
            if (q) CPSR |= CPSR_Q;
            return ARM32_EV_NONE;
        }
        if ((op2 == 1 || op2 == 5) && (sub == 3 || sub == 7)) { /* REV / REV16 / RBIT / REVSH */
            uint32_t x = RD(rm);
            if (rn16 != 15 || r8 != 15) UNDEF();
            if (sub == 3) SET(rd, op2 == 1 ? __builtin_bswap32(x) : rev16_32(x));
            else          SET(rd, op2 == 1 ? rbit32(x) : revsh32(x));
            return ARM32_EV_NONE;
        }
        UNDEF();
    }

    if ((op1 & 0x18) == 0x10) {                                 /* signed multiplies, divide */
        unsigned rdd = rn16, ra = rd, rmm = r8, rnn = rm;       /* Rd 19:16, Ra 15:12, Rm 11:8, Rn 3:0 */
        uint32_t a = RD(rnn), b = RD(rmm);
        switch (op1 & 7) {
        case 0: {                                               /* SMLAD / SMUAD, SMLSD / SMUSD; bit 5 swaps Rm */
            if (op2 >= 4) UNDEF();
            uint32_t bb = BIT(insn, 5) ? ror32(b, 16) : b;
            int64_t p1 = (int64_t)(int16_t)a * (int16_t)bb, p2 = (int64_t)((int32_t)a >> 16) * ((int32_t)bb >> 16);
            int64_t r = (op2 & 2 ? p1 - p2 : p1 + p2) + (ra == 15 ? 0 : (int32_t)RD(ra));
            if (r != (int32_t)r) CPSR |= CPSR_Q;
            SET(rdd, (uint32_t)r);
            return ARM32_EV_NONE;
        }
        case 1:                                                 /* SDIV */
            if (op2 || ra != 15) UNDEF();
            SET(rdd, b == 0 ? 0 : ((int32_t)a == INT32_MIN && (int32_t)b == -1) ? a : (uint32_t)((int32_t)a / (int32_t)b));
            return ARM32_EV_NONE;
        case 3:                                                 /* UDIV */
            if (op2 || ra != 15) UNDEF();
            SET(rdd, b ? a / b : 0);
            return ARM32_EV_NONE;
        case 4: {                                               /* SMLALD / SMLSLD: RdHi 19:16, RdLo 15:12 */
            if (op2 >= 4) UNDEF();
            uint32_t bb = BIT(insn, 5) ? ror32(b, 16) : b;
            int64_t p1 = (int64_t)(int16_t)a * (int16_t)bb, p2 = (int64_t)((int32_t)a >> 16) * ((int32_t)bb >> 16);
            uint64_t acc = ((uint64_t)RD(rdd) << 32) | RD(ra);
            acc += (uint64_t)(op2 & 2 ? p1 - p2 : p1 + p2);
            SET(ra, (uint32_t)acc);
            SET(rdd, (uint32_t)(acc >> 32));
            return ARM32_EV_NONE;
        }
        case 5: {                                               /* SMMLA / SMMUL (Ra = 15), SMMLS; bit 5 rounds */
            int64_t p = (int64_t)(int32_t)a * (int32_t)b, r;
            if (op2 <= 1) r = ((int64_t)(ra == 15 ? 0 : RD(ra)) << 32) + p;
            else if (op2 >= 6) r = ((int64_t)RD(ra) << 32) - p;
            else UNDEF();
            if (BIT(insn, 5)) r += 0x80000000LL;
            SET(rdd, (uint32_t)((uint64_t)r >> 32));
            return ARM32_EV_NONE;
        }
        }
        UNDEF();
    }

    /* op1 = 11xxx */
    if (op1 == 0x18 && op2 == 0) {                              /* USAD8 / USADA8 (Ra = 15: no accumulate) */
        uint32_t a = RD(rm), b = RD(r8), s = 0;
        for (int i = 0; i < 4; i++) {
            int d = (int)((a >> (8 * i)) & 0xff) - (int)((b >> (8 * i)) & 0xff);
            s += d < 0 ? -d : d;
        }
        SET(rn16, s + (rd == 15 ? 0 : RD(rd)));
        return ARM32_EV_NONE;
    }
    if ((op1 & 0x1e) == 0x1a && (op2 & 3) == 2) {               /* SBFX */
        unsigned lsb = BITS(insn, 11, 7), w = BITS(insn, 20, 16) + 1;
        if (lsb + w > 32) UNDEF();
        SET(rd, (uint32_t)sext(RD(rm) >> lsb, w));
        return ARM32_EV_NONE;
    }
    if ((op1 & 0x1e) == 0x1e && (op2 & 3) == 2) {               /* UBFX */
        unsigned lsb = BITS(insn, 11, 7), w = BITS(insn, 20, 16) + 1;
        if (lsb + w > 32) UNDEF();
        uint32_t x = RD(rm) >> lsb;
        SET(rd, w >= 32 ? x : (x & ((1u << w) - 1)));
        return ARM32_EV_NONE;
    }
    if ((op1 & 0x1e) == 0x1c && (op2 & 3) == 0) {               /* BFI / BFC (Rn = 15) */
        unsigned lsb = BITS(insn, 11, 7), msb = BITS(insn, 20, 16);
        if (msb < lsb) UNDEF();
        unsigned w = msb - lsb + 1;
        uint32_t mask = (w >= 32 ? 0xffffffffu : ((1u << w) - 1)) << lsb;
        uint32_t src = rm == 15 ? 0 : (RD(rm) << lsb);
        SET(rd, (RD(rd) & ~mask) | (src & mask));
        return ARM32_EV_NONE;
    }
    if (op1 == 0x1f && op2 == 7)                                /* UDF: permanently undefined */
        cpu->event_imm = (BITS(insn, 19, 8) << 4) | (insn & 15);
    UNDEF();
}

/* ---------------- load / store multiple ---------------- */
static arm32_event ldm_stm(arm32_cpu *cpu, exec_state *es, uint32_t insn)
{
    unsigned p = BIT(insn, 24), u = BIT(insn, 23), w = BIT(insn, 21), l = BIT(insn, 20), rn = BITS(insn, 19, 16);
    unsigned list = insn & 0xffff, cnt = __builtin_popcount(list);
    if (BIT(insn, 22) || !list) UNDEF();                        /* user registers / exception return; no registers */
    uint32_t base = RD(rn);
    uint32_t a = u ? base + (p ? 4 : 0) : base - 4 * cnt + (p ? 0 : 4);
    uint32_t wb = u ? base + 4 * cnt : base - 4 * cnt;
    if (l) {
        uint32_t vals[16], q = a;
        for (unsigned i = 0; i < 16; i++) if (list & (1u << i)) { vals[i] = rd32(q); q += 4; }
        if (w && !(list & (1u << rn))) SET(rn, wb);
        for (unsigned i = 0; i < 15; i++) if (list & (1u << i)) R(i) = vals[i];
        if (list & 0x8000) bx_write_pc(cpu, es, vals[15]);
    } else {
        uint32_t q = a;
        for (unsigned i = 0; i < 16; i++) if (list & (1u << i)) { wr32(q, RD(i)); q += 4; }
        if (w) SET(rn, wb);
    }
    return ARM32_EV_NONE;
}

/* ---------------- coprocessor, VFP and Advanced SIMD: run in the T32 layout ---------------- */
static arm32_event coproc(arm32_cpu *cpu, exec_state *es, uint32_t t32)
{
    exec_state e2 = *es;
    arm32_event ev;
    e2.pc = es->pc + 4;                                         /* vfp.c reads PC as pc + 4: ARM state's is pc + 8 */
    ev = arm32_vfp_neon(cpu, &e2, t32, 0);
    es->next_pc = e2.next_pc;
    es->branched = e2.branched;
    return ev;
}

/* ---------------- the unconditional space (cond = 1111) ---------------- */
static arm32_event uncond(arm32_cpu *cpu, exec_state *es, uint32_t insn)
{
    unsigned op1 = BITS(insn, 27, 20);
    if ((op1 & 0xe0) == 0x20)                                   /* Advanced SIMD data processing: 111U 1111 in T32 */
        return coproc(cpu, es, 0xef000000u | (BIT(insn, 24) << 28) | (insn & 0x00ffffffu));
    if ((op1 & 0xf1) == 0x40)                                   /* Advanced SIMD element / structure load / store */
        return coproc(cpu, es, 0xf9000000u | (insn & 0x00ffffffu));
    if (op1 == 0x10) {
        if (!BIT(insn, 16) && !BIT(insn, 5)) return ARM32_EV_NONE;   /* CPS: a NOP in User mode */
        UNDEF();                                                /* SETEND (SCTLR.SED) */
    }
    if (op1 == 0x57) {                                          /* CLREX, DSB, DMB, ISB */
        switch (BITS(insn, 7, 4)) {
        case 1: cpu->excl_size = 0; return ARM32_EV_NONE;
        case 4: case 5: case 6: __atomic_thread_fence(__ATOMIC_SEQ_CST); return ARM32_EV_NONE;
        }
        UNDEF();                                                /* SB (ARMv8.5) and the rest */
    }
    /* memory hints, NOPs here: PLI (imm 0100 x101, reg 0110 x101), PLD / PLDW (imm 0101 xx01, reg 0111 xx01),
     * the unallocated hints 0100 x001 / 0110 x001 */
    if ((op1 & 0xf7) == 0x45 || (op1 & 0xf3) == 0x51 || (op1 & 0xf7) == 0x41) return ARM32_EV_NONE;
    if (((op1 & 0xf7) == 0x65 || (op1 & 0xf3) == 0x71 || (op1 & 0xf7) == 0x61) && !BIT(insn, 4)) return ARM32_EV_NONE;
    if ((op1 & 0xe0) == 0xa0) {                                 /* BLX (immediate): to Thumb */
        uint32_t off = (BITS(insn, 23, 0) << 2) | (BIT(insn, 24) << 1);
        R(14) = es->pc + 4;
        CPSR |= CPSR_T;
        es->next_pc = PCV + sext(off, 26);
        es->branched = 1;
        return ARM32_EV_NONE;
    }
    if ((op1 & 0xe0) == 0xc0 || (op1 & 0xf0) == 0xe0)          /* LDC2 / STC2 / MCRR2 / CDP2 / MCR2: the ARMv8 */
        return coproc(cpu, es, insn);                           /* unconditional VFP (VSEL, VRINT*, ...) is here */
    UNDEF();                                                    /* SRS, RFE, ... */
}

/* ================================================================== */
arm32_event arm32_a32(arm32_cpu *cpu, exec_state *es, uint32_t insn)
{
    unsigned cond = insn >> 28;
    if (cond == 15) return uncond(cpu, es, insn);
    if (!cond_pass(CPSR, cond)) return ARM32_EV_NONE;

    switch (BITS(insn, 27, 25)) {
    case 0:
        if (BIT(insn, 4) && BIT(insn, 7)) {                    /* multiplies, synchronization, extra loads / stores */
            if (BITS(insn, 6, 5) == 0) {
                if (!BIT(insn, 24)) return multiply(cpu, es, insn);
                if (BIT(insn, 23)) return sync_prim(cpu, insn);
                UNDEF();                                        /* SWP / SWPB: not in ARMv8 */
            }
            return ldst_extra(cpu, es, insn);
        }
        if ((insn & 0x01900000u) == 0x01000000u) {              /* op 10xx with S = 0: miscellaneous */
            if (BIT(insn, 7)) return mul_half(cpu, es, insn);   /* bit 4 = 0 here */
            return misc(cpu, es, insn);
        }
        {                                                       /* data processing (register / register-shifted) */
            unsigned rm = insn & 15, t, n, c, cin = flag_c(cpu);
            uint32_t b;
            if (BIT(insn, 4)) {                                 /* shift by Rs<7:0> */
                b = shift_c(RD(rm), BITS(insn, 6, 5), RD(BITS(insn, 11, 8)) & 0xff, cin, &c);
            } else {
                decode_imm_shift(BITS(insn, 6, 5), BITS(insn, 11, 7), &t, &n);
                b = shift_c(rdreg(cpu, es, rm), t, n, cin, &c);
            }
            return dp(cpu, es, BITS(insn, 24, 21), BIT(insn, 20), BITS(insn, 19, 16), BITS(insn, 15, 12), b, c);
        }
    case 1:
        if ((insn & 0x01900000u) == 0x01000000u) {              /* MOVW / MOVT, MSR (immediate) and hints */
            unsigned rd = BITS(insn, 15, 12);
            uint32_t imm16 = (BITS(insn, 19, 16) << 12) | (insn & 0xfff);
            switch (BITS(insn, 22, 21)) {
            case 0: SET(rd, imm16); return ARM32_EV_NONE;                                   /* MOVW */
            case 2: SET(rd, (RD(rd) & 0xffff) | (imm16 << 16)); return ARM32_EV_NONE;        /* MOVT */
            case 1: {
                unsigned mask = BITS(insn, 19, 16), c;
                if (mask == 0) return ARM32_EV_NONE;            /* NOP YIELD WFE WFI SEV SEVL CSDB DBG, other hints */
                uint32_t v = expand_imm_c(insn & 0xfff, 0, &c);
                if (mask & 8) CPSR = (CPSR & 0x07ffffffu) | (v & 0xf8000000u);
                if (mask & 4) CPSR = (CPSR & ~0x000f0000u) | (v & 0x000f0000u);
                return ARM32_EV_NONE;
            }
            default: UNDEF();                                   /* MSR SPSR */
            }
        }
        {
            unsigned c;
            uint32_t b = expand_imm_c(insn & 0xfff, flag_c(cpu), &c);
            return dp(cpu, es, BITS(insn, 24, 21), BIT(insn, 20), BITS(insn, 19, 16), BITS(insn, 15, 12), b, c);
        }
    case 2:
        return ldst_word(cpu, es, insn);
    case 3:
        if (BIT(insn, 4)) return media(cpu, es, insn);
        return ldst_word(cpu, es, insn);
    case 4:
        return ldm_stm(cpu, es, insn);
    case 5:                                                     /* B / BL */
        if (BIT(insn, 24)) R(14) = es->pc + 4;
        branch_to(es, PCV + sext(BITS(insn, 23, 0) << 2, 26));
        return ARM32_EV_NONE;
    default:                                                    /* coprocessor space, SVC */
        if (BITS(insn, 27, 24) == 15) {
            cpu->event_imm = insn & 0xffffff;
            return ARM32_EV_SVC;
        }
        return coproc(cpu, es, (insn & 0x0fffffffu) | 0xe0000000u);
    }
}

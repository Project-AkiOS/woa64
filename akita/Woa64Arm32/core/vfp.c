/* VFPv3 + Advanced SIMD (NEON) subset for Thumb-2. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Implemented: VLDR/VSTR, VLDM/VSTM/VPUSH/VPOP, VMOV (core<->S, 2core<->D/2S, core<->scalar, imm, reg),
 * VMRS/VMSR, VDUP (core), VFP arithmetic (VMLA/VMLS/VNMLA/VNMLS/VMUL/VNMUL/VADD/VSUB/VDIV/VFMA/VFMS/
 * VFNMA/VFNMS), VABS/VNEG/VSQRT, VCMP/VCMPE, VCVT (f32<->f64, int<->fp, fixed<->fp), VCVTB/VCVTT (half),
 * ARMv8: VRINT{R,Z,X,A,N,P,M}, VSEL, VMAXNM/VMINNM, VCVT{A,N,P,M},
 * NEON: VLD1/VST1 (multiple, single lane, all lanes), 3-same logical ops (VAND/VBIC/VORR/VORN/VEOR/
 * VBSL/VBIT/VBIF), VADD/VSUB/VCEQ/VTST/VMAX/VMIN (integer), 1-reg modified immediate (VMOV/VMVN/VORR/VBIC),
 * VDUP (scalar), VEXT; everything else of NEON data processing is in neon.c.
 * Rounding, FZ, DN and the cumulative flags come from the host FPU in the guest's mode (fpenv.h).
 * Not implemented: floating-point exception traps.
 */
#include "arm32int.h"
#include "fpenv.h"
/* math via compiler builtins (lowered to FRINT*, FSQRT, FMADD with -fno-math-errno) */
#define nearbyint __builtin_nearbyint
#define ceil __builtin_ceil
#define floor __builtin_floor
#define trunc __builtin_trunc
#define sqrt __builtin_sqrt
#define sqrtf __builtin_sqrtf
#define fma __builtin_fma
#define fmaf __builtin_fmaf
static double pow2i(int e) { uint64_t b = (uint64_t)(1023 + e) << 52; double d; __builtin_memcpy(&d, &b, 8); return d; }

#define PCV (es->pc + 4)

static inline uint32_t *sreg(arm32_cpu *cpu, unsigned n) { return (uint32_t *)cpu->ctx->D + n; }
static inline float  getS(arm32_cpu *cpu, unsigned n) { float f; __builtin_memcpy(&f, sreg(cpu, n), 4); return f; }
static inline void   setS(arm32_cpu *cpu, unsigned n, float f) { __builtin_memcpy(sreg(cpu, n), &f, 4); }
static inline double getD(arm32_cpu *cpu, unsigned n) { double d; __builtin_memcpy(&d, &cpu->ctx->D[n], 8); return d; }
static inline void   setD(arm32_cpu *cpu, unsigned n, double d) { __builtin_memcpy(&cpu->ctx->D[n], &d, 8); }

/* register numbers: single = Vx:b, double = b:Vx */
#define SNUM(v, b) (((v) << 1) | (b))
#define DNUM(v, b) (((b) << 4) | (v))

/* ------------------------------------------------------------------ */
static void fp_compare(arm32_cpu *cpu, double a, double b)
{
    uint32_t f;
    if (a != a || b != b) f = 0x3;           /* unordered: C V */
    else if (a == b)      f = 0x6;           /* Z C */
    else if (a < b)       f = 0x8;           /* N */
    else                  f = 0x2;           /* C */
    FPSCR = (FPSCR & 0x0fffffffu) | (f << 28);
}

/* FPToFixed: round in rmode (FPR_*, fpenv.h; stays in double, as (int64_t)trunc(v) would fold into one raising
 * conversion), saturate to a bits-wide integer; NaN and saturation raise IOC, an in-range inexact result IXC */
static uint32_t fp_to_int(arm32_cpu *cpu, double v, int is_signed, unsigned rmode, unsigned bits)
{
    double hi = is_signed ? (double)((1ull << (bits - 1)) - 1) : (double)((1ull << bits) - 1);
    double lo = is_signed ? -(double)(1ull << (bits - 1)) : 0.0;
    if (v != v) { FPSCR |= 1; return 0; }
    double r = fp_round_int(v, rmode);
    if (r > hi) { FPSCR |= 1; return (uint32_t)(int64_t)hi; }
    if (r < lo) { FPSCR |= 1; return (uint32_t)(int64_t)lo; }
    if (r != v) FPSCR |= 0x10;
    return (uint32_t)(int64_t)r;
}

/* a conversion's source operand: with FPSCR.FZ a denormal reads as zero and raises IDC (the AArch64 host does that by
 * itself when it widens a single; the fixed-point path and other hosts need it here) */
static double cvt_src(arm32_cpu *cpu, unsigned dbl, unsigned r)
{
    int den;
    if (dbl) { uint64_t b = cpu->ctx->D[r]; den = !(b & 0x7ff0000000000000ull) && (b & 0x000fffffffffffffull); }
    else     { uint32_t b = *sreg(cpu, r);  den = !(b & 0x7f800000u) && (b & 0x007fffffu); }
    if (den && (FPSCR & (1u << 24))) {                    /* flushed to a zero of the operand's sign */
        FPSCR |= FPSCR_IDC;
        return (dbl ? cpu->ctx->D[r] >> 63 : *sreg(cpu, r) >> 31) ? -0.0 : 0.0;
    }
    return dbl ? getD(cpu, r) : (double)getS(cpu, r);
}

/* VFP data processing (A7.5, Table A7-16) */
static arm32_event vfp_dp(arm32_cpu *cpu, uint32_t insn)
{
    unsigned D = BIT(insn, 22), N = BIT(insn, 7), M = BIT(insn, 5), dbl = BIT(insn, 8);
    unsigned vd = BITS(insn, 15, 12), vn = BITS(insn, 19, 16), vm = insn & 15;
    unsigned opc1 = (BIT(insn, 23) << 2) | BITS(insn, 21, 20), opc3 = BITS(insn, 7, 6), op = BIT(insn, 6);
    unsigned d = dbl ? DNUM(vd, D) : SNUM(vd, D);
    unsigned n = dbl ? DNUM(vn, N) : SNUM(vn, N);
    unsigned m = dbl ? DNUM(vm, M) : SNUM(vm, M);
#define GET(r) (dbl ? getD(cpu, r) : (double)getS(cpu, r))
#define PUT(r, v) do { if (dbl) setD(cpu, r, (v)); else setS(cpu, r, (float)(v)); } while (0)
/* single-precision arithmetic must round in single precision */
#define ARITH(expr_d, expr_s) do { if (dbl) setD(cpu, d, (expr_d)); else setS(cpu, d, (expr_s)); } while (0)
    float sa = dbl ? 0 : getS(cpu, n), sb = dbl ? 0 : getS(cpu, m), sd = dbl ? 0 : getS(cpu, d);
    double da = dbl ? getD(cpu, n) : 0, db = dbl ? getD(cpu, m) : 0, dd = dbl ? getD(cpu, d) : 0;

    switch (opc1) {
    case 0: /* VMLA / VMLS */
        if (!op) ARITH(dd + da * db, sd + sa * sb); else ARITH(dd - da * db, sd - sa * sb);
        return ARM32_EV_NONE;
    case 1: /* VNMLS / VNMLA */
        if (!op) ARITH(-dd + da * db, -sd + sa * sb); else ARITH(-dd - da * db, -sd - sa * sb);
        return ARM32_EV_NONE;
    case 2: /* VMUL / VNMUL */
        if (!op) ARITH(da * db, sa * sb); else ARITH(-(da * db), -(sa * sb));
        return ARM32_EV_NONE;
    case 3: /* VADD / VSUB */
        if (!op) ARITH(da + db, sa + sb); else ARITH(da - db, sa - sb);
        return ARM32_EV_NONE;
    case 4: /* VDIV */
        if (op) break;
        ARITH(da / db, sa / sb);
        return ARM32_EV_NONE;
    case 5: /* VFNMS / VFNMA */
        if (!op) ARITH(fma(da, db, -dd), fmaf(sa, sb, -sd)); else ARITH(fma(-da, db, -dd), fmaf(-sa, sb, -sd));
        return ARM32_EV_NONE;
    case 6: /* VFMA / VFMS */
        if (!op) ARITH(fma(da, db, dd), fmaf(sa, sb, sd)); else ARITH(fma(-da, db, dd), fmaf(-sa, sb, sd));
        return ARM32_EV_NONE;
    case 7: break;
    }
    if (opc1 != 7) return ARM32_EV_UNDEFINED;

    if (!op) {                                   /* VMOV immediate (VFPExpandImm) */
        unsigned imm8 = (BITS(insn, 19, 16) << 4) | (insn & 15);
        unsigned sign = BIT(imm8, 7), b6 = BIT(imm8, 6);
        if (dbl) {
            uint64_t v = ((uint64_t)sign << 63) | ((uint64_t)(b6 ? 0x0ff : 0x400) << 54) |
                         ((uint64_t)(imm8 & 0x3f) << 48);
            /* exponent: NOT(b6):Replicate(b6,8):imm8<5:4> ; fraction imm8<3:0>:Zeros(48) */
            uint64_t e = ((uint64_t)!b6 << 10) | (b6 ? 0x3fcu : 0) | BITS(imm8, 5, 4);
            v = ((uint64_t)sign << 63) | (e << 52) | ((uint64_t)(imm8 & 15) << 48);
            cpu->ctx->D[d] = v;
        } else {
            uint32_t e = ((uint32_t)!b6 << 7) | (b6 ? 0x7cu : 0) | BITS(imm8, 5, 4);
            *sreg(cpu, d) = (sign << 31) | (e << 23) | ((imm8 & 15) << 19);
        }
        return ARM32_EV_NONE;
    }

    unsigned opc2 = vn;
    switch (opc2) {
    case 0:
        if (opc3 == 1) { if (dbl) cpu->ctx->D[d] = cpu->ctx->D[m]; else *sreg(cpu, d) = *sreg(cpu, m); return ARM32_EV_NONE; } /* VMOV reg */
        if (opc3 == 3) { if (dbl) cpu->ctx->D[d] = cpu->ctx->D[m] & ~(1ull << 63); else *sreg(cpu, d) = *sreg(cpu, m) & 0x7fffffffu; return ARM32_EV_NONE; } /* VABS */
        break;
    case 1:
        if (opc3 == 1) { if (dbl) cpu->ctx->D[d] = cpu->ctx->D[m] ^ (1ull << 63); else *sreg(cpu, d) = *sreg(cpu, m) ^ 0x80000000u; return ARM32_EV_NONE; } /* VNEG */
        if (opc3 == 3) { ARITH(sqrt(db), sqrtf(sb)); return ARM32_EV_NONE; }   /* VSQRT */
        break;
    case 4: case 5: {                            /* VCMP / VCMPE (with zero for opc2 = 5) */
        double a = GET(d), b = opc2 == 5 ? 0.0 : GET(m);
        if (BIT(insn, 7) && (a != a || b != b)) FPSCR |= 1;   /* VCMPE: any NaN is invalid (VCMP: signalling only) */
        fp_compare(cpu, a, b);
        return ARM32_EV_NONE;
    }
    case 2: case 3: {                            /* VCVTB / VCVTT: half <-> single / double (bit 7 = top half) */
        if (!op) break;
        unsigned top = BIT(insn, 7), dn = BIT(FPSCR, 25), ahp = BIT(FPSCR, 26);
        if (opc2 == 2) {                         /* from half (Sm) to Sd / Dd: exact */
            uint32_t w = *sreg(cpu, SNUM(vm, M));
            double v = fp_half_to_double((uint16_t)(top ? w >> 16 : w), &FPSCR, dn, ahp);
            if (dbl) setD(cpu, DNUM(vd, D), v); else setS(cpu, SNUM(vd, D), (float)v);
        } else {                                 /* to half in Sd, the other half kept; FPSCR rounding */
            double v = cvt_src(cpu, dbl, dbl ? DNUM(vm, M) : SNUM(vm, M));
            uint16_t h = fp_double_to_half(v, BITS(FPSCR, 23, 22), &FPSCR, dn, ahp);
            uint32_t *p = sreg(cpu, SNUM(vd, D));
            *p = top ? (*p & 0xffffu) | ((uint32_t)h << 16) : (*p & 0xffff0000u) | h;
        }
        return ARM32_EV_NONE;
    }
    case 6:                                      /* VRINTR (FPSCR rounding) / VRINTZ (bit 7): no inexact */
        if (!op) break;
        {
            double v = cvt_src(cpu, dbl, m), r = v != v ? v + 0.0 : fp_round_int(v, BIT(insn, 7) ? FPR_Z : BITS(FPSCR, 23, 22));
            PUT(d, r);
        }
        return ARM32_EV_NONE;
    case 7:
        if (opc3 == 1) {                         /* VRINTX: FPSCR rounding, inexact signalled */
            double v = cvt_src(cpu, dbl, m), r = v != v ? v + 0.0 : fp_round_int(v, BITS(FPSCR, 23, 22));
            if (r == r && r != v) FPSCR |= 0x10;
            PUT(d, r);
            return ARM32_EV_NONE;
        }
        if (opc3 != 3) break;                    /* VCVT double <-> single */
        if (dbl) setS(cpu, SNUM(vd, D), (float)getD(cpu, m));
        else     setD(cpu, DNUM(vd, D), (double)getS(cpu, m));
        return ARM32_EV_NONE;
    case 8: {                                    /* VCVT int -> fp; source always single reg */
        unsigned sm = SNUM(vm, M);
        uint32_t x = *sreg(cpu, sm);
        double v = BIT(insn, 7) ? (double)(int32_t)x : (double)x;
        PUT(d, v);
        return ARM32_EV_NONE;
    }
    case 12: case 13: {                          /* VCVT fp -> int; destination single */
        unsigned sdn = SNUM(vd, D);
        unsigned rmode = BIT(insn, 7) ? 3 : BITS(FPSCR, 23, 22);
        *sreg(cpu, sdn) = fp_to_int(cpu, cvt_src(cpu, dbl, m), opc2 == 13, rmode, 32);
        return ARM32_EV_NONE;
    }
    case 10: case 11: case 14: case 15: {        /* VCVT fixed-point <-> fp (in place) */
        unsigned to_fixed = BIT(insn, 18), uns = BIT(insn, 16), sx = BIT(insn, 7);
        unsigned size = sx ? 32 : 16;
        unsigned imm4i = ((insn & 15) << 1) | BIT(insn, 5);
        int frac = (int)size - (int)imm4i;
        if (frac < 0) return ARM32_EV_UNDEFINED;
        double scale = pow2i(frac);
        if (to_fixed) {
            /* FPToFixed scales exactly: a magnitude this large saturates anyway, so cap it before the host's
             * multiply could overflow (and raise OFC / IXC, which the instruction does not) */
            double v = cvt_src(cpu, dbl, d);
            if (__builtin_fabs(v) > 0x1p40) v = __builtin_copysign(0x1p40, v);
            uint32_t r = fp_to_int(cpu, v * scale, !uns, 3, size);
            /* the result extended to the register's width: Extend(result, 32 or 64, unsigned) */
            if (dbl) cpu->ctx->D[d] = uns ? (uint64_t)r : (uint64_t)(int64_t)(int32_t)r;
            else *sreg(cpu, d) = r;
        } else {
            uint32_t x = dbl ? (uint32_t)cpu->ctx->D[d] : *sreg(cpu, d);
            double v;
            if (size == 16) v = uns ? (double)(x & 0xffff) : (double)(int16_t)x;
            else            v = uns ? (double)x : (double)(int32_t)x;
            PUT(d, v / scale);
        }
        return ARM32_EV_NONE;
    }
    }
    return ARM32_EV_UNDEFINED;
#undef GET
#undef PUT
#undef ARITH
}

/* ARMv8 VFP in the unconditional space (1111 1110 ... 101x ...0 ....): VSEL, VMAXNM / VMINNM, VRINT{A,N,P,M},
 * VCVT{A,N,P,M}. Arithmetic follows FPSCR (FZ / DN on the host); the rounding mode comes from the encoding. */
static arm32_event vfp_v8(arm32_cpu *cpu, uint32_t insn)
{
    static const unsigned rm_map[4] = { FPR_A, FPR_N, FPR_P, FPR_M };
    unsigned D = BIT(insn, 22), N = BIT(insn, 7), M = BIT(insn, 5), dbl = BIT(insn, 8);
    unsigned vd = BITS(insn, 15, 12), vn = BITS(insn, 19, 16), vm = insn & 15;
    unsigned d = dbl ? DNUM(vd, D) : SNUM(vd, D), n = dbl ? DNUM(vn, N) : SNUM(vn, N), m = dbl ? DNUM(vm, M) : SNUM(vm, M);
    if ((insn & 0xff000010u) != 0xfe000000u) return ARM32_EV_UNDEFINED;
    if (!BIT(insn, 23)) {                                     /* VSEL<cc>: EQ VS GE GT */
        unsigned cc = BITS(insn, 21, 20), cond = (cc << 2) | ((BIT(cc, 1) ^ BIT(cc, 0)) << 1);
        if (BIT(insn, 6)) return ARM32_EV_UNDEFINED;
        unsigned s = cond_pass(CPSR, cond) ? n : m;
        if (dbl) cpu->ctx->D[d] = cpu->ctx->D[s]; else *sreg(cpu, d) = *sreg(cpu, s);
        return ARM32_EV_NONE;
    }
    if (BITS(insn, 21, 20) == 0) {                            /* VMAXNM / VMINNM (bit 6): a quiet NaN loses */
        if (dbl) setD(cpu, d, BIT(insn, 6) ? __builtin_fmin(getD(cpu, n), getD(cpu, m)) : __builtin_fmax(getD(cpu, n), getD(cpu, m)));
        else     setS(cpu, d, BIT(insn, 6) ? __builtin_fminf(getS(cpu, n), getS(cpu, m)) : __builtin_fmaxf(getS(cpu, n), getS(cpu, m)));
        return ARM32_EV_NONE;
    }
    if (BITS(insn, 21, 18) == 0xe && BITS(insn, 7, 6) == 1) { /* VRINTA / N / P / M: no inexact */
        double v = cvt_src(cpu, dbl, m), r = v != v ? v + 0.0 : fp_round_int(v, rm_map[BITS(insn, 17, 16)]);
        if (dbl) setD(cpu, d, r); else setS(cpu, d, (float)r);
        return ARM32_EV_NONE;
    }
    if (BITS(insn, 21, 18) == 0xf && BIT(insn, 6)) {          /* VCVTA / N / P / M to Sd; bit 7 = signed */
        *sreg(cpu, SNUM(vd, D)) = fp_to_int(cpu, cvt_src(cpu, dbl, m), BIT(insn, 7), rm_map[BITS(insn, 17, 16)], 32);
        return ARM32_EV_NONE;
    }
    return ARM32_EV_UNDEFINED;
}

/* ------------------------------------------------------------------ */
/* extension register load/store (VLDR/VSTR/VLDM/VSTM/VPUSH/VPOP) */
static arm32_event vfp_ldst(arm32_cpu *cpu, exec_state *es, uint32_t insn)
{
    unsigned p = BIT(insn, 24), u = BIT(insn, 23), D = BIT(insn, 22), w = BIT(insn, 21), l = BIT(insn, 20);
    unsigned rn = BITS(insn, 19, 16), vd = BITS(insn, 15, 12), dbl = BIT(insn, 8);
    uint32_t imm8 = insn & 0xff;
    uint32_t base = rn == 15 ? (PCV & ~3u) : R(rn);

    if (p && !w) {                                /* VLDR / VSTR */
        uint32_t a = u ? base + imm8 * 4 : base - imm8 * 4;
        if (dbl) {
            unsigned d = DNUM(vd, D);
            uint64_t lo, hi;
            if (l) { lo = rd32(a); hi = rd32(a + 4); cpu->ctx->D[d] = lo | (hi << 32); }
            else   { wr32(a, (uint32_t)cpu->ctx->D[d]); wr32(a + 4, (uint32_t)(cpu->ctx->D[d] >> 32)); }
        } else {
            unsigned s = SNUM(vd, D);
            if (l) *sreg(cpu, s) = rd32(a); else wr32(a, *sreg(cpu, s));
        }
        return ARM32_EV_NONE;
    }
    if (p == u && w) return ARM32_EV_UNDEFINED;
    /* VLDM / VSTM: IA (p=0,u=1) or DB (p=1,u=0, w=1) */
    uint32_t a = u ? base : base - imm8 * 4;
    if (dbl) {
        unsigned first = DNUM(vd, D), cnt = imm8 / 2;   /* odd imm8 = FLDMX/FSTMX: treat same */
        if (first + cnt > 32) return ARM32_EV_UNDEFINED;
        for (unsigned i = 0; i < cnt; i++) {
            uint32_t ea = a + 8 * i;
            if (l) cpu->ctx->D[first + i] = rd32(ea) | ((uint64_t)rd32(ea + 4) << 32);
            else { wr32(ea, (uint32_t)cpu->ctx->D[first + i]); wr32(ea + 4, (uint32_t)(cpu->ctx->D[first + i] >> 32)); }
        }
    } else {
        unsigned first = SNUM(vd, D), cnt = imm8;
        if (first + cnt > 32) return ARM32_EV_UNDEFINED;
        for (unsigned i = 0; i < cnt; i++) {
            if (l) *sreg(cpu, first + i) = rd32(a + 4 * i); else wr32(a + 4 * i, *sreg(cpu, first + i));
        }
    }
    if (w) R(rn) = u ? base + imm8 * 4 : base - imm8 * 4;
    return ARM32_EV_NONE;
}

/* ------------------------------------------------------------------ */
/* NEON element / structure loads and stores: VLD1-4 / VST1-4, all three forms
 * (multiple structures, single lane, single structure to all lanes). Alignment hints are ignored. */
static void elem_xfer(uint8_t *regs, unsigned dreg, unsigned lane, unsigned esz, uint32_t a, int load) {
    uint8_t *p = regs + (dreg & 31) * 8 + lane * esz;
    for (unsigned i = 0; i < esz; i++) { if (load) p[i] = rd8(a + i); else wr8(a + i, p[i]); }
}

static arm32_event neon_ldst(arm32_cpu *cpu, uint32_t insn)
{
    unsigned a_bit = BIT(insn, 23), l = BIT(insn, 21), D = BIT(insn, 22);
    unsigned rn = BITS(insn, 19, 16), vd = BITS(insn, 15, 12), rm = insn & 15;
    unsigned d = DNUM(vd, D);
    uint32_t addr = R(rn), bytes = 0;
    uint8_t *regs = (uint8_t *)cpu->ctx->D;

    if (!a_bit) {                                 /* multiple structures */
        unsigned type = BITS(insn, 11, 8), esz = 1u << BITS(insn, 7, 6);
        unsigned nelem, nregs, inc;               /* structure size, registers per element, spacing */
        switch (type) {
        case 7:  nelem = 1; nregs = 1; inc = 1; break;
        case 10: nelem = 1; nregs = 2; inc = 1; break;
        case 6:  nelem = 1; nregs = 3; inc = 1; break;
        case 2:  nelem = 1; nregs = 4; inc = 1; break;
        case 8:  nelem = 2; nregs = 1; inc = 1; break;
        case 9:  nelem = 2; nregs = 1; inc = 2; break;
        case 3:  nelem = 2; nregs = 2; inc = 2; break;
        case 4:  nelem = 3; nregs = 1; inc = 1; break;
        case 5:  nelem = 3; nregs = 1; inc = 2; break;
        case 0:  nelem = 4; nregs = 1; inc = 1; break;
        case 1:  nelem = 4; nregs = 1; inc = 2; break;
        default: return ARM32_EV_UNDEFINED;
        }
        unsigned align = BITS(insn, 5, 4);
        if (nelem > 1 && esz == 8) return ARM32_EV_UNDEFINED;
        if ((type == 7 || type == 6 || nelem == 3) && (align & 2)) return ARM32_EV_UNDEFINED;   /* align 128 or 256 */
        if ((type == 10 || type == 8 || type == 9) && align == 3) return ARM32_EV_UNDEFINED;   /* align 256 */
        unsigned lanes = 8 / esz;
        uint32_t a = addr;
        if (nelem == 1) {                         /* VLD1/VST1: registers in sequence */
            for (unsigned r = 0; r < nregs; r++)
                for (unsigned e = 0; e < lanes; e++) { elem_xfer(regs, d + r, e, esz, a, l); a += esz; }
        } else {
            /* VLD2 with type 3 is two VLD2 register pairs: {d, d+2} then {d+1, d+3} */
            for (unsigned r = 0; r < nregs; r++)
                for (unsigned e = 0; e < lanes; e++)
                    for (unsigned k = 0; k < nelem; k++) { elem_xfer(regs, d + r + k * inc, e, esz, a, l); a += esz; }
        }
        bytes = a - addr;
    } else {
        unsigned size = BITS(insn, 11, 10), nelem = BITS(insn, 9, 8) + 1;
        if (size == 3) {                          /* single structure to all lanes (load only) */
            if (!l) return ARM32_EV_UNDEFINED;
            unsigned esz = 1u << BITS(insn, 7, 6), t = BIT(insn, 5);
            if (esz == 8) { if (nelem != 4 || !BIT(insn, 4)) return ARM32_EV_UNDEFINED; esz = 4; }   /* VLD4.32 align 128 */
            else if (BIT(insn, 4) && ((nelem == 1 && esz == 1) || nelem == 3)) return ARM32_EV_UNDEFINED;   /* bad a */
            unsigned inc = (nelem == 1) ? 1 : (t ? 2 : 1);
            unsigned nreg1 = (nelem == 1) ? t + 1 : 1;
            for (unsigned k = 0; k < nelem; k++) {
                uint64_t v = 0;
                for (unsigned i = 0; i < esz; i++) v |= (uint64_t)rd8(addr + k * esz + i) << (8 * i);
                uint64_t rep = 0;
                for (unsigned i = 0; i < 8 / esz; i++) rep |= v << (8 * esz * i);
                if (nelem == 1) { for (unsigned r = 0; r < nreg1; r++) cpu->ctx->D[(d + r) & 31] = rep; }
                else cpu->ctx->D[(d + k * inc) & 31] = rep;
            }
            bytes = nelem * esz;
        } else {                                  /* single lane */
            unsigned esz = 1u << size, ia = BITS(insn, 7, 4), idx, inc = 1;
            static const uint8_t bad[4][3] = {                     /* index_align bits that must be clear, per n, size */
                { 0x1, 0x2, 0x4 }, { 0x0, 0x0, 0x2 }, { 0x1, 0x1, 0x3 }, { 0x0, 0x0, 0x0 } };
            if (ia & bad[nelem - 1][size]) return ARM32_EV_UNDEFINED;
            if ((nelem == 1 && size == 2 && ((ia & 3) == 1 || (ia & 3) == 2)) || (nelem == 4 && size == 2 && (ia & 3) == 3))
                return ARM32_EV_UNDEFINED;
            switch (size) {
            case 0: idx = ia >> 1; break;
            case 1: idx = ia >> 2; inc = (nelem > 1 && BIT(ia, 1)) ? 2 : 1; break;
            default: idx = ia >> 3; inc = (nelem > 1 && BIT(ia, 2)) ? 2 : 1; break;
            }
            for (unsigned k = 0; k < nelem; k++) elem_xfer(regs, d + k * inc, idx, esz, addr + k * esz, l);
            bytes = nelem * esz;
        }
    }
    if (rm != 15) R(rn) = addr + (rm == 13 ? bytes : R(rm));
    return ARM32_EV_NONE;
}

/* ------------------------------------------------------------------ */
static uint64_t adv_simd_expand_imm(unsigned op, unsigned cmode, unsigned imm8, int *ok)
{
    uint64_t i = imm8;
    *ok = 1;
    switch (cmode >> 1) {
    case 0: return (i << 32) | i;
    case 1: return (i << 40) | (i << 8);
    case 2: return (i << 48) | (i << 16);
    case 3: return (i << 56) | (i << 24);
    case 4: return (i << 48) | (i << 32) | (i << 16) | i;
    case 5: return (i << 56) | (i << 40) | (i << 24) | (i << 8);
    case 6:
        if (!(cmode & 1)) { uint64_t v = (i << 8) | 0xff; return (v << 32) | v; }
        else { uint64_t v = (i << 16) | 0xffff; return (v << 32) | v; }
    default:
        if (!(cmode & 1) && !op) { uint64_t r = 0; for (int k = 0; k < 8; k++) r |= i << (8 * k); return r; }
        if (!(cmode & 1) && op) { uint64_t r = 0; for (int k = 0; k < 8; k++) if (BIT(imm8, k)) r |= 0xffull << (8 * k); return r; }
        if ((cmode & 1) && !op) {
            uint32_t f = (BIT(imm8, 7) << 31) | ((uint32_t)!BIT(imm8, 6) << 30) |
                         (BIT(imm8, 6) ? 0x3e000000u : 0) | ((imm8 & 0x3f) << 19);
            return ((uint64_t)f << 32) | f;
        }
        *ok = 0; return 0;
    }
}

static uint64_t lane_op(uint64_t a, uint64_t b, unsigned esz_bits, int kind, int uns)
{
    uint64_t r = 0;
    uint64_t m = esz_bits == 64 ? ~0ull : ((1ull << esz_bits) - 1);
    for (unsigned sh = 0; sh < 64; sh += esz_bits) {
        uint64_t x = (a >> sh) & m, y = (b >> sh) & m, z;
        int64_t sx = (int64_t)(x << (64 - esz_bits)) >> (64 - esz_bits);
        int64_t sy = (int64_t)(y << (64 - esz_bits)) >> (64 - esz_bits);
        switch (kind) {
        case 0: z = x + y; break;                          /* VADD */
        case 1: z = x - y; break;                          /* VSUB */
        case 2: z = x == y ? m : 0; break;                 /* VCEQ */
        case 3: z = (x & y) ? m : 0; break;                /* VTST */
        case 4: z = uns ? (x > y ? x : y) : (uint64_t)(sx > sy ? sx : sy); break;   /* VMAX */
        case 5: z = uns ? (x < y ? x : y) : (uint64_t)(sx < sy ? sx : sy); break;   /* VMIN */
        case 6: z = uns ? (x > y ? m : 0) : (sx > sy ? m : 0); break;               /* VCGT */
        case 7: z = uns ? (x >= y ? m : 0) : (sx >= sy ? m : 0); break;             /* VCGE */
        default: z = 0;
        }
        r |= (z & m) << sh;
    }
    return r;
}

arm32_event arm32_neon_dp(arm32_cpu *cpu, uint32_t a32);   /* neon.c */

/* NEON data processing fast paths. insn is in the A32 layout with U at bit 24. */
static arm32_event neon_dp(arm32_cpu *cpu, uint32_t a32)
{
    unsigned U = BIT(a32, 24), D = BIT(a32, 22), N = BIT(a32, 7), Q = BIT(a32, 6), M = BIT(a32, 5);
    unsigned vd = BITS(a32, 15, 12), vn = BITS(a32, 19, 16), vm = a32 & 15;
    unsigned d = DNUM(vd, D), n = DNUM(vn, N), m = DNUM(vm, M);
    unsigned regs = Q ? 2 : 1;
    uint64_t *Dr = cpu->ctx->D;

    if (!BIT(a32, 23)) {                          /* 3 registers same length */
        if (Q && ((d | n | m) & 1)) return ARM32_EV_UNDEFINED;
        unsigned A = BITS(a32, 11, 8), B = BIT(a32, 4), C = BITS(a32, 21, 20);
        unsigned esz = 8u << C;
        for (unsigned r = 0; r < regs; r++) {
            uint64_t x = Dr[n + r], y = Dr[m + r], dv = Dr[d + r], res;
            if (A == 1 && B == 1) {               /* logical */
                switch ((U << 2) | C) {
                case 0: res = x & y; break;       /* VAND */
                case 1: res = x & ~y; break;      /* VBIC */
                case 2: res = x | y; break;       /* VORR / VMOV */
                case 3: res = x | ~y; break;      /* VORN */
                case 4: res = x ^ y; break;       /* VEOR */
                case 5: res = (dv & x) | (~dv & y); break;   /* VBSL */
                case 6: res = (x & y) | (dv & ~y); break;    /* VBIT */
                default: res = (dv & y) | (x & ~y); break;   /* VBIF */
                }
            } else if (A == 8 && B == 0) res = lane_op(x, y, esz, U ? 1 : 0, U);      /* VADD/VSUB */
            else if (A == 8 && B == 1) res = lane_op(x, y, esz, U ? 2 : 3, U);        /* VTST/VCEQ */
            else if (A == 6) res = lane_op(x, y, esz, B ? 5 : 4, U);                  /* VMAX/VMIN */
            else if (A == 3) res = lane_op(x, y, esz, B ? 7 : 6, U);                  /* VCGT/VCGE */
            else return arm32_neon_dp(cpu, a32);  /* first lane: nothing written yet */
            Dr[d + r] = res;
        }
        return ARM32_EV_NONE;
    }
    /* 1 register + modified immediate: bit 23 = 1, bits 21:19 = 000, bit 7 = 0, bit 4 = 1 */
    if (BITS(a32, 21, 19) == 0 && BIT(a32, 4) && !BIT(a32, 7)) {
        unsigned imm8 = (U << 7) | (BITS(a32, 18, 16) << 4) | (a32 & 15);
        unsigned cmode = BITS(a32, 11, 8), op = BIT(a32, 5);
        int ok;
        uint64_t imm = adv_simd_expand_imm(op, cmode, imm8, &ok);
        if (!ok) return ARM32_EV_UNDEFINED;
        int is_orr_bic = (cmode < 12) && (cmode & 1);
        if (Q && (d & 1)) return ARM32_EV_UNDEFINED;
        for (unsigned r = 0; r < regs; r++) {
            if (!is_orr_bic) Dr[d + r] = (op && cmode != 14) ? ~imm : imm;   /* VMOV / VMVN */
            else if (!op) Dr[d + r] |= imm;                                    /* VORR */
            else Dr[d + r] &= ~imm;                                            /* VBIC */
        }
        return ARM32_EV_NONE;
    }
    /* VEXT: U=0, bit 23=1, bits 21:20 = 11, bit 4 = 0 */
    if (!U && BITS(a32, 21, 20) == 3 && !BIT(a32, 4)) {
        unsigned imm4 = BITS(a32, 11, 8), nb = regs * 8;
        if (!Q && imm4 > 7) return ARM32_EV_UNDEFINED;
        uint8_t src[32], out[16];
        __builtin_memcpy(src, &Dr[n], nb);
        __builtin_memcpy(src + nb, &Dr[m], nb);
        for (unsigned i = 0; i < nb; i++) out[i] = src[i + imm4];
        __builtin_memcpy(&Dr[d], out, nb);
        return ARM32_EV_NONE;
    }
    /* VDUP (scalar): U=1, bits 21:20 = 11, bits 11:7 = 11000 */
    if (U && BITS(a32, 21, 20) == 3 && BITS(a32, 11, 7) == 0x18 && !BIT(a32, 4)) {
        unsigned imm4 = BITS(a32, 19, 16), esz, idx;
        if (imm4 & 1) { esz = 1; idx = imm4 >> 1; }
        else if (imm4 & 2) { esz = 2; idx = imm4 >> 2; }
        else if (imm4 & 4) { esz = 4; idx = imm4 >> 3; }
        else return ARM32_EV_UNDEFINED;
        unsigned mm = DNUM(vm, M);
        uint64_t v = 0;
        __builtin_memcpy(&v, (uint8_t *)&Dr[mm] + idx * esz, esz);
        uint64_t rep = 0;
        for (unsigned i = 0; i < 8 / esz; i++) rep |= v << (8 * esz * i);
        for (unsigned r = 0; r < regs; r++) Dr[d + r] = rep;
        return ARM32_EV_NONE;
    }
    return arm32_neon_dp(cpu, a32);               /* the rest: neon.c */
}

/* ------------------------------------------------------------------ */
arm32_event arm32_cp15(arm32_cpu *cpu, uint32_t insn);

arm32_event arm32_vfp_neon(arm32_cpu *cpu, exec_state *es, uint32_t insn, int thumb)
{
    (void)thumb;
    /* Advanced SIMD data processing: Thumb 111U 1111 ... -> A32 1111 001U ... */
    if ((insn & 0xef000000u) == 0xef000000u) {
        uint32_t a32 = 0xf2000000u | (BIT(insn, 28) << 24) | (insn & 0x00ffffffu);
        return neon_dp(cpu, a32);
    }
    /* Advanced SIMD element/structure load/store: Thumb 1111 1001 xxx0 */
    if ((insn & 0xff100000u) == 0xf9000000u) return neon_ldst(cpu, insn);

    unsigned coproc = BITS(insn, 11, 8);
    if (coproc == 15 && ((insn & 0xef000000u) == 0xee000000u || (insn & 0xefe00000u) == 0xec400000u))
        return arm32_cp15(cpu, insn);                       /* MCR/MRC and MCRR/MRRC */
    if ((coproc & 0xe) != 0xa) return ARM32_EV_UNDEFINED;
    if (BIT(insn, 28)) return vfp_v8(cpu, insn);            /* 0xFxxx: the ARMv8 unconditional VFP instructions */

    /* 64-bit transfers: 1110 1100 010x */
    if ((insn & 0xffe00000u) == 0xec400000u) {
        unsigned op = BIT(insn, 20), rt2 = BITS(insn, 19, 16), rt = BITS(insn, 15, 12);
        unsigned M = BIT(insn, 5), vm = insn & 15;
        if ((insn & 0xd0) != 0x10) return ARM32_EV_UNDEFINED;
        if (BIT(insn, 8)) {                                   /* D register */
            unsigned dm = DNUM(vm, M);
            if (op) { R(rt) = (uint32_t)cpu->ctx->D[dm]; R(rt2) = (uint32_t)(cpu->ctx->D[dm] >> 32); }
            else cpu->ctx->D[dm] = R(rt) | ((uint64_t)R(rt2) << 32);
        } else {                                              /* two S registers */
            unsigned sm = SNUM(vm, M);
            if (sm == 31) return ARM32_EV_UNDEFINED;
            if (op) { R(rt) = *sreg(cpu, sm); R(rt2) = *sreg(cpu, sm + 1); }
            else { *sreg(cpu, sm) = R(rt); *sreg(cpu, sm + 1) = R(rt2); }
        }
        return ARM32_EV_NONE;
    }
    /* extension register load/store: 1110 110x */
    if ((insn & 0xfe000000u) == 0xec000000u) return vfp_ldst(cpu, es, insn);

    /* 1110 1110: data processing or 8/16/32-bit transfers */
    if ((insn & 0xff000000u) != 0xee000000u) return ARM32_EV_UNDEFINED;
    if (!BIT(insn, 4)) return vfp_dp(cpu, insn);

    unsigned l = BIT(insn, 20), a = BITS(insn, 23, 21), c = BIT(insn, 8), rt = BITS(insn, 15, 12);
    if (!c) {
        if (a == 0) {                                         /* VMOV core <-> single */
            unsigned sn = SNUM(BITS(insn, 19, 16), BIT(insn, 7));
            if (l) R(rt) = *sreg(cpu, sn); else *sreg(cpu, sn) = R(rt);
            return ARM32_EV_NONE;
        }
        if (a == 7) {                                         /* VMSR / VMRS */
            unsigned reg = BITS(insn, 19, 16);
            if (l) {
                uint32_t v;
                if (reg == 1) { FPSCR |= host_fp_flags(); v = FPSCR; }   /* the host holds the cumulative flags */
                else if (reg == 0) v = 0x410330c0u;           /* FPSID: VFPv3 (informational) */
                else if (reg == 5) v = 0x00000043u;           /* MVFR2: VRINT / VSEL / VMAXNM / VCVT{A,N,P,M}, NEON v8 FP */
                else if (reg == 6) v = 0x12111111u;           /* MVFR1: FPHP 2 = half <-> single and double */
                else if (reg == 7) v = 0x10110222u;           /* MVFR0 */
                else return ARM32_EV_UNDEFINED;
                if (rt == 15) CPSR = (CPSR & 0x0fffffffu) | (FPSCR & 0xf0000000u);
                else R(rt) = v;
            } else {
                if (reg != 1) return ARM32_EV_UNDEFINED;
                FPSCR = R(rt);                                /* its flags as written, its mode to the host */
                host_fp_clear();
                host_fp_mode(FPSCR);
            }
            return ARM32_EV_NONE;
        }
        return ARM32_EV_UNDEFINED;
    }
    /* c == 1: core <-> scalar, VDUP */
    if (!l) {
        if (BIT(insn, 23)) {                                  /* VDUP (core) */
            unsigned b = BIT(insn, 22), e = BIT(insn, 5), Q = BIT(insn, 21);
            unsigned d = DNUM(BITS(insn, 19, 16), BIT(insn, 7));
            uint64_t v = R(rt), rep;
            if (BIT(insn, 6) || (Q && (d & 1))) return ARM32_EV_UNDEFINED;
            if (b && !e)       rep = (v & 0xff) * 0x0101010101010101ull;
            else if (!b && e)  rep = (v & 0xffff) * 0x0001000100010001ull;
            else if (!b && !e) rep = (v & 0xffffffffu) * 0x0000000100000001ull;
            else return ARM32_EV_UNDEFINED;
            cpu->ctx->D[d] = rep;
            if (Q) cpu->ctx->D[d + 1] = rep;
            return ARM32_EV_NONE;
        }
        /* VMOV core -> scalar */
        unsigned d = DNUM(BITS(insn, 19, 16), BIT(insn, 7));
        unsigned opc = (BITS(insn, 22, 21) << 2) | BITS(insn, 6, 5);
        uint8_t *p = (uint8_t *)&cpu->ctx->D[d];
        if (opc & 8)       p[opc & 7] = (uint8_t)R(rt);
        else if (opc & 1)  { uint16_t h = (uint16_t)R(rt); __builtin_memcpy(p + ((opc >> 1) & 3) * 2, &h, 2); }
        else if (!(opc & 2)) { uint32_t w = R(rt); __builtin_memcpy(p + ((opc >> 2) & 1) * 4, &w, 4); }
        else return ARM32_EV_UNDEFINED;
        return ARM32_EV_NONE;
    }
    {                                                         /* VMOV scalar -> core */
        unsigned n = DNUM(BITS(insn, 19, 16), BIT(insn, 7)), u = BIT(insn, 23);
        unsigned opc = (BITS(insn, 22, 21) << 2) | BITS(insn, 6, 5);
        uint8_t *p = (uint8_t *)&cpu->ctx->D[n];
        if (opc & 8) { uint8_t b = p[opc & 7]; R(rt) = u ? b : (uint32_t)(int8_t)b; }
        else if (opc & 1) { uint16_t h; __builtin_memcpy(&h, p + ((opc >> 1) & 3) * 2, 2); R(rt) = u ? h : (uint32_t)(int16_t)h; }
        else if (!(opc & 2) && !u) { uint32_t w; __builtin_memcpy(&w, p + ((opc >> 2) & 1) * 4, 4); R(rt) = w; }
        else return ARM32_EV_UNDEFINED;
        return ARM32_EV_NONE;
    }
}

/* the block engine's entries (block.c): the same semantics without the decoding */
uint32_t arm32_vfp_to_int(arm32_cpu *cpu, unsigned dbl, unsigned r, int is_signed, unsigned rmode)
{
    return fp_to_int(cpu, cvt_src(cpu, dbl, r), is_signed, rmode, 32);
}
arm32_event arm32_neon_dp_a32(arm32_cpu *cpu, uint32_t a32) { return neon_dp(cpu, a32); }

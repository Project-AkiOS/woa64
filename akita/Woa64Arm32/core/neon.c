/* Advanced SIMD (NEON) data processing beyond the fast paths in vfp.c. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * arm32_neon_dp() takes the instruction in the A32 layout (1111 001U ...; Thumb's 111U 1111 is converted by the
 * caller) and covers, per the ARMv7-A ARM (A7.4):
 *   3 registers same length: VHADD/VRHADD/VHSUB, VQADD/VQSUB, VSHL/VQSHL/VRSHL/VQRSHL (register), VABD/VABA,
 *     VMLA/VMLS/VMUL (integer, VMUL.P8), VPMAX/VPMIN/VPADD, VQDMULH/VQRDMULH, and the F32 forms VADD/VSUB/VPADD/
 *     VABD/VMLA/VMLS/VMUL/VFMA/VFMS/VCEQ/VCGE/VCGT/VACGE/VACGT/VMAX/VMIN/VPMAX/VPMIN/VRECPS/VRSQRTS, VMAXNM/VMINNM
 *   2 registers and shift: VSHR/VSRA/VRSHR/VRSRA/VSRI/VSHL/VSLI/VQSHL/VQSHLU, VSHRN/VRSHRN/VQ(R)SHR(U)N,
 *     VSHLL/VMOVL, VCVT fixed<->F32
 *   3 registers different lengths: VADDL/VADDW/VSUBL/VSUBW, V(R)ADDHN/V(R)SUBHN, VABAL/VABDL, VMLAL/VMLSL/VMULL
 *     (VMULL.P8), VQDMLAL/VQDMLSL/VQDMULL
 *   2 registers and a scalar: VMLA/VMLS/VMUL (integer, F32), VMLAL/VMLSL/VMULL, VQDMLAL/VQDMLSL/VQDMULL,
 *     VQDMULH/VQRDMULH
 *   2 registers miscellaneous: VREV16/32/64, VPADDL/VPADAL, VCLS/VCLZ/VCNT/VMVN, VQABS/VQNEG, compares with zero,
 *     VABS/VNEG (integer, F32), VSWP/VTRN/VUZP/VZIP, VMOVN/VQMOVN/VQMOVUN, VSHLL (maximum shift), VRECPE/VRSQRTE
 *     (the hardware's 8-bit estimates), VCVT F32<->S32/U32, VCVT F16<->F32, and ARMv8 VRINT{N,X,A,Z,M,P} and
 *     VCVT{A,N,P,M}
 *   VTBL/VTBX
 * Saturation sets FPSCR.QC. F32 lanes follow the standard FPSCR value (flush-to-zero, default NaN, nearest).
 */
#include "arm32int.h"
#include "fpenv.h"

#define DN(v, b) (((b) << 4) | (v))
#define FPSCR_QC (1u << 27)

int arm32_crypto3(arm32_cpu *cpu, uint32_t a32);                       /* crypto.c */
int arm32_crypto2(arm32_cpu *cpu, uint32_t a32);
void arm32_pmull64(arm32_cpu *cpu, unsigned d, unsigned n, unsigned m);

typedef struct { uint8_t b[32]; } vec;      /* up to two Q registers' worth (pairwise / table ops) */

static void vget(arm32_cpu *cpu, vec *v, unsigned d, unsigned nregs) { __builtin_memcpy(v->b, &cpu->ctx->D[d], nregs * 8); }
static void vput(arm32_cpu *cpu, const vec *v, unsigned d, unsigned nregs) { __builtin_memcpy(&cpu->ctx->D[d], v->b, nregs * 8); }

static uint64_t ul(const vec *v, unsigned i, unsigned e)           /* lane i, e bytes, zero-extended */
{
    uint64_t x = 0;
    __builtin_memcpy(&x, v->b + i * e, e);
    return x;
}
static int64_t sl(const vec *v, unsigned i, unsigned e)            /* sign-extended */
{
    uint64_t x = ul(v, i, e);
    return e == 8 ? (int64_t)x : (int64_t)(x << (64 - 8 * e)) >> (64 - 8 * e);
}
static uint64_t lx(const vec *v, unsigned i, unsigned e, int uns) { return uns ? ul(v, i, e) : (uint64_t)sl(v, i, e); }
static void setl(vec *v, unsigned i, unsigned e, uint64_t x) { __builtin_memcpy(v->b + i * e, &x, e); }
static float fl(const vec *v, unsigned i) { float f; __builtin_memcpy(&f, v->b + i * 4, 4); return f; }
static void setf(vec *v, unsigned i, float f) { __builtin_memcpy(v->b + i * 4, &f, 4); }

/* saturate a wide value to e bytes, signed or unsigned; sets QC */
static uint64_t sat(arm32_cpu *cpu, __int128 x, unsigned e, int uns)
{
    __int128 lo, hi;
    if (uns) { lo = 0; hi = e == 8 ? (__int128)~0ull : (__int128)((1ull << (8 * e)) - 1); }
    else { hi = e == 8 ? (__int128)INT64_MAX : (__int128)((1ll << (8 * e - 1)) - 1); lo = -hi - 1; }
    if (x > hi) { FPSCR |= FPSCR_QC; return (uint64_t)hi; }
    if (x < lo) { FPSCR |= FPSCR_QC; return (uint64_t)lo; }
    return (uint64_t)x;
}

static __int128 wide(uint64_t x, unsigned e, int uns)
{
    if (uns) return (__int128)(e == 8 ? x : (x & ((1ull << (8 * e)) - 1)));
    return e == 8 ? (__int128)(int64_t)x : (__int128)((int64_t)(x << (64 - 8 * e)) >> (64 - 8 * e));
}

/* shift by a signed amount (VSHL family): positive = left, negative = right; rounding / saturation optional */
static uint64_t shift_by(arm32_cpu *cpu, uint64_t x, int sh, unsigned e, int uns, int rnd, int satur)
{
    __int128 v = wide(x, e, uns), r;
    unsigned bits = 8 * e;
    if (sh >= 0) {
        if (!satur) return sh >= 64 ? 0 : x << sh;
        if ((unsigned)sh >= bits) r = v == 0 ? 0 : v > 0 ? ((__int128)1 << 100) : -((__int128)1 << 100);
        else r = v * ((__int128)1 << sh);
    } else {
        unsigned n = (unsigned)(-sh);
        if (n > bits + 1) n = bits + 1;
        if (rnd) v += (__int128)1 << (n - 1);
        r = v >> n;
    }
    if (satur) return sat(cpu, r, e, uns);
    return (uint64_t)r;
}

/* ---------------------------------------------------------------- F32 lanes: the standard FPSCR value
 * Advanced SIMD floating point ignores FPSCR's mode: denormal inputs and results are flushed to zero (FZ), any NaN
 * result is the default NaN (DN), rounding is to nearest. fin() / fout() do FZ and DN in software (portable, and
 * right whatever the host's FZ / DN are); neon_fp_begin() / _end() put the host in that mode when the guest
 * chose another one for its VFP code. Cumulative flags accumulate in the host (fpenv.h). */
static uint32_t fbits(float f) { uint32_t u; __builtin_memcpy(&u, &f, 4); return u; }
static float bitsf(uint32_t u) { float f; __builtin_memcpy(&f, &u, 4); return f; }
static int fnan(float f) { return f != f; }
static int fdenorm(uint32_t u) { return !(u & 0x7f800000u) && (u & 0x007fffffu); }
static float fin(arm32_cpu *cpu, float f)
{
    uint32_t u = fbits(f);
    if (fdenorm(u)) { FPSCR |= FPSCR_IDC; return bitsf(u & 0x80000000u); }
    return f;
}
static float fout(arm32_cpu *cpu, float f)
{
    uint32_t u = fbits(f);
    if (fnan(f)) return bitsf(0x7fc00000u);
    if (fdenorm(u)) { FPSCR |= FPSCR_UFC; return bitsf(u & 0x80000000u); }
    return f;
}
#define FPSCR_STANDARD 0x03000000u     /* DN FZ, round to nearest */
static unsigned neon_fp_begin(arm32_cpu *cpu)
{
    if ((FPSCR & FPSCR_CTRL) == FPSCR_STANDARD) return 0;
    host_fp_mode(FPSCR_STANDARD);      /* AArch64: the host does FZ / DN itself (and sets IDC); elsewhere rounding only */
    return 1;
}
static void neon_fp_end(arm32_cpu *cpu, unsigned changed) { if (changed) host_fp_mode(FPSCR); }

/* FPMax / FPMin: a NaN operand gives the default NaN; max(+0, -0) = +0, min(+0, -0) = -0 */
static float fmax_arm(float a, float b)
{
    if (fnan(a) || fnan(b)) return bitsf(0x7fc00000u);
    if (a == b) return bitsf(fbits(a) & fbits(b));
    return a > b ? a : b;
}
static float fmin_arm(float a, float b)
{
    if (fnan(a) || fnan(b)) return bitsf(0x7fc00000u);
    if (a == b) return bitsf(fbits(a) | fbits(b));
    return a < b ? a : b;
}

/* FPMaxNum / FPMinNum: a quiet NaN against a number loses; a signalling NaN is invalid (the default NaN, IOC) */
static float fmaxmin_nm(arm32_cpu *cpu, float a, float b, unsigned min)
{
    uint32_t ua = fbits(a), ub = fbits(b);
    if ((fnan(a) && !(ua & 0x00400000u)) || (fnan(b) && !(ub & 0x00400000u))) { FPSCR |= 1; return bitsf(0x7fc00000u); }
    if (fnan(a) && !fnan(b)) a = b;
    else if (fnan(b) && !fnan(a)) b = a;
    return min ? fmin_arm(a, b) : fmax_arm(a, b);
}

/* VRECPS / VRSQRTS (AArch32 FPRecipStep / FPRSqrtStep; only AArch64's FRECPS / FRSQRTS are fused): the product is
 * rounded and flushed first; FPRSqrtStep's (3 - p) / 2 is one rounding (FPHalvedSub) */
static float frecps(arm32_cpu *cpu, float a, float b)
{
    if ((__builtin_isinf(a) && b == 0) || (a == 0 && __builtin_isinf(b))) return 2.0f;
    return 2.0f - fout(cpu, a * b);
}
static float frsqrts(arm32_cpu *cpu, float a, float b)
{
    if ((__builtin_isinf(a) && b == 0) || (a == 0 && __builtin_isinf(b))) return 1.5f;
    return (float)((3.0 - (double)fout(cpu, a * b)) * 0.5);
}

/* the hardware's 8-bit estimates (ARM ARM RecipEstimate / RecipSqrtEstimate): a is the operand's top bits,
 * the result s (256..511) stands for s / 256 */
static unsigned recip_est(unsigned a)          /* a = 256..511 for 0.5 <= x < 1 */
{
    unsigned b = (1u << 19) / (2 * a + 1);
    return (b + 1) / 2;
}
static unsigned rsqrt_est(unsigned a)          /* a = 128..255: x = a/512 (0.25..0.5); 256..511: x = a/512 (0.5..1) */
{
    if (a < 256) a = a * 2 + 1;
    else a = ((a >> 1) + 1) * 4 - 2;           /* drop the bottom bit, units of 1/256 rounded: ((a>>1<<1)+1)*2 */
    unsigned b = 512;
    while ((uint64_t)a * (b + 1) * (b + 1) < (1u << 28)) b++;
    return (b + 1) / 2;
}

static float frecpe(arm32_cpu *cpu, float f)
{
    uint32_t u = fbits(fin(cpu, f)), sign = u & 0x80000000u, exp = (u >> 23) & 0xff;
    if (fnan(f)) { if (!(u & 0x00400000u)) FPSCR |= 1; return bitsf(0x7fc00000u); }
    if (exp == 0xff) return bitsf(sign);                                   /* +-inf -> +-0 */
    if ((u & 0x7fffffffu) == 0) { FPSCR |= 2; return bitsf(sign | 0x7f800000u); }   /* +-0 -> +-inf, DZC */
    if (exp >= 253) { FPSCR |= FPSCR_UFC; return bitsf(sign); }            /* result would be denormal: FZ */
    unsigned s = recip_est(256 + ((u >> 15) & 0xff));
    return bitsf(sign | ((253 - exp) << 23) | ((s & 0xff) << 15));
}
static float frsqrte(arm32_cpu *cpu, float f)
{
    uint32_t u = fbits(fin(cpu, f)), exp = (u >> 23) & 0xff;
    if (fnan(f)) { if (!(u & 0x00400000u)) FPSCR |= 1; return bitsf(0x7fc00000u); }
    if ((u & 0x7fffffffu) == 0) { FPSCR |= 2; return bitsf((u & 0x80000000u) | 0x7f800000u); }
    if (u & 0x80000000u) { FPSCR |= 1; return bitsf(0x7fc00000u); }        /* negative: invalid */
    if (exp == 0xff) return 0.0f;                                          /* +inf -> +0 */
    unsigned s = (exp & 1) ? rsqrt_est(128 + ((u >> 16) & 0x7f))           /* odd biased exponent: 0.25 <= x < 0.5 */
                           : rsqrt_est(256 + ((u >> 15) & 0xff));          /* even: 0.5 <= x < 1 */
    return bitsf((((380 - exp) / 2) << 23) | ((s & 0xff) << 15));
}

/* VRECPE.U32 / VRSQRTE.U32 (UnsignedRecipEstimate / UnsignedRSqrtEstimate) */
static uint32_t urecpe(uint32_t u)
{
    if (!(u & 0x80000000u)) return 0xffffffffu;
    return recip_est(256 + ((u >> 23) & 0xff)) << 23;
}
static uint32_t ursqrte(uint32_t u)
{
    if (!(u & 0xc0000000u)) return 0xffffffffu;
    return rsqrt_est(u >> 23) << 23;
}

/* ---------------------------------------------------------------- 3 registers, same length */
static arm32_event three_same(arm32_cpu *cpu, uint32_t a32)
{
    unsigned U = BIT(a32, 24), D = BIT(a32, 22), N = BIT(a32, 7), Q = BIT(a32, 6), M = BIT(a32, 5);
    unsigned d = DN(BITS(a32, 15, 12), D), n = DN(BITS(a32, 19, 16), N), m = DN(a32 & 15, M);
    unsigned A = BITS(a32, 11, 8), B = BIT(a32, 4), C = BITS(a32, 21, 20), e = 1u << C;
    unsigned regs = Q ? 2 : 1, cnt = regs * 8 / e;
    vec x, y, z, r;
    if (Q && ((d | n | m) & 1)) return ARM32_EV_UNDEFINED;
    vget(cpu, &x, n, regs); vget(cpu, &y, m, regs); vget(cpu, &z, d, regs);
    r = z;

    if (A >= 12) {                                            /* floating point (F32 only) */
        unsigned sz = BIT(a32, 20), op = BIT(a32, 21);
        if (sz) return ARM32_EV_UNDEFINED;
        unsigned fc = regs * 2;
        if ((A == 12 && (U || !B)) || (A == 13 && U && B && op) || (A == 14 && ((!B && !U && op) || (B && !U))))
            return ARM32_EV_UNDEFINED;
        if (((A == 13 && U && !B && !op) || (A == 15 && U && !B)) && Q) return ARM32_EV_UNDEFINED;
        unsigned fpm = neon_fp_begin(cpu);
        if ((A == 13 && U && !B && !op) || (A == 15 && U && !B)) {      /* VPADD / VPMAX / VPMIN (D only) */
            float p[2];
            for (unsigned i = 0; i < 2; i++) {
                const vec *s = i ? &y : &x;
                float a = fin(cpu, fl(s, 0)), b = fin(cpu, fl(s, 1));
                p[i] = fout(cpu, A == 13 ? a + b : (op ? fmin_arm(a, b) : fmax_arm(a, b)));
            }
            setf(&r, 0, p[0]); setf(&r, 1, p[1]);
            neon_fp_end(cpu, fpm);
            vput(cpu, &r, d, 1);
            return ARM32_EV_NONE;
        }
        for (unsigned i = 0; i < fc; i++) {
            float a = fin(cpu, fl(&x, i)), b = fin(cpu, fl(&y, i)), o;
            float c = (A == 12 || (A == 13 && !U && B)) ? fin(cpu, fl(&z, i)) : 0;     /* the accumulator, if read */
            uint32_t mask;
            switch (A) {
            case 12:
                o = op ? __builtin_fmaf(-a, b, c) : __builtin_fmaf(a, b, c); break;     /* VFMS / VFMA */
            case 13:
                if (!U && !B) o = op ? a - b : a + b;                                    /* VADD / VSUB */
                else if (U && !B) o = __builtin_fabsf(fout(cpu, a - b));                 /* VABD */
                else if (!U && B) {                                                      /* VMLS / VMLA: rounded product */
                    float p = fout(cpu, a * b);
                    o = op ? c - p : c + p;
                } else o = a * b;                                                        /* VMUL */
                break;
            case 14:
                if (!B) {
                    if (!U) mask = a == b;                                               /* VCEQ */
                    else if (!op) mask = a >= b;                                         /* VCGE */
                    else mask = a > b;                                                   /* VCGT */
                } else
                    mask = op ? __builtin_fabsf(a) > __builtin_fabsf(b)                 /* VACGT */
                              : __builtin_fabsf(a) >= __builtin_fabsf(b);               /* VACGE */
                setl(&r, i, 4, mask ? 0xffffffffu : 0);
                continue;
            default:                                                                     /* 15 */
                if (!B) o = op ? fmin_arm(a, b) : fmax_arm(a, b);                        /* VMIN / VMAX */
                else if (U) o = fmaxmin_nm(cpu, a, b, op);                               /* VMAXNM / VMINNM (v8) */
                else o = op ? frsqrts(cpu, a, b) : frecps(cpu, a, b);                    /* VRSQRTS / VRECPS */
            }
            setf(&r, i, fout(cpu, o));
        }
        neon_fp_end(cpu, fpm);
        vput(cpu, &r, d, regs);
        return ARM32_EV_NONE;
    }

    if (A == 10 || (A == 11 && B && !U)) {                    /* VPMAX/VPMIN, VPADD: pairwise, D only */
        if (Q || e == 8) return ARM32_EV_UNDEFINED;
        unsigned half = cnt / 2;
        for (unsigned i = 0; i < cnt; i++) {
            const vec *s = i < half ? &x : &y;
            unsigned j = (i % half) * 2;
            uint64_t a = lx(s, j, e, U), b = lx(s, j + 1, e, U), o;
            if (A == 11) o = a + b;
            else if (U) o = B ? (a < b ? a : b) : (a > b ? a : b);
            else o = B ? (uint64_t)((int64_t)a < (int64_t)b ? a : b) : (uint64_t)((int64_t)a > (int64_t)b ? a : b);
            setl(&r, i, e, o);
        }
        vput(cpu, &r, d, 1);
        return ARM32_EV_NONE;
    }

    for (unsigned i = 0; i < cnt; i++) {
        uint64_t a = ul(&x, i, e), b = ul(&y, i, e), c = ul(&z, i, e), o;
        __int128 wa = wide(a, e, U), wb = wide(b, e, U);
        switch (A) {
        case 0:
            if (!B) { if (e == 8) return ARM32_EV_UNDEFINED; o = (uint64_t)((wa + wb) >> 1); }      /* VHADD */
            else o = sat(cpu, wa + wb, e, U);                                                       /* VQADD */
            break;
        case 1:
            if (B || e == 8) return ARM32_EV_UNDEFINED;
            o = (uint64_t)((wa + wb + 1) >> 1); break;                                              /* VRHADD */
        case 2:
            if (!B) { if (e == 8) return ARM32_EV_UNDEFINED; o = (uint64_t)((wa - wb) >> 1); }      /* VHSUB */
            else o = sat(cpu, wa - wb, e, U);                                                       /* VQSUB */
            break;
        case 4: case 5: {                                     /* VSHL / VQSHL / VRSHL / VQRSHL (register) */
            int sh = (int8_t)(a & 0xff);                  /* VSHL Vd, Vm, Vn: the value is Vm, the count Vn */
            o = shift_by(cpu, b, sh, e, U, A == 5, B);
            break;
        }
        case 7: {
            __int128 df = wa > wb ? wa - wb : wb - wa;
            if (e == 8) return ARM32_EV_UNDEFINED;
            o = B ? c + (uint64_t)df : (uint64_t)df;                                                 /* VABA / VABD */
            break;
        }
        case 9:
            if (e == 8) return ARM32_EV_UNDEFINED;
            if (!B) o = U ? c - a * b : c + a * b;                                                   /* VMLS / VMLA */
            else if (!U) o = a * b;                                                                  /* VMUL */
            else {                                                                                   /* VMUL.P8 */
                if (e != 1) return ARM32_EV_UNDEFINED;
                o = 0;
                for (unsigned k = 0; k < 8; k++) if (BIT(b, k)) o ^= a << k;
            }
            break;
        case 11: {                                            /* VQDMULH (U=0) / VQRDMULH (U=1), B=0 */
            if (B || (e != 2 && e != 4)) return ARM32_EV_UNDEFINED;
            __int128 p = 2 * wide(a, e, 0) * wide(b, e, 0);
            if (U) p += (__int128)1 << (8 * e - 1);
            o = sat(cpu, p >> (8 * e), e, 0);
            break;
        }
        default:
            return ARM32_EV_UNDEFINED;
        }
        setl(&r, i, e, o);
    }
    vput(cpu, &r, d, regs);
    return ARM32_EV_NONE;
}

/* ---------------------------------------------------------------- 2 registers and a shift amount */
static arm32_event two_shift(arm32_cpu *cpu, uint32_t a32)
{
    unsigned U = BIT(a32, 24), D = BIT(a32, 22), L = BIT(a32, 7), Q = BIT(a32, 6), M = BIT(a32, 5);
    unsigned d = DN(BITS(a32, 15, 12), D), m = DN(a32 & 15, M);
    unsigned A = BITS(a32, 11, 8), imm6 = BITS(a32, 21, 16), e, regs = Q ? 2 : 1;
    vec x, z, r;
    if (L) e = 8;
    else if (imm6 & 0x20) e = 4;
    else if (imm6 & 0x10) e = 2;
    else if (imm6 & 0x08) e = 1;
    else return ARM32_EV_UNDEFINED;
    unsigned bits = 8 * e;
    unsigned right = (L ? 64 : 2 * bits) - imm6;          /* right shifts: 1..esize */
    unsigned left = L ? imm6 : imm6 - bits;               /* left shifts: 0..esize-1 */

    if (A >= 14) {                                        /* VCVT between F32 and fixed point */
        if (!(imm6 & 0x20) || L) return ARM32_EV_UNDEFINED;
        if (Q && ((d | m) & 1)) return ARM32_EV_UNDEFINED;
        unsigned frac = 64 - imm6, tofixed = BIT(a32, 8);
        vget(cpu, &x, m, regs); r = x;
        unsigned fpm = neon_fp_begin(cpu);
        for (unsigned i = 0; i < regs * 2; i++) {
            if (!tofixed) {
                double v = U ? (double)(uint32_t)ul(&x, i, 4) : (double)(int32_t)ul(&x, i, 4);
                setf(&r, i, (float)(v / (double)(1ull << frac)));
            } else {                                      /* round towards zero, saturating (IOC) */
                double v = (double)fin(cpu, fl(&x, i)) * (double)(1ull << frac), t = __builtin_trunc(v);
                double lo = U ? 0.0 : -2147483648.0, hi = U ? 4294967295.0 : 2147483647.0;
                uint64_t o;
                if (v != v) { o = 0; FPSCR |= 1; }
                else if (t < lo) { o = U ? 0 : 0x80000000u; FPSCR |= 1; }
                else if (t > hi) { o = U ? 0xffffffffu : 0x7fffffffu; FPSCR |= 1; }
                else { o = U ? (uint32_t)t : (uint32_t)(int32_t)t; if (t != v) FPSCR |= 0x10; }
                setl(&r, i, 4, o);
            }
        }
        neon_fp_end(cpu, fpm);
        vput(cpu, &r, d, regs);
        return ARM32_EV_NONE;
    }

    if (A == 8 || A == 9) {                               /* narrowing right shifts: Qm (2e lanes) -> Dd (e lanes) */
        if (L || (m & 1)) return ARM32_EV_UNDEFINED;
        unsigned rnd = Q, w = 2 * e, cnt = 8 / e;         /* bit 6 = round */
        int src_uns, dst_uns, satur;
        if (A == 8 && !U) { src_uns = 1; dst_uns = 1; satur = 0; }          /* VSHRN / VRSHRN */
        else if (A == 8) { src_uns = 0; dst_uns = 1; satur = 1; }           /* VQSHRUN / VQRSHRUN */
        else { src_uns = U; dst_uns = U; satur = 1; }                       /* VQSHRN / VQRSHRN */
        vget(cpu, &x, m, 2);
        for (unsigned i = 0; i < cnt; i++) {
            __int128 v = wide(ul(&x, i, w), w, src_uns);
            if (rnd) v += (__int128)1 << (right - 1);
            v >>= right;
            setl(&r, i, e, satur ? sat(cpu, v, e, dst_uns) : (uint64_t)v);
        }
        vput(cpu, &r, d, 1);
        return ARM32_EV_NONE;
    }

    if (A == 10) {                                        /* VSHLL / VMOVL: Dm (e lanes) -> Qd (2e lanes) */
        if (L || Q || (d & 1) || e == 8) return ARM32_EV_UNDEFINED;
        unsigned cnt = 8 / e;
        vget(cpu, &x, m, 1);
        for (unsigned i = 0; i < cnt; i++) setl(&r, i, 2 * e, lx(&x, i, e, U) << left);
        vput(cpu, &r, d, 2);
        return ARM32_EV_NONE;
    }

    if (Q && ((d | m) & 1)) return ARM32_EV_UNDEFINED;
    unsigned cnt = regs * 8 / e;
    uint64_t mask = bits == 64 ? ~0ull : (1ull << bits) - 1;
    vget(cpu, &x, m, regs); vget(cpu, &z, d, regs);
    for (unsigned i = 0; i < cnt; i++) {
        uint64_t a = ul(&x, i, e), c = ul(&z, i, e), o;
        __int128 v = wide(a, e, U);
        switch (A) {
        case 0: case 1: case 2: case 3: {                 /* VSHR / VSRA / VRSHR / VRSRA */
            if (A & 2) v += (__int128)1 << (right - 1);
            o = (uint64_t)(v >> right);
            if (A & 1) o += c;
            break;
        }
        case 4:                                           /* VSRI */
            if (!U) return ARM32_EV_UNDEFINED;
            if (right >= bits) o = c;
            else { uint64_t keep = ~(mask >> right) & mask; o = (c & keep) | (a >> right); }
            break;
        case 5:
            if (!U) o = a << left;                                        /* VSHL (immediate) */
            else { uint64_t keep = (1ull << left) - 1; o = (c & keep) | (a << left); }   /* VSLI */
            break;
        case 6: case 7: {                                 /* VQSHLU (A=6, U=1) / VQSHL (A=7) */
            int src_uns = A == 7 ? U : 0, dst_uns = A == 7 ? U : 1;
            if (A == 6 && !U) return ARM32_EV_UNDEFINED;
            __int128 s = wide(a, e, src_uns) * ((__int128)1 << left);
            o = sat(cpu, s, e, dst_uns);
            break;
        }
        default:
            return ARM32_EV_UNDEFINED;
        }
        setl(&r, i, e, o);
    }
    vput(cpu, &r, d, regs);
    return ARM32_EV_NONE;
}

/* ---------------------------------------------------------------- 3 registers, different lengths */
static arm32_event three_diff(arm32_cpu *cpu, uint32_t a32)
{
    unsigned U = BIT(a32, 24), D = BIT(a32, 22), N = BIT(a32, 7), M = BIT(a32, 5);
    unsigned d = DN(BITS(a32, 15, 12), D), n = DN(BITS(a32, 19, 16), N), m = DN(a32 & 15, M);
    unsigned A = BITS(a32, 11, 8), e = 1u << BITS(a32, 21, 20), w = 2 * e, cnt = 8 / e;
    vec x, y, z, r;
    if (e == 8) return ARM32_EV_UNDEFINED;

    if (A == 4 || A == 6) {                               /* V(R)ADDHN / V(R)SUBHN: Qn, Qm -> Dd */
        if ((n | m) & 1) return ARM32_EV_UNDEFINED;
        vget(cpu, &x, n, 2); vget(cpu, &y, m, 2);
        for (unsigned i = 0; i < cnt; i++) {
            uint64_t s = A == 4 ? ul(&x, i, w) + ul(&y, i, w) : ul(&x, i, w) - ul(&y, i, w);
            if (U) s += 1ull << (8 * e - 1);
            setl(&r, i, e, s >> (8 * e));
        }
        vput(cpu, &r, d, 1);
        return ARM32_EV_NONE;
    }

    if (d & 1) return ARM32_EV_UNDEFINED;
    unsigned wn = (A == 1 || A == 3);                     /* VADDW / VSUBW: Vn is already wide */
    if (wn && (n & 1)) return ARM32_EV_UNDEFINED;
    vget(cpu, &x, n, wn ? 2 : 1); vget(cpu, &y, m, 1); vget(cpu, &z, d, 2);
    for (unsigned i = 0; i < cnt; i++) {
        __int128 a = wn ? wide(ul(&x, i, w), w, U) : wide(ul(&x, i, e), e, U);
        __int128 b = wide(ul(&y, i, e), e, U), c = wide(ul(&z, i, w), w, U), p;
        uint64_t o;
        switch (A) {
        case 0: case 1: o = (uint64_t)(a + b); break;                     /* VADDL / VADDW */
        case 2: case 3: o = (uint64_t)(a - b); break;                     /* VSUBL / VSUBW */
        case 5: o = (uint64_t)(c + (a > b ? a - b : b - a)); break;       /* VABAL */
        case 7: o = (uint64_t)(a > b ? a - b : b - a); break;             /* VABDL */
        case 8: o = (uint64_t)(c + a * b); break;                         /* VMLAL */
        case 10: o = (uint64_t)(c - a * b); break;                        /* VMLSL */
        case 12: o = (uint64_t)(a * b); break;                            /* VMULL */
        case 9: case 11: case 13:                                         /* VQDMLAL / VQDMLSL / VQDMULL */
            if (U || e == 1) return ARM32_EV_UNDEFINED;
            p = sat(cpu, 2 * a * b, w, 0);
            p = wide((uint64_t)p, w, 0);
            o = A == 13 ? (uint64_t)p : sat(cpu, A == 9 ? c + p : c - p, w, 0);
            break;
        case 14: {                                                        /* VMULL.P8 */
            if (!U && e == 4) {                                           /* VMULL.P64 (ARMv8 crypto) */
                arm32_pmull64(cpu, d, n, m);
                return ARM32_EV_NONE;
            }
            if (U || e != 1) return ARM32_EV_UNDEFINED;
            uint64_t pa = ul(&x, i, 1), pb = ul(&y, i, 1);
            o = 0;
            for (unsigned k = 0; k < 8; k++) if (BIT(pb, k)) o ^= pa << k;
            break;
        }
        default:
            return ARM32_EV_UNDEFINED;
        }
        setl(&r, i, w, o);
    }
    vput(cpu, &r, d, 2);
    return ARM32_EV_NONE;
}

/* ---------------------------------------------------------------- 2 registers and a scalar */
static arm32_event two_scalar(arm32_cpu *cpu, uint32_t a32)
{
    unsigned U = BIT(a32, 24), D = BIT(a32, 22), N = BIT(a32, 7), M = BIT(a32, 5);
    unsigned d = DN(BITS(a32, 15, 12), D), n = DN(BITS(a32, 19, 16), N);
    unsigned A = BITS(a32, 11, 8), size = BITS(a32, 21, 20), vm = a32 & 15, e, m, idx;
    vec x, y, z, r;
    if (size == 1) { e = 2; m = vm & 7; idx = (M << 1) | BIT(vm, 3); }
    else if (size == 2) { e = 4; m = vm; idx = M; }
    else return ARM32_EV_UNDEFINED;
    vget(cpu, &y, m, 1);
    uint64_t s = ul(&y, idx, e);

    unsigned longop = (A == 2 || A == 3 || A == 6 || A == 7 || A == 10 || A == 11);
    if (longop) {                                         /* Dn x scalar -> Qd */
        if (d & 1) return ARM32_EV_UNDEFINED;
        unsigned w = 2 * e, cnt = 8 / e;
        vget(cpu, &x, n, 1); vget(cpu, &z, d, 2);
        for (unsigned i = 0; i < cnt; i++) {
            int uns = (A == 2 || A == 6 || A == 10) ? U : 0;
            if (!(A == 2 || A == 6 || A == 10) && U) return ARM32_EV_UNDEFINED;
            __int128 a = wide(ul(&x, i, e), e, uns), b = wide(s, e, uns), c = wide(ul(&z, i, w), w, uns), p;
            uint64_t o;
            switch (A) {
            case 2: o = (uint64_t)(c + a * b); break;                     /* VMLAL */
            case 6: o = (uint64_t)(c - a * b); break;                     /* VMLSL */
            case 10: o = (uint64_t)(a * b); break;                        /* VMULL */
            default:                                                      /* VQDMLAL / VQDMLSL / VQDMULL */
                p = wide(sat(cpu, 2 * a * b, w, 0), w, 0);
                o = A == 11 ? (uint64_t)p : sat(cpu, A == 3 ? c + p : c - p, w, 0);
            }
            setl(&r, i, w, o);
        }
        vput(cpu, &r, d, 2);
        return ARM32_EV_NONE;
    }

    unsigned Q = U, regs = Q ? 2 : 1, cnt = regs * 8 / e;  /* bit 24 is Q for the non-long forms */
    if (Q && ((d | n) & 1)) return ARM32_EV_UNDEFINED;
    vget(cpu, &x, n, regs); vget(cpu, &z, d, regs);
    unsigned F = BIT(a32, 8);
    for (unsigned i = 0; i < cnt; i++) {
        uint64_t a = ul(&x, i, e), c = ul(&z, i, e), o;
        switch (A & ~1u) {
        case 0: case 4: case 8:
            if (F) {
                if (e != 4) return ARM32_EV_UNDEFINED;
                unsigned fpm = neon_fp_begin(cpu);
                float fa = fin(cpu, fl(&x, i)), fb = fin(cpu, bitsf((uint32_t)s)), fc = A >= 8 ? 0 : fin(cpu, fl(&z, i));
                float p = fout(cpu, fa * fb);
                setf(&r, i, A >= 8 ? p : fout(cpu, A >= 4 ? fc - p : fc + p));
                neon_fp_end(cpu, fpm);
                continue;
            }
            o = A >= 8 ? a * s : A >= 4 ? c - a * s : c + a * s;          /* VMUL / VMLS / VMLA */
            break;
        case 12: {                                                         /* VQDMULH / VQRDMULH */
            __int128 p = 2 * wide(a, e, 0) * wide(s, e, 0);
            if (A & 1) p += (__int128)1 << (8 * e - 1);
            o = sat(cpu, p >> (8 * e), e, 0);
            break;
        }
        default:
            return ARM32_EV_UNDEFINED;
        }
        setl(&r, i, e, o);
    }
    vput(cpu, &r, d, regs);
    return ARM32_EV_NONE;
}

/* ---------------------------------------------------------------- 2 registers, miscellaneous */
static unsigned clz_e(uint64_t x, unsigned bits) { unsigned c = 0; while (c < bits && !((x >> (bits - 1 - c)) & 1)) c++; return c; }

static arm32_event two_misc(arm32_cpu *cpu, uint32_t a32)
{
    unsigned D = BIT(a32, 22), Q = BIT(a32, 6), M = BIT(a32, 5);
    unsigned d = DN(BITS(a32, 15, 12), D), m = DN(a32 & 15, M);
    unsigned size = BITS(a32, 19, 18), A = BITS(a32, 17, 16), B = BITS(a32, 10, 6);
    unsigned e = 1u << size, regs = Q ? 2 : 1, cnt = regs * 8 / e, bits = 8 * e;
    uint64_t mask = bits == 64 ? ~0ull : (1ull << bits) - 1;
    vec x, z, r;

    if (A == 2 && (B >> 1) >= 4 && (B >> 1) <= 6) {      /* VMOVN / VQMOVUN / VQMOVN / VSHLL (max): different sizes */
        if (B == 8 || B == 9 || (B >> 1) == 5) {          /* Qm (2e) -> Dd (e) */
            if (m & 1 || e == 8) return ARM32_EV_UNDEFINED;
            unsigned w = 2 * e, c8 = 8 / e;
            vget(cpu, &x, m, 2);
            for (unsigned i = 0; i < c8; i++) {
                uint64_t v = ul(&x, i, w), o;
                if (B == 8) o = v;                                               /* VMOVN */
                else if (B == 9) o = sat(cpu, wide(v, w, 0), e, 1);              /* VQMOVUN */
                else o = sat(cpu, wide(v, w, B & 1), e, B & 1);                  /* VQMOVN (bit 6 = unsigned) */
                setl(&r, i, e, o);
            }
            vput(cpu, &r, d, 1);
            return ARM32_EV_NONE;
        }
        if (B == 12) {                                    /* VSHLL by the element size: Dm -> Qd */
            if ((d & 1) || e == 8) return ARM32_EV_UNDEFINED;
            vget(cpu, &x, m, 1);
            for (unsigned i = 0; i < 8 / e; i++) setl(&r, i, 2 * e, ul(&x, i, e) << bits);
            vput(cpu, &r, d, 2);
            return ARM32_EV_NONE;
        }
        return ARM32_EV_UNDEFINED;
    }

    if (A == 2 && (B == 24 || B == 28)) {                 /* VCVT.F16.F32 (Qm -> Dd) / VCVT.F32.F16 (Dm -> Qd) */
        if (size != 1 || (B == 24 ? m : d) & 1) return ARM32_EV_UNDEFINED;
        unsigned fpm = neon_fp_begin(cpu);
        if (B == 24) {
            vget(cpu, &x, m, 2);
            for (unsigned i = 0; i < 4; i++)
                setl(&r, i, 2, fp_double_to_half((double)fin(cpu, fl(&x, i)), FPR_N, &FPSCR, 1, BIT(FPSCR, 26)));
            vput(cpu, &r, d, 1);
        } else {
            vget(cpu, &x, m, 1);
            for (unsigned i = 0; i < 4; i++) setf(&r, i, (float)fp_half_to_double((uint16_t)ul(&x, i, 2), &FPSCR, 1, BIT(FPSCR, 26)));
            vput(cpu, &r, d, 2);
        }
        neon_fp_end(cpu, fpm);
        return ARM32_EV_NONE;
    }

    if (Q && ((d | m) & 1)) return ARM32_EV_UNDEFINED;
    vget(cpu, &x, m, regs); vget(cpu, &z, d, regs);
    r = z;

    if (A == 2 && B >= 16) {                              /* VRINT{N,X,A,Z,M,P}.F32 (v8): bits 9:7 = op */
        static const signed char rmode[8] = { FPR_N, -1, FPR_A, FPR_Z, -1, FPR_M, -1, FPR_P };   /* 1 = X: nearest */
        unsigned op = BITS(a32, 9, 7);
        if (size != 2 || (op != 1 && rmode[op] < 0)) return ARM32_EV_UNDEFINED;
        for (unsigned i = 0; i < cnt; i++) {
            float f = fin(cpu, fl(&x, i));
            if (fnan(f)) { if (!(fbits(f) & 0x00400000u)) FPSCR |= 1; setf(&r, i, bitsf(0x7fc00000u)); continue; }
            float o = (float)fp_round_int(f, op == 1 ? FPR_N : (unsigned)rmode[op]);
            if (op == 1 && o != f) FPSCR |= 0x10;                                    /* VRINTX: inexact */
            setf(&r, i, o);
        }
        vput(cpu, &r, d, regs);
        return ARM32_EV_NONE;
    }

    if (A == 0) {
        unsigned op = B >> 1;
        if (op <= 2) {                                    /* VREV64 / VREV32 / VREV16 */
            unsigned grp = 8u >> op;                      /* group bytes: 8, 4, 2 */
            if (e >= grp) return ARM32_EV_UNDEFINED;
            unsigned per = grp / e;
            for (unsigned i = 0; i < cnt; i++) setl(&r, i, e, ul(&x, (i / per) * per + (per - 1 - i % per), e));
        } else if ((B >> 2) == 2 || (B >> 2) == 6) {      /* VPADDL 010xx / VPADAL 110xx (bit 7 = unsigned) */
            unsigned uns = BIT(a32, 7), w = 2 * e;
            if (e == 8) return ARM32_EV_UNDEFINED;
            for (unsigned i = 0; i < cnt / 2; i++) {
                uint64_t o = lx(&x, 2 * i, e, uns) + lx(&x, 2 * i + 1, e, uns);
                if ((B >> 2) == 6) o += ul(&z, i, w);
                setl(&r, i, w, o);
            }
        } else {
            for (unsigned i = 0; i < cnt; i++) {
                uint64_t a = ul(&x, i, e), o;
                int64_t sa = sl(&x, i, e);
                switch (op) {
                case 8: o = clz_e(sa < 0 ? ~a & mask : a, bits) - 1; break;           /* VCLS */
                case 9: o = clz_e(a, bits); break;                                    /* VCLZ */
                case 10: if (e != 1) return ARM32_EV_UNDEFINED; o = __builtin_popcountll(a); break;   /* VCNT */
                case 11: if (e != 1) return ARM32_EV_UNDEFINED; o = ~a; break;        /* VMVN */
                case 14: o = sat(cpu, sa < 0 ? -(__int128)sa : (__int128)sa, e, 0); break;   /* VQABS */
                case 15: o = sat(cpu, -(__int128)sa, e, 0); break;                    /* VQNEG */
                default: return ARM32_EV_UNDEFINED;
                }
                setl(&r, i, e, o);
            }
        }
        vput(cpu, &r, d, regs);
        return ARM32_EV_NONE;
    }

    if (A == 1) {                                         /* compares with zero, VABS, VNEG */
        unsigned F = BIT(a32, 10), op = BITS(a32, 9, 7);
        if (F && e != 4) return ARM32_EV_UNDEFINED;
        for (unsigned i = 0; i < cnt; i++) {
            uint64_t o;
            if (F) {
                float f = op < 6 ? fin(cpu, fl(&x, i)) : fl(&x, i);   /* VABS / VNEG only touch the sign */
                int t;
                switch (op) {
                case 0: t = f > 0; break; case 1: t = f >= 0; break; case 2: t = f == 0; break;
                case 3: t = f <= 0; break; case 4: t = f < 0; break;
                case 6: setf(&r, i, __builtin_fabsf(f)); continue;
                case 7: setf(&r, i, -f); continue;
                default: return ARM32_EV_UNDEFINED;
                }
                o = t ? mask : 0;
            } else {
                int64_t v = sl(&x, i, e);
                switch (op) {
                case 0: o = v > 0 ? mask : 0; break; case 1: o = v >= 0 ? mask : 0; break;
                case 2: o = v == 0 ? mask : 0; break; case 3: o = v <= 0 ? mask : 0; break;
                case 4: o = v < 0 ? mask : 0; break;
                case 6: o = (uint64_t)(v < 0 ? -v : v); break;
                case 7: o = (uint64_t)(-v); break;
                default: return ARM32_EV_UNDEFINED;
                }
            }
            setl(&r, i, e, o);
        }
        vput(cpu, &r, d, regs);
        return ARM32_EV_NONE;
    }

    if (A == 2) {
        unsigned op = B >> 1;
        vec rm = x;                                       /* the second result (written back to Vm) */
        switch (op) {
        case 0: r = x; rm = z; break;                                                   /* VSWP */
        case 1:                                                                          /* VTRN */
            for (unsigned i = 0; i < cnt; i += 2) {
                setl(&r, i + 1, e, ul(&x, i, e)); setl(&rm, i, e, ul(&z, i + 1, e));
            }
            break;
        case 2: case 3: {                                                                /* VUZP / VZIP */
            vec cat; unsigned h = cnt;
            __builtin_memcpy(cat.b, z.b, regs * 8); __builtin_memcpy(cat.b + regs * 8, x.b, regs * 8);
            if (e == 8 || (!Q && e == 4)) return ARM32_EV_UNDEFINED;
            for (unsigned i = 0; i < 2 * h; i++) {
                uint64_t v;
                vec *dst = i < h ? &r : &rm;
                if (op == 2) v = ul(&cat, (i < h ? 2 * i : 2 * (i - h) + 1), e);       /* even lanes, then odd */
                else v = i % 2 ? ul(&cat, h + i / 2, e) : ul(&cat, i / 2, e);           /* interleave */
                setl(dst, i % h, e, v);
            }
            break;
        }
        default:
            return ARM32_EV_UNDEFINED;
        }
        vput(cpu, &r, d, regs);
        vput(cpu, &rm, m, regs);
        return ARM32_EV_NONE;
    }

    /* A == 3: VCVT{A,N,P,M} (v8), VRECPE / VRSQRTE / VCVT F32<->integer */
    if (e != 4) return ARM32_EV_UNDEFINED;
    if ((B >> 3) < 2) {                                   /* 0 RM op: F32 -> S32 / U32 (bit 7), rounding from RM */
        static const unsigned rm_map[4] = { FPR_A, FPR_N, FPR_P, FPR_M };
        unsigned mode = rm_map[BITS(a32, 9, 8)], uns = BIT(a32, 7);
        for (unsigned i = 0; i < cnt; i++) setl(&r, i, 4, fp_to_i32((double)fin(cpu, fl(&x, i)), uns, mode, &FPSCR));
        vput(cpu, &r, d, regs);
        return ARM32_EV_NONE;
    }
    unsigned fpm = neon_fp_begin(cpu);
    for (unsigned i = 0; i < cnt; i++) {
        uint32_t u = (uint32_t)ul(&x, i, 4);
        float f = fl(&x, i);
        if ((B >> 3) == 2) {                              /* 10xxx: VRECPE / VRSQRTE, bit 8 = F, bit 7 = rsqrt */
            unsigned F = BIT(a32, 8), rs = BIT(a32, 7);
            if (F) { setf(&r, i, rs ? frsqrte(cpu, f) : frecpe(cpu, f)); continue; }
            setl(&r, i, 4, rs ? ursqrte(u) : urecpe(u));
        } else {                                          /* 11xxx: VCVT, bits 8:7 = op */
            unsigned op = BITS(a32, 8, 7);
            uint64_t o;
            if (op >= 2) f = fin(cpu, f);
            switch (op) {
            case 0: setf(&r, i, (float)(int32_t)u); continue;
            case 1: setf(&r, i, (float)u); continue;
            default: {                                    /* to S32 / U32, round towards zero, saturating (IOC) */
                float t = __builtin_truncf(f);
                double lo = op == 2 ? -2147483648.0 : 0.0, hi = op == 2 ? 2147483647.0 : 4294967295.0;
                if (f != f) { o = 0; FPSCR |= 1; }
                else if (t < lo) { o = op == 2 ? 0x80000000u : 0; FPSCR |= 1; }
                else if (t > hi) { o = op == 2 ? 0x7fffffffu : 0xffffffffu; FPSCR |= 1; }
                else { o = op == 2 ? (uint32_t)(int32_t)t : (uint32_t)t; if (t != f) FPSCR |= 0x10; }
                break;
            }
            }
            setl(&r, i, 4, o);
        }
    }
    neon_fp_end(cpu, fpm);
    vput(cpu, &r, d, regs);
    return ARM32_EV_NONE;
}

/* ---------------------------------------------------------------- VTBL / VTBX */
static arm32_event table(arm32_cpu *cpu, uint32_t a32)
{
    unsigned D = BIT(a32, 22), N = BIT(a32, 7), M = BIT(a32, 5);
    unsigned d = DN(BITS(a32, 15, 12), D), n = DN(BITS(a32, 19, 16), N), m = DN(a32 & 15, M);
    unsigned len = BITS(a32, 9, 8) + 1, tbx = BIT(a32, 6);
    uint8_t tab[32], idx[8], out[8];
    if (n + len > 32) return ARM32_EV_UNDEFINED;
    __builtin_memcpy(tab, &cpu->ctx->D[n], len * 8);
    __builtin_memcpy(idx, &cpu->ctx->D[m], 8);
    __builtin_memcpy(out, &cpu->ctx->D[d], 8);
    for (unsigned i = 0; i < 8; i++) {
        if (idx[i] < len * 8) out[i] = tab[idx[i]];
        else if (!tbx) out[i] = 0;
    }
    __builtin_memcpy(&cpu->ctx->D[d], out, 8);
    return ARM32_EV_NONE;
}

arm32_event arm32_neon_dp(arm32_cpu *cpu, uint32_t a32)
{
    int c;
    if (!BIT(a32, 23)) {
        if ((c = arm32_crypto3(cpu, a32)) >= 0) return (arm32_event)c;            /* SHA1* / SHA256*: crypto.c */
        return three_same(cpu, a32);
    }
    if (BIT(a32, 24) && BITS(a32, 21, 20) == 3 && !BIT(a32, 11) && !BIT(a32, 4) &&
        (c = arm32_crypto2(cpu, a32)) >= 0) return (arm32_event)c;                /* AES*, SHA1H/SU1, SHA256SU0 */
    if (BIT(a32, 4)) {
        if (BITS(a32, 21, 19) == 0 && !BIT(a32, 7)) return ARM32_EV_UNDEFINED;   /* modified immediate: vfp.c */
        return two_shift(cpu, a32);
    }
    if (BITS(a32, 21, 20) != 3) return BIT(a32, 6) ? two_scalar(cpu, a32) : three_diff(cpu, a32);
    if (!BIT(a32, 24)) return ARM32_EV_UNDEFINED;                                 /* VEXT: vfp.c */
    if (!BIT(a32, 11)) return two_misc(cpu, a32);
    if (BITS(a32, 11, 10) == 2) return table(cpu, a32);
    return ARM32_EV_UNDEFINED;                                                     /* VDUP (scalar): vfp.c */
}

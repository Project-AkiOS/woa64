/* The host floating-point environment while guest code runs. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Scalar VFP instructions are done with the host's FPU in the guest's mode: FPSCR's control bits (AHP, DN, FZ,
 * RMode: 26..22) go to the host, and the host's cumulative exception flags (IOC DZC OFC UFC IXC, IDC: bits 0..4, 7)
 * are FPSCR's. On AArch64 FPCR and FPSR use exactly those bit positions and meanings, so the device gets the
 * architected rounding, flush-to-zero, default-NaN and NaN propagation for free. The x86-64 test build maps the
 * rounding mode and the five IEEE flags through <fenv.h> (no FZ / DN / IDC there).
 * Advanced SIMD instructions use the "standard FPSCR value" instead (round to nearest, FZ, DN): neon.c flushes and
 * replaces NaNs in software and switches the host to round-to-nearest around them when the guest asked otherwise.
 */
#ifndef FPENV_H
#define FPENV_H
#include <stdint.h>

#define FPSCR_CTRL   0x07c00000u    /* AHP DN FZ RMode */
#define FPSCR_RMODE  0x00c00000u
#define FPSCR_CUMUL  0x0000009fu    /* IDC IXC UFC OFC DZC IOC */
#define FPSCR_IDC    0x80u
#define FPSCR_UFC    0x08u

#if defined(__aarch64__)
static inline void host_fp_mode(uint32_t fpscr)
{
    uint64_t v = fpscr & FPSCR_CTRL;                 /* never the trap enables: a trap would fault in the backend */
    __asm__ volatile("msr fpcr, %0" : : "r"(v) : "memory");
}
static inline uint32_t host_fp_flags(void)
{
    uint64_t v;
    __asm__ volatile("mrs %0, fpsr" : "=r"(v) : : "memory");
    return (uint32_t)v & FPSCR_CUMUL;
}
static inline void host_fp_clear(void) { __asm__ volatile("msr fpsr, xzr" : : : "memory"); }
#else
#include <fenv.h>
static inline void host_fp_mode(uint32_t fpscr)
{
    static const int m[4] = { FE_TONEAREST, FE_UPWARD, FE_DOWNWARD, FE_TOWARDZERO };
    fesetround(m[(fpscr >> 22) & 3]);
}
static inline uint32_t host_fp_flags(void)
{
    int f = fetestexcept(FE_ALL_EXCEPT);
    return (f & FE_INVALID ? 1u : 0) | (f & FE_DIVBYZERO ? 2u : 0) | (f & FE_OVERFLOW ? 4u : 0) |
           (f & FE_UNDERFLOW ? 8u : 0) | (f & FE_INEXACT ? 16u : 0);
}
static inline void host_fp_clear(void) { feclearexcept(FE_ALL_EXCEPT); }
#endif

/* ---- software helpers shared by vfp.c and neon.c: they never depend on the host's rounding mode ------------ */
enum { FPR_N = 0, FPR_P = 1, FPR_M = 2, FPR_Z = 3, FPR_A = 4 };   /* FPSCR.RMode order, then ties-away */

static inline double fp_pow2(int e)               /* 2^e for -1022 <= e <= 1023 */
{
    uint64_t b = (uint64_t)(1023 + e) << 52;
    double d;
    __builtin_memcpy(&d, &b, 8);
    return d;
}

/* floor of a finite a >= 0 by clearing its fraction bits: no host flag (x86's libm floor raises inexact) */
static inline double fp_floor_pos(double a)
{
    uint64_t b;
    __builtin_memcpy(&b, &a, 8);
    int e = (int)(b >> 52) - 1023;
    if (e < 0) return 0.0;
    if (e < 52) b &= ~((1ull << (52 - e)) - 1);
    __builtin_memcpy(&a, &b, 8);
    return a;
}

/* FPRoundInt without the exceptions: v rounded to an integral value in mode; NaN / inf unchanged; zero keeps v's sign */
static inline double fp_round_int(double v, unsigned mode)
{
    if (v != v || __builtin_isinf(v)) return v;
    /* on the magnitude: a - floor(a) is exact (Sterbenz, or a itself below 1), so no host flag is raised and the
     * host's rounding mode does not matter; v - floor(v) is not exact for -1 < v < 0 */
    double a = __builtin_fabs(v), fa = fp_floor_pos(a), fr = a - fa, r;
    int neg = __builtin_signbit(v) != 0;
    switch (mode) {
    case FPR_P: r = (!neg && fr > 0) ? fa + 1 : fa; break;
    case FPR_M: r = (neg && fr > 0) ? fa + 1 : fa; break;
    case FPR_Z: r = fa; break;
    case FPR_A: r = fr >= 0.5 ? fa + 1 : fa; break;
    default:    r = (fr > 0.5 || (fr == 0.5 && fp_floor_pos(fa * 0.5) * 2.0 != fa)) ? fa + 1 : fa; break;
    }
    return __builtin_copysign(r, v);
}

/* FPToFixed to a 32-bit integer: round in mode, saturate; NaN or saturation IOC, inexact IXC */
static inline uint32_t fp_to_i32(double v, int uns, unsigned mode, uint32_t *fpscr)
{
    double hi = uns ? 4294967295.0 : 2147483647.0, lo = uns ? 0.0 : -2147483648.0;
    if (v != v) { *fpscr |= 1; return 0; }
    double r = fp_round_int(v, mode);
    if (r > hi) { *fpscr |= 1; return uns ? 0xffffffffu : 0x7fffffffu; }
    if (r < lo) { *fpscr |= 1; return uns ? 0 : 0x80000000u; }
    if (r != v) *fpscr |= 0x10;
    return (uint32_t)(int64_t)r;
}

/* Half precision: IEEE, or with ahp (FPSCR.AHP) the alternative format, whose exponent 31 encodes normal numbers
 * (no infinities or NaNs, largest magnitude 131008) */
static inline double fp_half_to_double(uint16_t h, uint32_t *fpscr, int dn, int ahp)
{
    unsigned s = h >> 15, e = (h >> 10) & 0x1f, m = h & 0x3ff;
    double v;
    if (e == 0x1f && !ahp) {
        if (!m) v = __builtin_inf();
        else {
            uint64_t b;
            if (!(m & 0x200)) *fpscr |= 1;                                   /* signalling NaN: IOC, quieted */
            b = dn ? 0x7ff8000000000000ull : ((uint64_t)s << 63) | 0x7ff8000000000000ull | ((uint64_t)m << 42);
            __builtin_memcpy(&v, &b, 8);
            return v;
        }
    } else if (e == 0) v = (double)m * fp_pow2(-24);
    else v = (double)(m | 0x400) * fp_pow2((int)e - 25);
    return s ? -v : v;
}

static inline uint16_t fp_double_to_half(double v, unsigned mode, uint32_t *fpscr, int dn, int ahp)
{
    uint64_t b;
    __builtin_memcpy(&b, &v, 8);
    uint16_t s = (uint16_t)((b >> 63) << 15);
    if (v != v) {
        if (ahp) { *fpscr |= 1; return 0; }                                  /* no NaN to give: zero, IOC */
        if (!(b & 0x0008000000000000ull)) *fpscr |= 1;
        return dn ? 0x7e00 : (uint16_t)(s | 0x7e00 | ((b >> 42) & 0x1ff));
    }
    double a = __builtin_fabs(v);
    if (__builtin_isinf(a)) {
        if (ahp) { *fpscr |= 1; return s | 0x7fff; }                         /* the largest magnitude, IOC */
        return s | 0x7c00;
    }
    if (a == 0) return s;
    int E = (int)((b >> 52) & 0x7ff) - 1023, emax = ahp ? 32 : 31;
    if (E > 16) goto overflow;
    int step = (E < -14 ? -14 : E) - 10;                                     /* the result's unit in the last place */
    double q = a * fp_pow2(-step);                                           /* exact */
    double r = __builtin_fabs(fp_round_int(s ? -q : q, mode));
    uint32_t M = (uint32_t)r, bits;
    if (E < -14) bits = M;                                                   /* subnormal; 1024 = the smallest normal */
    else {
        int e = E + 15;
        if (M == 2048) { M = 1024; e++; }
        if (e >= emax) goto overflow;
        bits = ((uint32_t)e << 10) | (M - 1024);
    }
    if (r != q) *fpscr |= 0x10 | (E < -14 ? 0x08 : 0);                       /* IXC; tiny and inexact: UFC */
    return (uint16_t)(s | bits);
overflow:
    if (ahp) { *fpscr |= 1; return s | 0x7fff; }                             /* saturates with IOC only */
    *fpscr |= 0x04 | 0x10;                                                   /* OFC IXC */
    return (uint16_t)(s | ((mode == FPR_Z || (mode == FPR_P && s) || (mode == FPR_M && !s)) ? 0x7bff : 0x7c00));
}

#endif

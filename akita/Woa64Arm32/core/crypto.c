/* ARMv8 AArch32 Cryptography Extension (A32/T32 Advanced SIMD encodings), per the ARMv8-A ARM (F6):
 *   AESE / AESD / AESMC / AESIMC, SHA1C / SHA1P / SHA1M / SHA1SU0 / SHA1H / SHA1SU1,
 *   SHA256H / SHA256H2 / SHA256SU0 / SHA256SU1, and VMULL.P64 (three_diff in neon.c calls arm32_pmull64).
 * Windows reports these to ARM32 code through PF_ARM_V8_CRYPTO_INSTRUCTIONS_AVAILABLE, which the ARM64 host sets,
 * so 32-bit code (bcrypt, media, D3D) may use them. Instruction in the A32 layout (1111 001U ...). SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "arm32int.h"

#define DN(v, b) (((b) << 4) | (v))

typedef struct { uint32_t w[4]; } q128;

static void qget(arm32_cpu *cpu, q128 *q, unsigned d) { __builtin_memcpy(q->w, &cpu->ctx->D[d], 16); }
static void qput(arm32_cpu *cpu, const q128 *q, unsigned d) { __builtin_memcpy(&cpu->ctx->D[d], q->w, 16); }
static uint32_t rol(uint32_t v, unsigned n) { return ror32(v, 32 - n); }

/* ---------------------------------------------------------------- AES */
static uint8_t xt(uint8_t x) { return (uint8_t)((x << 1) ^ ((x & 0x80) ? 0x1b : 0)); }
static uint8_t gmul(uint8_t a, uint8_t b)
{
    uint8_t p = 0;
    while (b) { if (b & 1) p ^= a; a = xt(a); b >>= 1; }
    return p;
}
static uint8_t ginv(uint8_t x)                 /* x^254 in GF(2^8); 0 -> 0 */
{
    uint8_t r = 1, b = x;
    for (unsigned e = 254; e; e >>= 1) { if (e & 1) r = gmul(r, b); b = gmul(b, b); }
    return x ? r : 0;
}
static uint8_t rotl8(uint8_t v, unsigned n) { return (uint8_t)((v << n) | (v >> (8 - n))); }
static uint8_t sbox(uint8_t x)
{
    uint8_t i = ginv(x);
    return i ^ rotl8(i, 1) ^ rotl8(i, 2) ^ rotl8(i, 3) ^ rotl8(i, 4) ^ 0x63;
}
static uint8_t isbox(uint8_t y)
{
    uint8_t x = rotl8(y, 1) ^ rotl8(y, 3) ^ rotl8(y, 6) ^ 0x05;
    return ginv(x);
}

static void aes_round(uint8_t s[16], int dec)
{
    uint8_t t[16];
    for (unsigned c = 0; c < 4; c++)                         /* (Inv)ShiftRows: byte r + 4c is row r, column c */
        for (unsigned r = 0; r < 4; r++)
            t[r + 4 * c] = s[r + 4 * ((dec ? c + 4 - r : c + r) & 3)];
    for (unsigned i = 0; i < 16; i++) s[i] = dec ? isbox(t[i]) : sbox(t[i]);
}

static void aes_mix(uint8_t s[16], int inv)
{
    static const uint8_t f[2][4] = { { 2, 3, 1, 1 }, { 14, 11, 13, 9 } };
    uint8_t t[16];
    for (unsigned c = 0; c < 4; c++)
        for (unsigned r = 0; r < 4; r++) {
            uint8_t v = 0;
            for (unsigned k = 0; k < 4; k++) v ^= gmul(s[((r + k) & 3) + 4 * c], f[inv][k]);
            t[r + 4 * c] = v;
        }
    __builtin_memcpy(s, t, 16);
}

/* ---------------------------------------------------------------- SHA */
static uint32_t sha_choose(uint32_t x, uint32_t y, uint32_t z) { return ((y ^ z) & x) ^ z; }
static uint32_t sha_parity(uint32_t x, uint32_t y, uint32_t z) { return x ^ y ^ z; }
static uint32_t sha_major(uint32_t x, uint32_t y, uint32_t z) { return (x & y) | ((x | y) & z); }

static void sha256_hash(q128 *x, q128 *y, const q128 *w)
{
    for (unsigned e = 0; e < 4; e++) {
        uint32_t chs = sha_choose(y->w[0], y->w[1], y->w[2]);
        uint32_t maj = sha_major(x->w[0], x->w[1], x->w[2]);
        uint32_t t = y->w[3] + (ror32(y->w[0], 6) ^ ror32(y->w[0], 11) ^ ror32(y->w[0], 25)) + chs + w->w[e];
        x->w[3] += t;
        y->w[3] = t + (ror32(x->w[0], 2) ^ ror32(x->w[0], 13) ^ ror32(x->w[0], 22)) + maj;
        /* (Y:X) = ROL(Y:X, 32) */
        uint32_t y3 = y->w[3], x3 = x->w[3];
        y->w[3] = y->w[2]; y->w[2] = y->w[1]; y->w[1] = y->w[0]; y->w[0] = x3;
        x->w[3] = x->w[2]; x->w[2] = x->w[1]; x->w[1] = x->w[0]; x->w[0] = y3;
    }
}

static uint32_t s0_256(uint32_t v) { return ror32(v, 7) ^ ror32(v, 18) ^ (v >> 3); }
static uint32_t s1_256(uint32_t v) { return ror32(v, 17) ^ ror32(v, 19) ^ (v >> 10); }

/* 3 registers same length, A = 1100, B = 0, Q = 1: SHA1C/P/M/SU0 (U=0), SHA256H/H2/SU1 (U=1). -1 = not one */
int arm32_crypto3(arm32_cpu *cpu, uint32_t a32)
{
    unsigned U = BIT(a32, 24), D = BIT(a32, 22), N = BIT(a32, 7), Q = BIT(a32, 6), M = BIT(a32, 5);
    unsigned op = BITS(a32, 21, 20);
    if (BITS(a32, 11, 8) != 12 || BIT(a32, 4) || !Q) return -1;
    if (U && op == 3) return -1;
    unsigned d = DN(BITS(a32, 15, 12), D), n = DN(BITS(a32, 19, 16), N), m = DN(a32 & 15, M);
    if ((d | n | m) & 1) return ARM32_EV_UNDEFINED;
    q128 x, y, w;
    qget(cpu, &x, d); qget(cpu, &y, n); qget(cpu, &w, m);
    if (!U && op < 3) {                                      /* SHA1C / SHA1P / SHA1M: Qd = abcd, Sn = e, Qm = wk */
        uint32_t e = y.w[0];
        for (unsigned i = 0; i < 4; i++) {
            uint32_t t = op == 0 ? sha_choose(x.w[1], x.w[2], x.w[3])
                       : op == 1 ? sha_parity(x.w[1], x.w[2], x.w[3]) : sha_major(x.w[1], x.w[2], x.w[3]);
            e += rol(x.w[0], 5) + t + w.w[i];
            x.w[1] = rol(x.w[1], 30);
            uint32_t x3 = x.w[3];
            x.w[3] = x.w[2]; x.w[2] = x.w[1]; x.w[1] = x.w[0]; x.w[0] = e;
            e = x3;
        }
        qput(cpu, &x, d);
    } else if (!U) {                                         /* SHA1SU0 */
        q128 r = { { x.w[2] ^ x.w[0] ^ w.w[0], x.w[3] ^ x.w[1] ^ w.w[1],
                     y.w[0] ^ x.w[2] ^ w.w[2], y.w[1] ^ x.w[3] ^ w.w[3] } };
        qput(cpu, &r, d);
    } else if (op == 0) {                                    /* SHA256H */
        sha256_hash(&x, &y, &w);
        qput(cpu, &x, d);
    } else if (op == 1) {                                    /* SHA256H2 */
        sha256_hash(&y, &x, &w);
        qput(cpu, &x, d);
    } else {                                                 /* SHA256SU1: Qd, Qn, Qm */
        uint32_t t0[4] = { y.w[1], y.w[2], y.w[3], w.w[0] };
        q128 r;
        r.w[0] = s1_256(w.w[2]) + x.w[0] + t0[0];
        r.w[1] = s1_256(w.w[3]) + x.w[1] + t0[1];
        r.w[2] = s1_256(r.w[0]) + x.w[2] + t0[2];
        r.w[3] = s1_256(r.w[1]) + x.w[3] + t0[3];
        qput(cpu, &r, d);
    }
    return ARM32_EV_NONE;
}

/* 2 registers miscellaneous (U=1, bits 21:20 = 11, bit 11 = 0): AES (size 00, A 00, bits 11:8 = 0011),
 * SHA1H (size 10, A 01, bits 11:6 = 001011), SHA1SU1 / SHA256SU0 (size 10, A 10, bits 11:6 = 00111x). -1 = not one */
int arm32_crypto2(arm32_cpu *cpu, uint32_t a32)
{
    unsigned size = BITS(a32, 19, 18), A = BITS(a32, 17, 16), op = BITS(a32, 11, 6);
    unsigned D = BIT(a32, 22), M = BIT(a32, 5);
    unsigned d = DN(BITS(a32, 15, 12), D), m = DN(a32 & 15, M);
    int kind;
    if (size == 0 && A == 0 && (op >> 2) == 3) kind = op & 3;          /* 0 AESE, 1 AESD, 2 AESMC, 3 AESIMC */
    else if (size == 2 && A == 1 && op == 0x0b) kind = 4;               /* SHA1H */
    else if (size == 2 && A == 2 && op == 0x0e) kind = 5;               /* SHA1SU1 */
    else if (size == 2 && A == 2 && op == 0x0f) kind = 6;               /* SHA256SU0 */
    else return -1;
    if ((d | m) & 1) return ARM32_EV_UNDEFINED;
    q128 x, y, r;
    qget(cpu, &x, d); qget(cpu, &y, m);
    switch (kind) {
    case 0: case 1: {
        uint8_t s[16];
        for (unsigned i = 0; i < 4; i++) x.w[i] ^= y.w[i];
        __builtin_memcpy(s, x.w, 16);
        aes_round(s, kind);
        __builtin_memcpy(r.w, s, 16);
        break;
    }
    case 2: case 3: {
        uint8_t s[16];
        __builtin_memcpy(s, y.w, 16);
        aes_mix(s, kind == 3);
        __builtin_memcpy(r.w, s, 16);
        break;
    }
    case 4:
        r.w[0] = rol(y.w[0], 30); r.w[1] = r.w[2] = r.w[3] = 0;
        break;
    case 5: {
        uint32_t t[4] = { x.w[0] ^ y.w[1], x.w[1] ^ y.w[2], x.w[2] ^ y.w[3], x.w[3] };
        r.w[0] = rol(t[0], 1); r.w[1] = rol(t[1], 1); r.w[2] = rol(t[2], 1);
        r.w[3] = rol(t[3], 1) ^ rol(t[0], 2);
        break;
    }
    default: {
        uint32_t t[4] = { x.w[1], x.w[2], x.w[3], y.w[0] };
        for (unsigned i = 0; i < 4; i++) r.w[i] = s0_256(t[i]) + x.w[i];
        break;
    }
    }
    qput(cpu, &r, d);
    return ARM32_EV_NONE;
}

/* VMULL.P64 Qd, Dn, Dm: carry-less 64 x 64 -> 128 */
void arm32_pmull64(arm32_cpu *cpu, unsigned d, unsigned n, unsigned m)
{
    uint64_t a = cpu->ctx->D[n], b = cpu->ctx->D[m], lo = 0, hi = 0;
    for (unsigned k = 0; k < 64; k++)
        if ((b >> k) & 1) { lo ^= a << k; if (k) hi ^= a >> (64 - k); }
    cpu->ctx->D[d] = lo;
    cpu->ctx->D[d + 1] = hi;
}

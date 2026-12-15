/* Guest workloads for the ARM32 interpreter (Thumb-2, freestanding, raw binary at 0x10000): the block cache lockstep test
 * (test_blocks.c) runs them on both engines and compares; they double as benchmarks.
 * bench_main(id, scale) runs one workload and returns a checksum. Workloads mimic what the field case does:
 * GC-style compaction (memmove + pointer fix-up), pointer chasing, hash table build, sort, call-heavy recursion,
 * string compares / binary search (reflection tables), a little VFP, and VFP / Advanced SIMD forms one by one. SPDX-License-Identifier: BSD-2-Clause-Patent */
typedef unsigned int u32;
typedef unsigned short u16;
typedef unsigned char u8;
typedef int i32;
typedef unsigned long long u64;

#define HEAP ((u8 *)0x01000000)

__attribute__((noinline)) void *my_memmove(void *d, const void *s, u32 n)
{
    u8 *dd = d; const u8 *ss = s;
    if (dd < ss) {
        if ((((u32)dd | (u32)ss) & 3) == 0) {
            while (n >= 16) { u32 a = ((u32 *)ss)[0], b = ((u32 *)ss)[1], c = ((u32 *)ss)[2], e = ((u32 *)ss)[3];
                ((u32 *)dd)[0] = a; ((u32 *)dd)[1] = b; ((u32 *)dd)[2] = c; ((u32 *)dd)[3] = e; dd += 16; ss += 16; n -= 16; }
            while (n >= 4) { *(u32 *)dd = *(u32 *)ss; dd += 4; ss += 4; n -= 4; }
        }
        while (n--) *dd++ = *ss++;
    } else if (dd > ss) {
        dd += n; ss += n;
        while (n--) *--dd = *--ss;
    }
    return d;
}

__attribute__((noinline)) void my_memset(void *d, int c, u32 n) { u8 *p = d; while (n--) *p++ = (u8)c; }

static u32 rng_state;
static u32 rnd(void) { rng_state = rng_state * 1103515245u + 12345u; return rng_state >> 8; }

/* ---- 1. GC-style compaction: objects with header {size, mark, fwd}, a reference field, slide live ones down ---- */
typedef struct obj { u32 size; u32 mark; struct obj *fwd; struct obj *ref; u32 payload[]; } obj;

static u32 bench_gc(u32 scale)
{
    u32 sum = 0;
    for (u32 round = 0; round < scale; round++) {
        u8 *heap = HEAP, *p = heap;
        u32 nobj = 4000;
        obj *prev = 0;
        rng_state = 1234 + round;
        for (u32 i = 0; i < nobj; i++) {
            u32 sz = 16 + 4 * (rnd() % 12);
            obj *o = (obj *)p;
            o->size = sz; o->mark = (rnd() % 3) != 0; o->fwd = 0; o->ref = prev;
            for (u32 j = 0; j < (sz - 16) / 4; j++) o->payload[j] = i * 7 + j;
            prev = o;
            p += sz;
        }
        u8 *end = p;
        /* plan: forwarding addresses */
        u8 *free = heap;
        for (p = heap; p < end; p += ((obj *)p)->size) {
            obj *o = (obj *)p;
            if (o->mark) { o->fwd = (obj *)free; free += o->size; }
        }
        /* fix references */
        for (p = heap; p < end; p += ((obj *)p)->size) {
            obj *o = (obj *)p;
            if (o->mark) {
                obj *r = o->ref;
                while (r && !r->mark) r = r->ref;
                o->ref = r ? r->fwd : 0;
            }
        }
        /* slide */
        for (p = heap; p < end; ) {
            obj *o = (obj *)p;
            u32 sz = o->size;
            if (o->mark) my_memmove(o->fwd, o, sz);
            p += sz;
        }
        for (p = heap; p < free; p += ((obj *)p)->size) sum += ((obj *)p)->payload[0] + (u32)((obj *)p)->ref;
    }
    return sum;
}

/* ---- 2. pointer chasing over a shuffled linked list ---- */
static u32 bench_chase(u32 scale)
{
    u32 n = 1 << 15;
    u32 *next = (u32 *)HEAP;
    u32 *perm = next + n;
    rng_state = 99;
    for (u32 i = 0; i < n; i++) perm[i] = i;
    for (u32 i = n - 1; i > 0; i--) { u32 j = rnd() % (i + 1); u32 t = perm[i]; perm[i] = perm[j]; perm[j] = t; }
    for (u32 i = 0; i < n; i++) next[perm[i]] = perm[(i + 1) & (n - 1)];
    u32 x = 0, sum = 0;
    for (u32 k = 0; k < scale * n; k++) { x = next[x]; sum += x; }
    return sum;
}

/* ---- 3. hash table build: string keys, FNV hash, open addressing ---- */
typedef struct ent { const char *key; u32 len; u32 val; } ent;

static u32 hash(const char *s, u32 len) { u32 h = 2166136261u; for (u32 i = 0; i < len; i++) h = (h ^ (u8)s[i]) * 16777619u; return h; }
static int keq(const char *a, const char *b, u32 n) { for (u32 i = 0; i < n; i++) if (a[i] != b[i]) return 0; return 1; }

static u32 bench_hash(u32 scale)
{
    u32 sum = 0;
    for (u32 round = 0; round < scale; round++) {
        char *strs = (char *)HEAP;
        u32 nkeys = 6000, cap = 16384;
        ent *tab = (ent *)(HEAP + 0x100000);
        my_memset(tab, 0, cap * sizeof(ent));
        rng_state = 7 + round;
        char *s = strs;
        for (u32 i = 0; i < nkeys; i++) {
            u32 len = 6 + rnd() % 20;
            for (u32 j = 0; j < len; j++) s[j] = 'a' + rnd() % 26;
            u32 h = hash(s, len) & (cap - 1);
            while (tab[h].key && !(tab[h].len == len && keq(tab[h].key, s, len))) h = (h + 1) & (cap - 1);
            if (!tab[h].key) { tab[h].key = s; tab[h].len = len; }
            tab[h].val += i;
            s += len;
        }
        /* lookups */
        s = strs;
        rng_state = 7 + round;
        for (u32 i = 0; i < nkeys; i++) {
            u32 len = 6 + rnd() % 20;
            for (u32 j = 0; j < len; j++) rnd();
            u32 h = hash(s, len) & (cap - 1);
            while (tab[h].key && !(tab[h].len == len && keq(tab[h].key, s, len))) h = (h + 1) & (cap - 1);
            sum += tab[h].val;
            s += len;
        }
    }
    return sum;
}

/* ---- 4. sort: quicksort + insertion sort on ints ---- */
static void isort(i32 *a, i32 n) { for (i32 i = 1; i < n; i++) { i32 v = a[i], j = i - 1; while (j >= 0 && a[j] > v) { a[j + 1] = a[j]; j--; } a[j + 1] = v; } }
static void qsort_i(i32 *a, i32 n)
{
    while (n > 16) {
        i32 p = a[n / 2], i = 0, j = n - 1;
        while (i <= j) {
            while (a[i] < p) i++;
            while (a[j] > p) j--;
            if (i <= j) { i32 t = a[i]; a[i] = a[j]; a[j] = t; i++; j--; }
        }
        if (j + 1 < n - i) { qsort_i(a, j + 1); a += i; n -= i; }
        else { qsort_i(a + i, n - i); n = j + 1; }
    }
    isort(a, n);
}
static u32 bench_sort(u32 scale)
{
    u32 sum = 0;
    for (u32 round = 0; round < scale; round++) {
        i32 *a = (i32 *)HEAP;
        u32 n = 20000;
        rng_state = 5 + round;
        for (u32 i = 0; i < n; i++) a[i] = (i32)rnd();
        qsort_i(a, n);
        for (u32 i = 0; i < n; i += 97) sum += a[i];
    }
    return sum;
}

/* ---- 5. call-heavy recursion ---- */
__attribute__((noinline)) static u32 fib(u32 n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }
__attribute__((noinline)) static u32 ack(u32 m, u32 n) { if (!m) return n + 1; if (!n) return ack(m - 1, 1); return ack(m - 1, ack(m, n - 1)); }
static u32 bench_calls(u32 scale) { u32 s = 0; for (u32 i = 0; i < scale; i++) s += fib(14 + (i & 3)) + ack(2, 20 + (i & 15) + (s & 1)); return s; }

/* ---- 6. reflection-table style: sorted name table, binary search with strcmp ---- */
static int my_strcmp(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return (u8)*a - (u8)*b; }
typedef struct rec { const char *name; u32 token; } rec;
static u32 bench_reflect(u32 scale)
{
    char *names = (char *)HEAP;
    rec *tab = (rec *)(HEAP + 0x200000);
    u32 n = 1000, sum = 0;
    rng_state = 11;
    char *s = names;
    for (u32 i = 0; i < n; i++) {
        /* System.Something.Type%u style names */
        const char *pfx = (i & 1) ? "System.Collections.Generic." : "Microsoft.Xbox.Services.";
        u32 k = 0;
        while (pfx[k]) { s[k] = pfx[k]; k++; }
        u32 v = rnd();
        for (u32 j = 0; j < 8; j++) s[k++] = 'A' + ((v >> (j * 3)) & 15);
        s[k++] = 0;
        tab[i].name = s; tab[i].token = i;
        s += k;
    }
    /* insertion sort the table by name (n^2/4 strcmp: the "table build") */
    for (u32 i = 1; i < n; i++) {
        rec r = tab[i]; i32 j = (i32)i - 1;
        while (j >= 0 && my_strcmp(tab[j].name, r.name) > 0) { tab[j + 1] = tab[j]; j--; }
        tab[j + 1] = r;
    }
    for (u32 round = 0; round < scale; round++) {
        for (u32 i = 0; i < n; i += 3) {
            const char *key = tab[(i * 7 + round) % n].name;
            u32 lo = 0, hi = n;
            while (lo < hi) { u32 mid = (lo + hi) / 2; int c = my_strcmp(tab[mid].name, key); if (!c) { sum += tab[mid].token; break; } if (c < 0) lo = mid + 1; else hi = mid; }
        }
    }
    return sum;
}

/* ---- 7. a little VFP: n-body-ish double math and float dot products ---- */
static u32 bench_fp(u32 scale)
{
    double x[64], v[64];
    float *fa = (float *)HEAP, *fb = fa + 4096;
    for (int i = 0; i < 64; i++) { x[i] = i * 0.5; v[i] = 0; }
    for (int i = 0; i < 4096; i++) { fa[i] = i * 0.25f; fb[i] = 1.0f / (i + 1); }
    float acc = 0;
    for (u32 r = 0; r < scale; r++) {
        for (int i = 0; i < 64; i++) {
            double f = 0;
            for (int j = 0; j < 64; j += 4) { double d = x[j] - x[i]; f += d / (d * d + 1.0); }
            v[i] += f * 0.01;
        }
        for (int i = 0; i < 64; i++) x[i] += v[i];
        for (int i = 0; i < 4096; i++) acc += fa[i] * fb[i];
    }
    return (u32)(i32)(x[7] * 1000) + (u32)(i32)acc;
}

/* ---- 8. VFP / Advanced SIMD as compiled code and ntdll use them: special operands in every FPSCR mode, conversions,
 * compares into branches, the register-list and structure loads / stores (with writeback, misaligned, a register
 * stride), LDM / STM with other bases, TPIDRURW reads, PLD ---- */
static const u32 fspecial[] = { 0, 0x80000000, 0x00000001, 0x80400000, 0x7f800000, 0xff800000, 0x7fc00001, 0x7f800001,
                                0x3fc00000, 0xc0500000, 0x4f000000, 0xcf000001, 0x7149f2ca, 0x00800000, 0x3eaaaaab, 0x4effffff };
static const u64 dspecial[] = { 0, 0x8000000000000000ull, 1, 0x8008000000000000ull, 0x7ff0000000000000ull,
                                0x7ff8000000000001ull, 0x7ff0000000000001ull, 0x3ff8000000000000ull, 0xc00a000000000000ull,
                                0x41e0000000000000ull, 0xc1e0000000200000ull, 0x0010000000000000ull, 0x3fd5555555555555ull,
                                0x41dfffffffc00000ull, 0x47efffffe0000000ull, 0x36a0000000000000ull };
static float fbits(u32 u) { float f; __builtin_memcpy(&f, &u, 4); return f; }
static double dbits(u64 u) { double d; __builtin_memcpy(&d, &u, 8); return d; }
static u32 fu(float f) { u32 u; __builtin_memcpy(&u, &f, 4); return u; }
static u64 du(double d) { u64 u; __builtin_memcpy(&u, &d, 8); return u; }
static u32 vmrs(void) { u32 v; __asm__ volatile("vmrs %0, fpscr" : "=r"(v)); return v; }
static void vmsr(u32 v) { __asm__ volatile("vmsr fpscr, %0" : : "r"(v) : "memory"); }

__attribute__((noinline)) static u32 fp_ops(u32 sel)
{
    u32 h = 0;
    for (u32 i = 0; i < 16; i++) for (u32 j = 0; j < 16; j++) {
        volatile float fa = fbits(fspecial[i]), fb = fbits(fspecial[(j + sel) & 15]), fc = fbits(fspecial[(i + j) & 15]);
        volatile double da = dbits(dspecial[i]), db = dbits(dspecial[(j + sel) & 15]), dc = dbits(dspecial[(i * 3 + j) & 15]);
        float a = fa, b = fb, c = fc;
        double x = da, y = db, z = dc;
        h = h * 31 + fu(a + b); h = h * 31 + fu(a - b); h = h * 31 + fu(a * b); h = h * 31 + fu(a / b);
        h = h * 31 + fu(c + a * b); h = h * 31 + fu(c - a * b); h = h * 31 + fu(-(a * b)); h = h * 31 + fu(-c - a * b);
        float t1 = c, t2 = c, t3; double t4 = z, t5;
        __asm__ volatile("vfma.f32 %0, %3, %4\n\tvfms.f32 %1, %3, %4\n\tvsqrt.f32 %2, %4" : "+t"(t1), "+t"(t2), "=&t"(t3) : "t"(a), "t"(b));
        __asm__ volatile("vfnma.f64 %P0, %P2, %P3\n\tvsqrt.f64 %P1, %P3" : "+w"(t4), "=&w"(t5) : "w"(x), "w"(y));
        h = h * 31 + fu(t1); h = h * 31 + fu(t2); h = h * 31 + fu(t3);
        h = h * 31 + (u32)du(x + y); h = h * 31 + (u32)(du(x * y) >> 20); h = h * 31 + (u32)(du(x / y) >> 7);
        h = h * 31 + (u32)(du(z - x * y) >> 3); h = h * 31 + (u32)(du(t4) >> 11);
        h = h * 31 + (u32)(du(t5) >> 13);
        h = h * 31 + fu((float)x) + (u32)(du((double)b) >> 29);
        h = h * 31 + (u32)(i32)a + (u32)b + (u32)(i32)y + (u32)x;           /* towards zero */
        i32 r; __asm__ volatile("vcvtr.s32.f32 %0, %1" : "=t"(r) : "t"(a)); h = h * 31 + (u32)r;   /* FPSCR rounding */
        u32 ur; __asm__ volatile("vcvtr.u32.f64 %0, %P1" : "=t"(ur) : "w"(y)); h = h * 31 + ur;
        h = h * 31 + fu((float)(i32)fspecial[j]) + fu((float)fspecial[i]) + (u32)du((double)(i32)fspecial[j]);
        h = h * 31 + (a < b) + 2 * (a == b) + 4 * (a > b) + 8 * (x <= y) + 16 * (x != y) + 32 * (a >= 0.0f) + 64 * (y < 0.0);
        u32 n; __asm__ volatile("vcmp.f32 %1, %2\n\tvmrs APSR_nzcv, fpscr\n\tite ge\n\tmovge %0, #1\n\tmovlt %0, #2" : "=r"(n) : "t"(a), "t"(b) : "cc");
        h = h * 31 + n;
        __asm__ volatile("vcmpe.f64 %P1, #0\n\tvmrs APSR_nzcv, fpscr\n\tite vs\n\tmovvs %0, #3\n\tmovvc %0, #4" : "=r"(n) : "w"(x) : "cc");
        h = h * 31 + n;
        float m; __asm__ volatile("vmov.f32 %0, #-1.25\n\tvabs.f32 %0, %0\n\tvneg.f32 %0, %0" : "=t"(m)); h = h * 31 + fu(m);
        double md; __asm__ volatile("vmov.f64 %P0, #31.0\n\tvnmul.f64 %P0, %P0, %P1" : "=w"(md) : "w"(y)); h = h * 31 + (u32)(du(md) >> 32);
    }
    return h + vmrs();
}

__attribute__((noinline)) static u32 neon_ops(u8 *buf, u32 n, u32 seed)
{
    u32 h = seed;
    u8 *src = buf, *dst = buf + 0x8000;
    for (u32 off = 0; off < 8; off++) {
        u8 *s = src + off, *d = dst + 3 * off;
        u32 cnt = n, stride = 24;
        __asm__ volatile(
            "1:\n\t"
            "pld [%0, #64]\n\t"
            "vld1.8 {d0-d3}, [%0]!\n\t"
            "subs %2, #32\n\t"
            "vst1.8 {d0-d3}, [%1]!\n\t"
            "bhi 1b\n\t"
            : "+r"(s), "+r"(d), "+r"(cnt) : : "d0", "d1", "d2", "d3", "cc", "memory");
        s = src + off * 5; d = dst + 0x2000 + off;
        __asm__ volatile(
            "vld1.32 {d4, d5}, [%0], %2\n\t"
            "vld1.16 {d6}, [%0]!\n\t"
            "vld1.64 {d7, d8, d9}, [%0]\n\t"
            "vadd.i8 q8, q2, q3\n\t"
            "vsub.i16 q9, q2, q4\n\t"
            "vadd.i32 d20, d4, d9\n\t"
            "vsub.i64 d21, d8, d5\n\t"
            "vand q11, q8, q9\n\t"
            "veor q12, q8, q2\n\t"
            "vorr q13, q9, q12\n\t"
            "vbic d28, d20, d21\n\t"
            "vbsl q11, q12, q13\n\t"
            "vmul.i16 q14, q8, q9\n\t"
            "vst1.8 {d16-d19}, [%1]!\n\t"
            "vst1.16 {d20-d23}, [%1], %2\n\t"
            "vst1.32 {d24-d26}, [%1]!\n\t"
            "vst1.64 {d27}, [%1]\n\t"
            "vst1.8 {d28, d29}, [%1]\n\t"
            : "+r"(s), "+r"(d) : "r"(stride)
            : "d4", "d5", "d6", "d7", "d8", "d9", "d16", "d17", "d18", "d19", "d20", "d21", "d22", "d23", "d24", "d25",
              "d26", "d27", "d28", "d29", "memory");
        h = h * 31 + (u32)s + (u32)d;
    }
    /* register lists */
    u32 *w = (u32 *)(buf + 0x6000);
    for (u32 i = 0; i < 64; i++) w[i] = rnd();
    u32 *p = w, *q = w + 40;
    __asm__ volatile(
        "vpush {d8-d11}\n\t"
        "vldmia %0!, {d8-d11}\n\t"
        "vldmia %0, {s0-s5}\n\t"
        "vstmdb %1!, {s1-s4}\n\t"
        "vstmia %1, {d9-d10}\n\t"
        "vldr d12, [%0, #-16]\n\t"
        "vldr s7, [%0, #12]\n\t"
        "vstr d11, [%1, #24]\n\t"
        "vstr s6, [%1, #-4]\n\t"
        "vmov r4, r5, d12\n\t"
        "vmov d13, r5, r4\n\t"
        "vmov r6, s7\n\t"
        "vmov s8, r6\n\t"
        "vmov r6, r8, s3, s4\n\t"
        "vmov s9, s10, r8, r6\n\t"
        "vmov.32 r4, d13[1]\n\t"
        "vmov.32 d14[0], r4\n\t"
        "vstmia %1!, {d12-d14}\n\t"
        "vstmia %1!, {s8-s10}\n\t"
        "vpop {d8-d11}\n\t"
        : "+r"(p), "+r"(q) : : "r4", "r5", "r6", "r8", "d0", "d1", "d2", "d3", "d4", "d5", "d6", "d12", "d13", "d14", "memory");
    h = h * 31 + (u32)p + (u32)q;
    for (u32 i = 0; i < 64; i++) h = h * 31 + w[i];
    /* LDM / STM with other bases, TPIDRURW */
    u32 *a = w, *b = w + 32, t;
    __asm__ volatile(
        "ldmia %0!, {r4-r6, r8}\n\t"
        "stmdb %1!, {r4-r6}\n\t"
        "ldmdb %1, {r5, r8}\n\t"
        "stmia %1, {r4-r6, r8}\n\t"
        "ldmia.w %0, {r4, r6, r8}\n\t"
        "stmia.w %1!, {r4, r6, r8}\n\t"
        "mrc p15, 0, %2, c13, c0, 2\n\t"
        : "+r"(a), "+r"(b), "=r"(t) : : "r4", "r5", "r6", "r8", "memory");
    h = h * 31 + (u32)a + (u32)b + t;
    for (u32 i = 0; i < 64; i++) h = h * 31 + w[i];
    return h;
}

static u32 bench_simd(u32 scale)
{
    static const u32 modes[] = { 0, 0x00400000, 0x00800000, 0x00c00000, 0x01000000, 0x02000000, 0x03c00000, 0x03000000 };
    u8 *buf = HEAP + 0x100000;
    u32 h = 0;
    for (u32 i = 0; i < 0x10000; i++) buf[i] = (u8)rnd();
    for (u32 r = 0; r < scale; r++) {
        vmsr(modes[r & 7] | (r & 8 ? 0x9f : 0));          /* rounding, FZ, DN; some flags already set */
        h = h * 31 + fp_ops(r);
        h = h * 31 + vmrs();
        vmsr(0);
        h = h * 31 + neon_ops(buf, 256 + 32 * (r & 7), h);
    }
    return h;
}

u32 bench_main(u32 id, u32 scale)
{
    switch (id) {
    case 0: return bench_gc(scale);
    case 1: return bench_chase(scale);
    case 2: return bench_hash(scale);
    case 3: return bench_sort(scale);
    case 4: return bench_calls(scale);
    case 5: return bench_reflect(scale);
    case 6: return bench_fp(scale);
    case 7: return bench_simd(scale);
    }
    return 0;
}

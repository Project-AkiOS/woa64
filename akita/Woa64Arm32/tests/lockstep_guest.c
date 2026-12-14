/* Guest workloads for the ARM32 interpreter (Thumb-2, freestanding, raw binary at 0x10000): the block cache lockstep test
 * (test_blocks.c) runs them on both engines and compares; they double as benchmarks.
 * bench_main(id, scale) runs one workload and returns a checksum. Workloads mimic what the field case does:
 * GC-style compaction (memmove + pointer fix-up), pointer chasing, hash table build, sort, call-heavy recursion,
 * string compares / binary search (reflection tables), and a little VFP. SPDX-License-Identifier: BSD-2-Clause-Patent */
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
    }
    return 0;
}

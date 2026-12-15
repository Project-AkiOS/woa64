/* Host tests of the predecoded block cache (core/block.c):
 *   lockstep: compiled C workloads (lockstep_guest.c) run on the block engine and on the plain interpreter in two
 *             separate guest memories, compared after every random-length slice (registers, flags, FP state,
 *             instruction count, event) and at the end (memory)
 *   cache behaviour: self-modifying code and invalidation (also of a linked successor), a 32-bit instruction across a
 *             page end, IT blocks split by a page end / a full block / a budget, T32 <-> A32 interworking in a loop,
 *             faults mid-block (exact PC, IT state and registers, compared with the plain interpreter), stop requests,
 *             a cache that overflows and starts over
 * SPDX-License-Identifier: BSD-2-Clause-Patent */
#define _GNU_SOURCE
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include "../core/arm32cpu.h"

#define GUEST_BASE 0x10000u
#define RET        0x1000u
#define STACK_TOP  0x00f00000u
#define HEAP       0x01000000u
#define HEAP_LEN   0x00300000u

static int fails, passes;
static void check(int ok, const char *what) { if (ok) passes++; else { printf("  FAIL %s\n", what); fails++; } }

static uint8_t *new_space(void)
{
    void *p = mmap(NULL, 1ull << 32, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) { perror("mmap 4G"); exit(2); }
    return p;
}

static int same_ctx(const ARM32_CONTEXT *a, const ARM32_CONTEXT *b)
{
    return !memcmp(a->R, b->R, sizeof a->R) && a->Cpsr == b->Cpsr && a->Fpscr == b->Fpscr && !memcmp(a->D, b->D, sizeof a->D);
}

static void show_diff(const ARM32_CONTEXT *a, const ARM32_CONTEXT *b)
{
    for (int i = 0; i < 16; i++) if (a->R[i] != b->R[i]) printf("    r%d %08x / %08x\n", i, a->R[i], b->R[i]);
    if (a->Cpsr != b->Cpsr) printf("    cpsr %08x / %08x\n", a->Cpsr, b->Cpsr);
    if (a->Fpscr != b->Fpscr) printf("    fpscr %08x / %08x\n", a->Fpscr, b->Fpscr);
    for (int i = 0; i < 32; i++) if (a->D[i] != b->D[i]) printf("    d%d %016llx / %016llx\n", i, (unsigned long long)a->D[i], (unsigned long long)b->D[i]);
}

/* ---------------- lockstep against the plain interpreter ---------------- */
static int lockstep(const char *bin)
{
    static const unsigned scale[8] = { 2, 2, 1, 1, 10, 2, 5, 16 };
    uint8_t *ma = new_space(), *mb = new_space();
    FILE *f = fopen(bin, "rb");
    if (!f) { perror(bin); return 1; }
    size_t n = fread(ma + GUEST_BASE, 1, 1 << 20, f);
    fclose(f);
    memcpy(mb + GUEST_BASE, ma + GUEST_BASE, n);
    uint16_t udf = 0xdef0;
    memcpy(ma + RET, &udf, 2); memcpy(mb + RET, &udf, 2);
    struct arm32_cache *k = arm32_cache_new();
    unsigned seed = 12345;
    for (int pass = 0; pass < 2; pass++)
    for (unsigned id = 0; id < 8; id++) {
        static ARM32_CONTEXT ca, cb;
        arm32_cpu a, b;
        memset(&ca, 0, sizeof ca); memset(&a, 0, sizeof a);
        ca.R[0] = id; ca.R[1] = scale[id];
        ca.R[13] = STACK_TOP; ca.R[14] = RET | 1; ca.R[15] = GUEST_BASE | 1; ca.Cpsr = 0x10 | 0x20;
        cb = ca; b = a;
        a.ctx = &ca; b.ctx = &cb;
        a.cache = k;
        unsigned long slices = 0;
        char msg[160];
        int ok = 1;
        for (;;) {
            /* pass 0: short slices (a budget ends in most blocks); pass 1: long ones (chained blocks) */
            seed = seed * 1103515245u + 12345u;
            uint64_t len = pass ? 1 + (seed >> 8) % 200000 : 1 + (seed >> 8) % 97;
            arm32_membase = ma;
            arm32_event ea = arm32_run(&a, len);
            arm32_membase = mb;
            arm32_event eb = arm32_run(&b, len);
            slices++;
            if (ea != eb || a.insn_count != b.insn_count || !same_ctx(&ca, &cb) || a.event_imm != b.event_imm) {
                printf("  lockstep workload %u pass %d slice %lu: event %d / %d, count %llu / %llu\n", id, pass, slices, ea, eb,
                       (unsigned long long)a.insn_count, (unsigned long long)b.insn_count);
                show_diff(&ca, &cb);
                ok = 0;
                break;
            }
            if (ea == ARM32_EV_UDF && a.event_imm == 240) break;
            if (ea != ARM32_EV_LIMIT) { printf("  lockstep workload %u: event %d at %08x\n", id, ea, ca.R[15]); ok = 0; break; }
        }
        if (ok) ok = !memcmp(ma + HEAP, mb + HEAP, HEAP_LEN) && !memcmp(ma + STACK_TOP - 0x10000, mb + STACK_TOP - 0x10000, 0x10000);
        snprintf(msg, sizeof msg, "lockstep workload %u pass %d (%llu insns, %lu slices, result %08x)", id, pass,
                 (unsigned long long)a.insn_count, slices, ca.R[0]);
        check(ok, msg);
    }
    uint64_t builds, resets; uint32_t bytes;
    arm32_cache_stats(k, &builds, &resets, &bytes);
    printf("  lockstep cache: %llu blocks decoded, %llu resets, %u bytes\n", (unsigned long long)builds, (unsigned long long)resets, bytes);
    arm32_cache_free(k);
    munmap(ma, 1ull << 32); munmap(mb, 1ull << 32);
    arm32_membase = 0;
    return 0;
}

/* ---------------- small programs ---------------- */
static uint8_t *M;
static void put16(uint32_t a, uint16_t v) { memcpy(M + a, &v, 2); }
static void put32t(uint32_t a, uint32_t v) { put16(a, (uint16_t)(v >> 16)); put16(a + 2, (uint16_t)v); }   /* T32 */
static void put32a(uint32_t a, uint32_t v) { memcpy(M + a, &v, 4); }                                       /* A32 */

/* encoders for the few Thumb forms used below */
static uint16_t t_movs(unsigned rd, unsigned imm) { return (uint16_t)(0x2000 | (rd << 8) | imm); }
static uint16_t t_adds8(unsigned rd, unsigned imm) { return (uint16_t)(0x3000 | (rd << 8) | imm); }
static uint16_t t_subs8(unsigned rd, unsigned imm) { return (uint16_t)(0x3800 | (rd << 8) | imm); }
static uint16_t t_cmp8(unsigned rn, unsigned imm) { return (uint16_t)(0x2800 | (rn << 8) | imm); }
static uint16_t t_ldr(unsigned rt, unsigned rn, unsigned imm5) { return (uint16_t)(0x6800 | (imm5 << 6) | (rn << 3) | rt); }
static uint16_t t_bx(unsigned rm) { return (uint16_t)(0x4700 | (rm << 3)); }
static uint16_t t_blx(unsigned rm) { return (uint16_t)(0x4780 | (rm << 3)); }
static uint16_t t_bne(int32_t off) { return (uint16_t)(0xd100 | ((off >> 1) & 0xff)); }   /* off from pc + 4 */
static uint16_t t_it(unsigned firstcond, unsigned mask) { return (uint16_t)(0xbf00 | (firstcond << 4) | mask); }
static const uint16_t T_UDF = 0xdef0, T_NOP = 0xbf00;
static uint32_t t_bl(uint32_t from, uint32_t to)
{
    int32_t off = (int32_t)(to - (from + 4));
    uint32_t s = (off >> 24) & 1, i1 = (off >> 23) & 1, i2 = (off >> 22) & 1, j1 = !i1 ^ s, j2 = !i2 ^ s;
    return 0xf000d000u | (s << 26) | (((off >> 12) & 0x3ff) << 16) | (j1 << 13) | (j2 << 11) | ((off >> 1) & 0x7ff);
}
static uint32_t t_movw(unsigned rd, unsigned imm16)
{
    return 0xf2400000u | ((imm16 >> 12) << 16) | (((imm16 >> 11) & 1) << 26) | (((imm16 >> 8) & 7) << 12) | (rd << 8) | (imm16 & 0xff);
}

static arm32_cpu cpu;
static ARM32_CONTEXT ctx;
static struct arm32_cache *cache;

static void reset_cpu(uint32_t pc, int thumb)
{
    memset(&ctx, 0, sizeof ctx);
    struct arm32_cache *k = cpu.cache;
    memset(&cpu, 0, sizeof cpu);
    cpu.ctx = &ctx;
    cpu.cache = k;
    ctx.R[13] = STACK_TOP;
    ctx.R[14] = RET | 1;
    ctx.R[15] = pc | (thumb ? 1 : 0);
    ctx.Cpsr = 0x10 | (thumb ? 0x20 : 0);
}
static int ran_to_end(arm32_event ev) { return ev == ARM32_EV_UDF && cpu.event_imm == 240; }

static void test_smc(void)
{
    char msg[128];
    uint32_t a = 0x20000;
    put16(a, t_movs(0, 1)); put16(a + 2, T_UDF);
    for (int i = 0; i < 2; i++) { reset_cpu(a, 1); arm32_run(&cpu, 1000); }
    check(ctx.R[0] == 1, "smc: first version runs");
    put16(a, t_movs(0, 2));
    arm32_invalidate(a, 2);
    reset_cpu(a, 1);
    arm32_event ev = arm32_run(&cpu, 1000);
    check(ran_to_end(ev) && ctx.R[0] == 2, "smc: rewritten code runs after arm32_invalidate");

    /* a linked successor on another page: A calls B in a loop (B linked from A's BL), B is rewritten */
    uint32_t A = 0x21000, B = 0x22000;
    put16(A, t_movs(4, 3));                         /* r4 = 3 iterations */
    put32t(A + 2, t_bl(A + 2, B));
    put16(A + 6, t_subs8(4, 1));
    put16(A + 8, t_bne((int32_t)(A + 2) - (int32_t)(A + 8 + 4)));
    put16(A + 10, T_UDF);
    put16(B, t_adds8(0, 1)); put16(B + 2, t_bx(14));
    reset_cpu(A, 1);
    arm32_run(&cpu, 1000);
    check(ctx.R[0] == 3, "smc: call loop, first version");
    put16(B, t_adds8(0, 10));
    arm32_invalidate(B, 4);
    reset_cpu(A, 1);
    ev = arm32_run(&cpu, 1000);
    snprintf(msg, sizeof msg, "smc: linked callee rewritten (r0 = %u, want 30)", ctx.R[0]);
    check(ran_to_end(ev) && ctx.R[0] == 30, msg);
    put16(B, t_adds8(0, 100));
    arm32_invalidate_all();
    reset_cpu(A, 1);
    ev = arm32_run(&cpu, 1000);
    check(ran_to_end(ev) && ctx.R[0] == 300, "smc: arm32_invalidate_all");
    /* the same bytes written again but not invalidated keep running the cached copy, as an I-cache would */
}

static void test_pages(void)
{
    char msg[128];
    /* 16-bit instructions up to a page end, a 32-bit one across it, more after it */
    uint32_t a = 0x40ff6;
    put16(a, t_movs(1, 1)); put16(a + 2, t_movs(2, 2)); put16(a + 4, t_movs(3, 3));
    put32t(a + 8, t_movw(0, 0x1234));               /* at 0x40ffe..0x41001 */
    put16(a + 6, T_NOP);
    put16(a + 12, t_adds8(1, 4)); put16(a + 14, T_UDF);
    for (int i = 0; i < 3; i++) {
        reset_cpu(a, 1);
        arm32_event ev = arm32_run(&cpu, 1000);
        snprintf(msg, sizeof msg, "page end: 32-bit instruction across it (run %d)", i);
        check(ran_to_end(ev) && ctx.R[0] == 0x1234 && ctx.R[1] == 5 && ctx.R[2] == 2 && ctx.R[3] == 3 && cpu.insn_count == 6, msg);
    }
    /* a loop whose body crosses a page end (fall-through link from one page to the next) */
    uint32_t l = 0x42ff8;
    put16(l - 2, t_movs(4, 50));
    put16(l, t_adds8(0, 1)); put16(l + 2, t_adds8(0, 1)); put16(l + 4, t_adds8(0, 1)); put16(l + 6, t_adds8(0, 1));
    put16(l + 8, t_adds8(0, 1)); put16(l + 10, t_subs8(4, 1));
    put16(l + 12, t_bne((int32_t)l - (int32_t)(l + 12 + 4)));
    put16(l + 14, T_UDF);
    reset_cpu(l - 2, 1);
    arm32_event ev = arm32_run(&cpu, 100000);
    check(ran_to_end(ev) && ctx.R[0] == 250, "page end: loop body across it");
}

/* run the same code on the plain interpreter for reference */
static void ref_run(uint32_t pc, int thumb, const ARM32_CONTEXT *init, ARM32_CONTEXT *out, arm32_event *ev, uint64_t max)
{
    static ARM32_CONTEXT c2;
    arm32_cpu p;
    c2 = *init;
    memset(&p, 0, sizeof p);
    p.ctx = &c2;
    (void)pc; (void)thumb;
    *ev = arm32_run(&p, max);
    *out = c2;
}

static void test_it(void)
{
    char msg[160];
    /* ITTT EQ across a page end, entered with Z set and clear */
    uint32_t a = 0x50ffa;
    put16(a, t_cmp8(5, 7));
    put16(a + 2, t_it(0 /* EQ */, 0x2));            /* ITTT: firstcond EQ, mask 0010 */
    put16(a + 4, t_movs(0, 1));                     /* 0x50ffe */
    put16(a + 6, t_movs(1, 2));                     /* 0x51000: next page */
    put16(a + 8, t_movs(2, 3));
    put16(a + 10, t_movs(3, 9)); put16(a + 12, T_UDF);
    for (int z = 0; z < 2; z++) for (int rep = 0; rep < 2; rep++) {
        reset_cpu(a, 1);
        ctx.R[5] = z ? 7 : 8;
        ARM32_CONTEXT init = ctx, ref; arm32_event rev;
        arm32_event ev = arm32_run(&cpu, 1000);
        ref_run(a, 1, &init, &ref, &rev, 1000);
        snprintf(msg, sizeof msg, "IT block across a page end (Z=%d, run %d)", z, rep);
        check(ev == rev && same_ctx(&ctx, &ref) && ctx.R[0] == (z ? 1u : 0u) && ctx.R[3] == 9, msg);
    }
    /* an IT block that starts as instruction 63 of a block (the block is full in the middle of it), and budgets that
     * end at every instruction of it */
    uint32_t b = 0x60000;
    for (int i = 0; i < 62; i++) put16(b + 2 * i, t_adds8(6, 1));
    put16(b + 124, t_cmp8(5, 7));
    put16(b + 126, t_it(1 /* NE */, 0x4));          /* ITE NE: firstcond NE, mask 0100... -> IT NE, x */
    put16(b + 128, t_movs(0, 1));
    put16(b + 130, t_movs(1, 2));
    put16(b + 132, t_movs(2, 3)); put16(b + 134, T_UDF);
    for (int z = 0; z < 2; z++) for (uint64_t budget = 60; budget < 70; budget++) {
        reset_cpu(b, 1);
        ctx.R[5] = z ? 7 : 8;
        ARM32_CONTEXT init = ctx, ref; arm32_event rev;
        arm32_event ev = arm32_run(&cpu, budget);
        ref_run(b, 1, &init, &ref, &rev, budget);
        int ok = ev == rev && same_ctx(&ctx, &ref);
        /* and on from there to the end */
        ARM32_CONTEXT mid = ctx, ref2; arm32_event rev2;
        arm32_event ev2 = arm32_run(&cpu, 1000);
        ref_run(b, 1, &mid, &ref2, &rev2, 1000);
        ok &= ev2 == rev2 && same_ctx(&ctx, &ref2);
        snprintf(msg, sizeof msg, "IT block split by a full block / budget %llu (Z=%d)", (unsigned long long)budget, z);
        check(ok, msg);
        if (!ok) show_diff(&ctx, &ref2);
    }
}

static void test_interwork(void)
{
    /* Thumb loop calling an A32 function through BLX r and returning with BX lr, 100 times */
    uint32_t t = 0x30000, arm = 0x31000;
    put16(t, t_movs(4, 100));
    put32t(t + 2, t_movw(5, (uint16_t)arm));
    put32t(t + 6, 0xf2c00000u | (5u << 8) | ((arm >> 16) & 0xff));   /* movt r5, #(arm >> 16) (imm < 256) */
    put16(t + 10, t_blx(5));
    put16(t + 12, t_subs8(4, 1));
    put16(t + 14, t_bne((int32_t)(t + 10) - (int32_t)(t + 14 + 4)));
    put16(t + 16, T_UDF);
    put32a(arm, 0xe2800003u);                       /* add r0, r0, #3 */
    put32a(arm + 4, 0xe12fff1eu);                   /* bx lr */
    reset_cpu(t, 1);
    arm32_event ev = arm32_run(&cpu, 100000);
    check(ran_to_end(ev) && ctx.R[0] == 300 && (ctx.Cpsr & 0x20), "T32 <-> A32 interworking loop");
}

/* faults: a PROT_NONE page in the guest space */
static sigjmp_buf jb;
static void onsegv(int s) { (void)s; siglongjmp(jb, 1); }

static int run_catch(arm32_cpu *c, uint64_t max, arm32_event *ev)
{
    if (sigsetjmp(jb, 1)) { arm32_fp_leave(c); return 1; }
    *ev = arm32_run(c, max);
    return 0;
}

static void fault_case(const char *name, uint32_t pc, void (*setup)(ARM32_CONTEXT *))
{
    char msg[160];
    for (int rep = 0; rep < 3; rep++) {
        reset_cpu(pc, 1);
        setup(&ctx);
        ARM32_CONTEXT init = ctx;
        arm32_event ev, rev;
        int fa = run_catch(&cpu, 100000, &ev);
        static ARM32_CONTEXT c2;
        arm32_cpu p;
        c2 = init;
        memset(&p, 0, sizeof p);
        p.ctx = &c2;
        int fb = run_catch(&p, 100000, &rev);
        snprintf(msg, sizeof msg, "fault mid-block: %s (run %d): pc %08x / %08x", name, rep, ctx.R[15], c2.R[15]);
        int ok = fa && fb && same_ctx(&ctx, &c2);
        check(ok, msg);
        if (!ok) show_diff(&ctx, &c2);
    }
}

#define BAD 0x70000u
static void setup_ld(ARM32_CONTEXT *c) { c->R[3] = BAD; }
static void setup_pop(ARM32_CONTEXT *c) { c->R[13] = BAD - 8; c->R[5] = 0x55; }    /* POP {r4-r7}: the 3rd word faults */
static void setup_push(ARM32_CONTEXT *c) { c->R[13] = BAD + 24; }                  /* PUSH {r0-r7}: faults after 2 */
static void setup_bx(ARM32_CONTEXT *c) { c->R[3] = BAD | 1; }
static void setup_ld2(ARM32_CONTEXT *c) { c->R[3] = BAD; c->R[4] = 0x60000; }


/* VFP / Advanced SIMD and LDM / STM accesses that fault part-way or at once: registers, the words stored before the
 * fault and the base register as the plain interpreter leaves them */
static uint32_t g_r3, g_sp;
static void setup_simd(ARM32_CONTEXT *c)
{
    c->R[3] = g_r3; c->R[2] = 40;
    if (g_sp) c->R[13] = g_sp;
    for (int i = 0; i < 8; i++) c->R[i == 3 ? 12 : i] = 0x11111111u * (i + 1);
    for (int i = 0; i < 32; i++) c->D[i] = 0x0101010101010101ull * (i + 1) ^ 0x8000000000000000ull;
}
static void fault_case_mem(const char *name, uint32_t insn, uint32_t r3, uint32_t sp)
{
    char msg[160];
    uint32_t pc = 0x86000;
    put16(pc, t_movs(0, 1)); put32t(pc + 2, insn); put16(pc + 6, t_movs(4, 4)); put16(pc + 8, T_UDF);
    arm32_invalidate(pc, 10);
    g_r3 = r3; g_sp = sp;
    for (int rep = 0; rep < 3; rep++) {
        static uint8_t mem_a[0x100], mem_b[0x100];
        reset_cpu(pc, 1);
        setup_simd(&ctx);
        ARM32_CONTEXT init = ctx;
        arm32_event ev, rev;
        memset(M + BAD - 0x100, 0x5a, 0x100);
        int fa = run_catch(&cpu, 100000, &ev);
        memcpy(mem_a, M + BAD - 0x100, 0x100);
        static ARM32_CONTEXT c2;
        arm32_cpu p;
        c2 = init;
        memset(&p, 0, sizeof p);
        p.ctx = &c2;
        memset(M + BAD - 0x100, 0x5a, 0x100);
        int fb = run_catch(&p, 100000, &rev);
        memcpy(mem_b, M + BAD - 0x100, 0x100);
        int ok = fa && fb && same_ctx(&ctx, &c2) && !memcmp(mem_a, mem_b, sizeof mem_a);
        snprintf(msg, sizeof msg, "fault mid-instruction: %s (run %d): pc %08x / %08x%s", name, rep, ctx.R[15], c2.R[15],
                 memcmp(mem_a, mem_b, sizeof mem_a) ? ", memory differs" : "");
        check(ok, msg);
        if (!ok) show_diff(&ctx, &c2);
    }
}

static void test_faults(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = onsegv;
    sigaction(SIGSEGV, &sa, 0);
    mprotect(M + BAD, 0x1000, PROT_NONE);

    uint32_t a = 0x80000;                          /* straight line: the 3rd instruction faults */
    put16(a, t_movs(0, 1)); put16(a + 2, t_movs(1, 2)); put16(a + 4, t_ldr(2, 3, 0)); put16(a + 6, t_movs(4, 4));
    put16(a + 8, T_UDF);
    fault_case("ldr", a, setup_ld);

    uint32_t b = 0x81000;                          /* inside an IT block */
    put16(b, t_movs(0, 1)); put16(b + 2, t_cmp8(0, 1)); put16(b + 4, t_it(0, 0x4));   /* ITT EQ */
    put16(b + 6, t_movs(1, 7)); put16(b + 8, t_ldr(2, 3, 1)); put16(b + 10, t_movs(4, 4)); put16(b + 12, T_UDF);
    fault_case("ldr in an IT block", b, setup_ld);

    uint32_t c = 0x82000;                          /* in the 5th iteration of a loop (blocks linked by then) */
    put16(c, t_movs(4, 5));
    put16(c + 2, t_adds8(0, 1));
    put16(c + 4, t_cmp8(4, 1));
    put16(c + 6, t_it(0, 0x8));                    /* IT EQ */
    put16(c + 8, t_ldr(2, 3, 0));                  /* only when r4 == 1 */
    put16(c + 10, t_subs8(4, 1));
    put16(c + 12, t_bne((int32_t)(c + 2) - (int32_t)(c + 12 + 4)));
    put16(c + 14, T_UDF);
    fault_case("loop, 5th iteration", c, setup_ld);

    uint32_t d = 0x83000;
    put16(d, t_movs(0, 1)); put16(d + 2, 0xbcf0 /* pop {r4-r7} */); put16(d + 4, T_UDF);
    fault_case("pop (no register changed)", d, setup_pop);
    uint32_t e = 0x84000;
    put16(e, t_movs(0, 1)); put16(e + 2, 0xb4ff /* push {r0-r7} */); put16(e + 4, T_UDF);
    fault_case("push (partly stored)", e, setup_push);

    uint32_t f = 0x85000;                          /* a branch into the bad page: the fetch faults, PC = target */
    put16(f, t_movs(0, 1)); put16(f + 2, t_bx(3)); put16(f + 4, T_UDF);
    fault_case("fetch after bx", f, setup_bx);

    uint32_t g = 0x87000;                          /* a load that works, then one that faults (PC = the second) */
    put16(g, t_ldr(1, 4, 0)); put16(g + 2, t_movs(0, 1)); put16(g + 4, t_ldr(2, 3, 0)); put16(g + 6, t_movs(4, 4));
    put16(g + 8, T_UDF);
    fault_case("the second load of a block", g, setup_ld2);

    fault_case_mem("vldmia {d0-d3}, third double faults", 0xec930b08u, BAD - 16, 0);
    fault_case_mem("vstmdb! {d0-d3}, two stored", 0xed230b08u, BAD + 16, 0);
    fault_case_mem("vldmia! {s3-s9}, at once", 0xecf31a07u, BAD, 0);
    fault_case_mem("vstmia! {s3-s9}, five stored", 0xece31a07u, BAD - 20, 0);
    fault_case_mem("vld1.8 {d0-d3}!, across", 0xf923020du, BAD - 8, 0);
    fault_case_mem("vst1.8 {d0-d3}!, 8 bytes stored", 0xf903020du, BAD - 8, 0);
    fault_case_mem("vst1.8 {d0-d3}!, unaligned, 13 bytes stored", 0xf903020du, BAD - 13, 0);
    fault_case_mem("vst1.32 {d4, d5}, r2: at once", 0xf9034a82u, BAD, 0);
    fault_case_mem("vstr d0, high word faults", 0xed030b01u, BAD, 0);
    fault_case_mem("vldr d1, high word faults", 0xed131b01u, BAD, 0);
    fault_case_mem("stmia.w r3!, 3 stored", 0xe8a300f7u, BAD - 12, 0);
    fault_case_mem("ldmia.w r3 {r4-r9}, last faults", 0xe89303f0u, BAD - 20, 0);
    fault_case_mem("vpush {d8-d11}, two stored", 0xed2d8b08u, 0, BAD + 16);

    mprotect(M + BAD, 0x1000, PROT_READ | PROT_WRITE);
    signal(SIGSEGV, SIG_DFL);
}

static volatile uint64_t stop_flag;
static void *stopper(void *arg) { (void)arg; usleep(20000); stop_flag = 1; return 0; }

static void test_interrupt(void)
{
    char msg[128];
    /* an endless loop: r0++ (two blocks linked to each other); another thread asks it to stop */
    uint32_t a = 0x90000;
    put16(a, t_adds8(0, 1)); put16(a + 2, t_cmp8(0, 0)); put16(a + 4, t_bne(-8));
    put16(a + 6, t_adds8(1, 1)); put16(a + 8, t_bne(-12));
    reset_cpu(a, 1);
    stop_flag = 0;
    cpu.interrupt = &stop_flag;
    pthread_t th;
    pthread_create(&th, 0, stopper, 0);
    arm32_event ev = arm32_run(&cpu, 0);
    pthread_join(th, 0);
    snprintf(msg, sizeof msg, "stop request: event %d at %08x after %llu insns", ev, ctx.R[15], (unsigned long long)cpu.insn_count);
    check(ev == ARM32_EV_INTERRUPT && (ctx.R[15] == a || ctx.R[15] == a + 6) && cpu.insn_count > 1000, msg);
    /* resumable: the plain interpreter from here gives the same as the blocks */
    stop_flag = 0;
    ARM32_CONTEXT mid = ctx, ref; arm32_event rev;
    ev = arm32_run(&cpu, 1001);
    ref_run(a, 1, &mid, &ref, &rev, 1001);
    check(ev == rev && same_ctx(&ctx, &ref), "stop request: resumes exactly");
    stop_flag = 1;
    ev = arm32_run(&cpu, 0);
    check(ev == ARM32_EV_INTERRUPT && same_ctx(&ctx, &ref), "stop request pending on entry: nothing runs");
    cpu.interrupt = 0;
}

static void test_overflow(void)
{
    char msg[160];
    /* 768 KB of ADDS r0, #1 (each 64-instruction block is ~2 KB of records): more than the cache cap */
    uint32_t a = 0x01000000u, n = 384 * 1024;
    for (uint32_t i = 0; i < n; i++) put16(a + 2 * i, t_adds8(0, 1));
    put16(a + 2 * n, t_movs(0, 0));
    put16(a + 2 * n + 2, T_UDF);
    arm32_invalidate(a, 2 * n + 4);
    uint64_t b0, r0, b1, r1; uint32_t bytes;
    arm32_cache_stats(cpu.cache, &b0, &r0, &bytes);
    for (int rep = 0; rep < 2; rep++) {
        reset_cpu(a, 1);
        arm32_event ev = arm32_run(&cpu, 0);
        snprintf(msg, sizeof msg, "cache overflow: run %d", rep);
        check(ran_to_end(ev) && cpu.insn_count == n + 1, msg);
    }
    arm32_cache_stats(cpu.cache, &b1, &r1, &bytes);
    snprintf(msg, sizeof msg, "cache overflow: %llu blocks, %llu resets, %u bytes", (unsigned long long)(b1 - b0),
             (unsigned long long)(r1 - r0), bytes);
    check(r1 > r0 && bytes <= (4u << 20) + 0x20000, msg);
    memset(M + a, 0, 2 * n + 4);
}

/* threads that start, run their own cache (and translator buffers) and end, several at once and in rounds */
static uint32_t thr_code;
static void *thr_main(void *arg)
{
    unsigned id = (unsigned)(uintptr_t)arg;
    uintptr_t bad = 0;
    for (unsigned round = 0; round < 8; round++) {
        ARM32_CONTEXT tc;
        arm32_cpu tcpu;
        memset(&tc, 0, sizeof tc); memset(&tcpu, 0, sizeof tcpu);
        uint32_t n = 20000 + id * 7 + round;
        tc.R[0] = n; tc.R[13] = STACK_TOP - id * 0x1000; tc.R[14] = RET | 1; tc.R[15] = thr_code | 1; tc.Cpsr = 0x30;
        tcpu.ctx = &tc;
        tcpu.cache = arm32_cache_new();
        arm32_event ev = arm32_run(&tcpu, 0);
        if (!(ev == ARM32_EV_UDF && tcpu.event_imm == 240 && tc.R[1] == (uint32_t)((uint64_t)n * (n + 1) / 2) && tc.R[0] == 0))
            bad++;
        arm32_cache_free(tcpu.cache);
    }
    return (void *)bad;
}
static void test_threads(void)
{
    /* r1 += r0; r0 -= 1; until r0 == 0 */
    uint32_t a = thr_code = 0x98000;
    put16(a, (uint16_t)(0x1800 | (0 << 6) | (1 << 3) | 1)); put16(a + 2, t_subs8(0, 1)); put16(a + 4, t_bne(-8));
    put16(a + 6, T_UDF);
    arm32_invalidate(a, 8);
    pthread_t th[6];
    uintptr_t bad = 0;
    for (unsigned i = 0; i < 6; i++) pthread_create(&th[i], 0, thr_main, (void *)(uintptr_t)i);
    for (unsigned i = 0; i < 6; i++) { void *r; pthread_join(th[i], &r); bad += (uintptr_t)r; }
    char msg[96];
    snprintf(msg, sizeof msg, "threads: 6 x 8 rounds with their own caches, %lu wrong", (unsigned long)bad);
    check(!bad, msg);
}

int block_tests(const char *guestbin)
{
    if (!arm32_blocks_init()) { printf("block cache: not built in\n"); return 0; }
    if (guestbin) lockstep(guestbin);
    M = new_space();
    arm32_membase = M;
    uint16_t udf = 0xdef0; memcpy(M + RET, &udf, 2);
    cache = arm32_cache_new();
    memset(&cpu, 0, sizeof cpu);
    cpu.cache = cache;
    test_smc();
    test_pages();
    test_it();
    test_interwork();
    test_faults();
    test_interrupt();
    test_threads();
    test_overflow();
    arm32_cache_free(cache);
    cpu.cache = 0;
    struct arm32_blocks_stats st;
    arm32_blocks_stats(&st);
    if (arm32_jit_hot)
        printf("  translator: %llu blocks, %llu code bytes, %llu refused, %llu resets, calls gen16 %llu gen32 %llu gena32 %llu genit %llu"
               " vfp-neon %llu ldm-stm %llu other %llu tail %llu\n",
               (unsigned long long)st.jit_blocks, (unsigned long long)st.jit_bytes, (unsigned long long)st.jit_refused,
               (unsigned long long)st.jit_resets, (unsigned long long)st.jit_calls[0], (unsigned long long)st.jit_calls[1],
               (unsigned long long)st.jit_calls[2], (unsigned long long)st.jit_calls[3], (unsigned long long)st.jit_calls[4],
               (unsigned long long)st.jit_calls[5], (unsigned long long)st.jit_calls[6], (unsigned long long)st.jit_calls[7]);
    printf("block cache tests: %d passed, %d failed\n", passes, fails);
    munmap(M, 1ull << 32);
    arm32_membase = 0;
    return fails;
}

/* Host-side test harness for the arm32cpu interpreter (Linux/x86-64 or any 64-bit host).
 *   arm32test                 run the encoded instruction cases (cases_gen.h)
 *   arm32test ntdll <path>    run real functions of the Windows ARM32 ntdll.dll on the interpreter
 * SPDX-License-Identifier: BSD-2-Clause-Patent */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "../core/arm32cpu.h"

struct kvp { const char *k; unsigned long long v; };
struct tcase { const char *name, *asm_text; struct kvp init[24]; struct kvp expect[24]; int len; const char *code; int a32; };
#include "cases_gen.h"

#define CODE_BASE 0x10000u
#define STACK_TOP 0x80000u
#define TERM_IMM  240

int ntdll_tests(const char *path);   /* test_ntdll.c */
int block_tests(const char *guestbin);   /* test_blocks.c */
extern struct arm32_cache *test_cache;   /* the cache test_ntdll.c and the cases run with (NULL: plain) */
struct arm32_cache *test_cache;

static void *host_alloc(size_t n) {
    void *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}
static void host_free(void *p, size_t n) { munmap(p, n); }

static int regno(const char *k) {
    if (!strcmp(k, "sp")) return 13;
    if (!strcmp(k, "lr")) return 14;
    if (!strcmp(k, "pc")) return 15;
    if (k[0] == 'r') return atoi(k + 1);
    return -1;
}

void map_guest(void) {
    void *p = mmap(NULL, 1ull << 32, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) { perror("mmap 4G"); exit(2); }
    arm32_membase = p;
}

static int apply(arm32_cpu *cpu, const struct kvp *kv, int check, const char *name) {
    int bad = 0;
    ARM32_CONTEXT *c = cpu->ctx;
    for (; kv->k; kv++) {
        const char *k = kv->k;
        unsigned long long v = kv->v, have;
        int r = regno(k);
        if (r >= 0) { if (!check) c->R[r] = (uint32_t)v; have = c->R[r]; }
        else if (!strcmp(k, "nzcv")) { if (!check) c->Cpsr = (c->Cpsr & 0x0fffffff) | ((uint32_t)v << 28); have = c->Cpsr >> 28; }
        else if (!strcmp(k, "q")) { if (!check) c->Cpsr = (c->Cpsr & ~(1u << 27)) | ((uint32_t)v << 27); have = (c->Cpsr >> 27) & 1; }
        else if (!strcmp(k, "ge")) { if (!check) c->Cpsr = (c->Cpsr & ~(0xfu << 16)) | ((uint32_t)v << 16); have = (c->Cpsr >> 16) & 15; }
        else if (!strcmp(k, "fnzcv")) { if (!check) c->Fpscr = (c->Fpscr & 0x0fffffff) | ((uint32_t)v << 28); have = c->Fpscr >> 28; }
        else if (k[0] == 's' && k[1] >= '0' && k[1] <= '9') { uint32_t *s = (uint32_t *)c->D + atoi(k + 1); if (!check) *s = (uint32_t)v; have = *s; }
        else if (k[0] == 'd' && k[1] >= '0' && k[1] <= '9') { int i = atoi(k + 1); if (!check) c->D[i] = v; have = c->D[i]; }
        else if (!strncmp(k, "m32@", 4)) { uint32_t a = (uint32_t)strtoul(k + 4, 0, 0); if (!check) memcpy(arm32_membase + a, &v, 4); have = 0; memcpy(&have, arm32_membase + a, 4); }
        else if (!strncmp(k, "m8@", 3)) { uint32_t a = (uint32_t)strtoul(k + 3, 0, 0); if (!check) arm32_membase[a] = (uint8_t)v; have = arm32_membase[a]; }
        else if (!strcmp(k, "ev")) { continue; }
        else { fprintf(stderr, "%s: unknown key %s\n", name, k); bad++; continue; }
        if (check && have != v) {
            printf("  FAIL %s: %s = 0x%llx, expected 0x%llx\n", name, k, have, v);
            bad++;
        }
    }
    return bad;
}

static int run_cases(void) {
    int fails = 0, n = (int)(sizeof cases / sizeof cases[0]);
    for (int i = 0; i < n; i++) {
        const struct tcase *t = &cases[i];
        static ARM32_CONTEXT ctx;
        arm32_cpu cpu;
        memset(&ctx, 0, sizeof ctx);
        memset(&cpu, 0, sizeof cpu);
        cpu.ctx = &ctx;
        cpu.cache = test_cache;
        memset(arm32_membase + CODE_BASE, 0, 0x1000);
        memcpy(arm32_membase + CODE_BASE, t->code, t->len);
        arm32_invalidate(CODE_BASE, 0x1000);
        ctx.R[13] = STACK_TOP;
        ctx.R[15] = t->a32 ? CODE_BASE : CODE_BASE | 1;
        ctx.Cpsr = t->a32 ? 0x10 : 0x10 | CPSR_T;
        cpu.tpidrurw = 0x7ffde000;
        apply(&cpu, t->init, 0, t->name);
        arm32_event ev = arm32_run(&cpu, 100000);
        long want_ev = -1;
        for (const struct kvp *kv = t->expect; kv->k; kv++) if (!strcmp(kv->k, "ev")) want_ev = (long)kv->v;
        int bad = 0;
        if (want_ev >= 0) {
            if ((long)ev != want_ev) { printf("  FAIL %s: event %d, expected %ld\n", t->name, ev, want_ev); bad++; }
        } else if ((ev != ARM32_EV_UDF && ev != ARM32_EV_UNDEFINED) || cpu.event_imm != TERM_IMM) {   /* A32 UDF: UNDEFINED */
            printf("  FAIL %s: stopped with event %d imm %u insn 0x%08x at pc 0x%x\n", t->name, ev, cpu.event_imm,
                   cpu.event_insn, ctx.R[15]);
            bad++;
        }
        bad += apply(&cpu, t->expect, 1, t->name);
        if (bad) { printf("  (asm: %s)\n", t->asm_text); fails++; }
    }
    printf("%d/%d instruction cases passed (%s)\n", n - fails, n, test_cache ? "block cache" : "plain interpreter");
    return fails;
}

/*   arm32test [blocks GUEST.bin] [ntdll NTDLL32]: the cases on the plain interpreter, then (when built with the block
 *   cache) the cases, the ntdll functions and the block tests on the cache */
int main(int argc, char **argv) {
    const char *guest = 0, *ntdll = 0;
    for (int i = 1; i + 1 < argc; i += 2) {
        if (!strcmp(argv[i], "blocks")) guest = argv[i + 1];
        else if (!strcmp(argv[i], "ntdll")) ntdll = argv[i + 1];
    }
    int bad = 0;
    map_guest();
    arm32_host_alloc = host_alloc;
    arm32_host_free = host_free;
    bad |= run_cases();
    if (ntdll) bad |= ntdll_tests(ntdll);
    if (arm32_blocks_init()) {
        munmap(arm32_membase, 1ull << 32);      /* the same start as the plain run had */
        map_guest();
        test_cache = arm32_cache_new();
        bad |= run_cases();
        if (ntdll) bad |= ntdll_tests(ntdll);
        arm32_cache_free(test_cache);
        test_cache = 0;
        bad |= block_tests(guest);
    }
    return bad ? 1 : 0;
}

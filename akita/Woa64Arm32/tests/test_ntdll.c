/* Run real code from the Windows 10 Mobile 14901 ARM32 ntdll.dll on the interpreter.
 * The image is mapped at its preferred base inside the 4 GB guest window (no relocation needed),
 * exports are called with the AAPCS (r0-r3 + stack) and compared with host results.
 * SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "../core/arm32cpu.h"

#define RET_MAGIC  0x00001000u     /* holds 'udf #240' */
#define HEAP       0x01000000u
#define STACK_TOP  0x00800000u
#define TEB32      0x7ffd0000u

extern struct arm32_cache *test_cache;
static uint32_t img_base, exp_rva, exp_size;
static ARM32_CONTEXT g_ctx;
static arm32_cpu g_cpu;
static int fails, passes;

static uint8_t *G(uint32_t a) { return arm32_membase + a; }
static uint16_t U16(uint32_t a) { uint16_t v; memcpy(&v, G(a), 2); return v; }
static uint32_t U32(uint32_t a) { uint32_t v; memcpy(&v, G(a), 4); return v; }

static int load_pe(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); return -1; }
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *d = malloc(sz);
    if (fread(d, 1, sz, f) != (size_t)sz) { fclose(f); return -1; }
    fclose(f);
    uint32_t pe; memcpy(&pe, d + 0x3c, 4);
    uint16_t mach, nsec, optsz; memcpy(&mach, d + pe + 4, 2); memcpy(&nsec, d + pe + 6, 2); memcpy(&optsz, d + pe + 20, 2);
    if (mach != 0x1c4) { fprintf(stderr, "not an ARMNT image (machine 0x%x)\n", mach); return -1; }
    uint8_t *opt = d + pe + 24;
    uint32_t hdrsz;
    memcpy(&img_base, opt + 28, 4); memcpy(&hdrsz, opt + 60, 4);
    memcpy(&exp_rva, opt + 96, 4); memcpy(&exp_size, opt + 100, 4);
    memcpy(G(img_base), d, hdrsz);
    for (int i = 0; i < nsec; i++) {
        uint8_t *s = opt + optsz + 40 * i;
        uint32_t vs, va, rs, ra;
        memcpy(&vs, s + 8, 4); memcpy(&va, s + 12, 4); memcpy(&rs, s + 16, 4); memcpy(&ra, s + 20, 4);
        memcpy(G(img_base + va), d + ra, rs < vs || !vs ? rs : vs);
    }
    free(d);
    printf("loaded %s at 0x%08x\n", path, img_base);
    return 0;
}

static uint32_t export_addr(const char *name) {
    uint32_t e = img_base + exp_rva;
    uint32_t nnames = U32(e + 24), funcs = img_base + U32(e + 28), names = img_base + U32(e + 32), ords = img_base + U32(e + 36);
    for (uint32_t i = 0; i < nnames; i++) {
        if (!strcmp((char *)G(img_base + U32(names + 4 * i)), name)) {
            uint32_t rva = U32(funcs + 4 * U16(ords + 2 * i));
            return img_base + rva;
        }
    }
    fprintf(stderr, "export %s not found\n", name);
    exit(2);
}

static const char *sym_for(uint32_t pc) {
    /* nearest preceding export, for diagnostics */
    static char buf[128];
    uint32_t e = img_base + exp_rva, best = 0;
    const char *bn = "?";
    uint32_t nnames = U32(e + 24), funcs = img_base + U32(e + 28), names = img_base + U32(e + 32), ords = img_base + U32(e + 36);
    for (uint32_t i = 0; i < nnames; i++) {
        uint32_t a = (img_base + U32(funcs + 4 * U16(ords + 2 * i))) & ~1u;
        if (a <= pc && a > best) { best = a; bn = (char *)G(img_base + U32(names + 4 * i)); }
    }
    snprintf(buf, sizeof buf, "%s+0x%x", bn, pc - best);
    return buf;
}

/* call a guest function; returns event, result in r0/r1 */
static arm32_event call(uint32_t fn, const uint32_t *args, int nargs, uint64_t *ret) {
    memset(&g_ctx, 0, sizeof g_ctx);
    g_ctx.Cpsr = 0x10 | CPSR_T;
    uint32_t sp = STACK_TOP;
    int nstack = nargs > 4 ? nargs - 4 : 0;
    sp -= 4 * nstack; sp &= ~7u;
    for (int i = 0; i < nstack; i++) memcpy(G(sp + 4 * i), &args[4 + i], 4);
    for (int i = 0; i < nargs && i < 4; i++) g_ctx.R[i] = args[i];
    g_ctx.R[13] = sp;
    g_ctx.R[14] = RET_MAGIC | 1;
    g_ctx.R[15] = fn;
    arm32_event ev = arm32_run(&g_cpu, 50000000);
    if (ret) *ret = g_ctx.R[0] | ((uint64_t)g_ctx.R[1] << 32);
    return ev;
}

static int returned(arm32_event ev, const char *what) {
    if (ev == ARM32_EV_UDF && g_cpu.event_imm == 240) return 1;
    printf("  FAIL %s: event %d imm 0x%x insn 0x%08x at 0x%08x (%s)\n", what, ev, g_cpu.event_imm,
           g_cpu.event_insn, g_ctx.R[15], sym_for(g_ctx.R[15]));
    fails++;
    return 0;
}

static void check(int ok, const char *what) {
    if (ok) passes++; else { printf("  FAIL %s\n", what); fails++; }
}

static uint32_t heap_ptr;
static uint32_t gstr(const char *s) { uint32_t a = heap_ptr; strcpy((char *)G(a), s); heap_ptr += (strlen(s) + 16) & ~7u; return a; }
static uint32_t galloc(uint32_t n) { uint32_t a = heap_ptr; memset(G(a), 0, n); heap_ptr += (n + 15) & ~7u; return a; }

static uint32_t crc32_host(uint32_t crc, const uint8_t *p, size_t n) {
    crc = ~crc;
    while (n--) { crc ^= *p++; for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xedb88320u & -(crc & 1)); }
    return ~crc;
}

int ntdll_tests(const char *path)
{
    if (load_pe(path)) return 1;
    memset(&g_cpu, 0, sizeof g_cpu);
    g_cpu.ctx = &g_ctx;
    g_cpu.cache = test_cache;
    fails = passes = 0;
    g_cpu.tpidrurw = TEB32;
    uint16_t udf = 0xdef0; memcpy(G(RET_MAGIC), &udf, 2);
    heap_ptr = HEAP;
    uint64_t r;
    arm32_event ev;
    char msg[256];

    /* strlen over various alignments */
    for (int off = 0; off < 8; off++) {
        for (int len = 0; len < 70; len += 7) {
            uint32_t a = galloc(128) + off;
            memset(G(a), 'x', len); G(a)[len] = 0;
            uint32_t args[] = { a };
            ev = call(export_addr("strlen"), args, 1, &r);
            snprintf(msg, sizeof msg, "strlen(off %d, len %d) = %u", off, len, (uint32_t)r);
            if (returned(ev, msg)) check((uint32_t)r == (uint32_t)len, msg);
        }
    }
    /* memcpy / memmove / memset / memcmp */
    for (int so = 0; so < 4; so++) for (int dof = 0; dof < 4; dof++) for (int n = 0; n < 300; n += 37) {
        uint32_t src = galloc(512) + so, dst = galloc(512) + dof;
        for (int i = 0; i < n; i++) G(src)[i] = (uint8_t)(i * 7 + so);
        uint32_t args[] = { dst, src, (uint32_t)n };
        ev = call(export_addr("memcpy"), args, 3, &r);
        snprintf(msg, sizeof msg, "memcpy(n %d, so %d, do %d)", n, so, dof);
        if (returned(ev, msg)) check(!memcmp(G(dst), G(src), n) && (uint32_t)r == dst, msg);
    }
    {
        uint32_t buf = galloc(256);
        for (int i = 0; i < 256; i++) G(buf)[i] = (uint8_t)i;
        uint32_t args[] = { buf + 3, buf, 200 };
        uint8_t expect[256]; memcpy(expect, G(buf), 256); memmove(expect + 3, expect, 200);
        ev = call(export_addr("memmove"), args, 3, &r);
        if (returned(ev, "memmove overlap")) check(!memcmp(G(buf), expect, 256), "memmove overlap");
    }
    for (int n = 0; n < 200; n += 13) {
        uint32_t buf = galloc(256) + (n & 3);
        uint32_t args[] = { buf, 0xa5, (uint32_t)n };
        ev = call(export_addr("memset"), args, 3, &r);
        snprintf(msg, sizeof msg, "memset(n %d)", n);
        int ok = 1; for (int i = 0; i < n; i++) ok &= G(buf)[i] == 0xa5;
        ok &= G(buf)[n] == 0;
        if (returned(ev, msg)) check(ok, msg);
    }
    {
        uint32_t a = gstr("hello world, this is a longer string"), b = gstr("hello world, this is a longer strinG");
        uint32_t args[] = { a, b, 36 };
        ev = call(export_addr("memcmp"), args, 3, &r);
        if (returned(ev, "memcmp")) check((int32_t)r > 0, "memcmp sign");
        uint32_t a2[] = { a, b };
        ev = call(export_addr("strcmp"), a2, 2, &r);
        if (returned(ev, "strcmp")) check((int32_t)r > 0, "strcmp sign");
        ev = call(export_addr("_stricmp"), a2, 2, &r);
        if (returned(ev, "_stricmp")) check((int32_t)r == 0, "_stricmp equal");
    }
    /* CRC32 */
    {
        uint32_t buf = galloc(1000);
        for (int i = 0; i < 1000; i++) G(buf)[i] = (uint8_t)(i * 31 + 7);
        uint32_t args[] = { 0, buf, 1000 };
        ev = call(export_addr("RtlComputeCrc32"), args, 3, &r);
        uint32_t want = crc32_host(0, G(buf), 1000);
        snprintf(msg, sizeof msg, "RtlComputeCrc32 = 0x%08x want 0x%08x", (uint32_t)r, want);
        if (returned(ev, msg)) check((uint32_t)r == want, msg);
    }
    /* number formatting: exercises 64-bit division helpers */
    {
        uint32_t out = galloc(64);
        uint64_t v = 18446744073709551557ull;
        uint32_t args[] = { (uint32_t)v, (uint32_t)(v >> 32), out, 10 };
        ev = call(export_addr("_ui64toa"), args, 4, &r);
        snprintf(msg, sizeof msg, "_ui64toa -> '%s'", (char *)G(out));
        if (returned(ev, msg)) check(!strcmp((char *)G(out), "18446744073709551557"), msg);
        uint32_t args2[] = { (uint32_t)-123456789, out, 16 };
        ev = call(export_addr("_itoa"), args2, 3, &r);
        snprintf(msg, sizeof msg, "_itoa hex -> '%s'", (char *)G(out));
        if (returned(ev, msg)) check(!strcmp((char *)G(out), "f8a432eb"), msg);
    }
    {
        uint32_t s = gstr("   -12345xyz"), endp = galloc(8);
        uint32_t args[] = { s, endp, 10 };
        ev = call(export_addr("strtol"), args, 3, &r);
        snprintf(msg, sizeof msg, "strtol = %d", (int32_t)r);
        if (returned(ev, msg)) check((int32_t)r == -12345 && U32(endp) == s + 9, msg);
    }
    /* _snprintf with mixed arguments (varargs: r0-r3 then stack) */
    {
        uint32_t out = galloc(128), fmt = gstr("%d|%5x|%s|%c|%08lu|%I64d"), str = gstr("abc");
        int64_t big = -9876543210LL;
        /* args: buf, count, fmt, 42, 0xbeef, str, 'Z', 7, (pad for 8-byte align), big lo, big hi */
        uint32_t args[] = { out, 128, fmt, 42, 0xbeef, str, 'Z', 7, (uint32_t)big, (uint32_t)((uint64_t)big >> 32) };
        ev = call(export_addr("_snprintf"), args, 10, &r);
        const char *want = "42| beef|abc|Z|00000007|-9876543210";
        snprintf(msg, sizeof msg, "_snprintf -> '%s'", (char *)G(out));
        if (returned(ev, msg)) check(!strcmp((char *)G(out), want), msg);
    }
    /* wide strings */
    {
        uint32_t us = galloc(8), w = galloc(64);
        const char *src = "Wide";
        for (int i = 0; i < 5; i++) { uint16_t c = (uint8_t)src[i]; memcpy(G(w + 2 * i), &c, 2); }
        uint32_t args[] = { us, w };
        ev = call(export_addr("RtlInitUnicodeString"), args, 2, &r);
        if (returned(ev, "RtlInitUnicodeString"))
            check(U16(us) == 8 && U16(us + 2) == 10 && U32(us + 4) == w, "RtlInitUnicodeString fields");
        uint32_t a2[] = { w };
        ev = call(export_addr("wcslen"), a2, 1, &r);
        if (returned(ev, "wcslen")) check((uint32_t)r == 4, "wcslen");
    }
    /* a system call stub: must stop at UDF #0xF8 with r12 = service number and the args pushed */
    {
        uint32_t args[] = { 0x1234 };
        ev = call(export_addr("NtClose"), args, 1, &r);
        int ok = ev == ARM32_EV_UDF && g_cpu.event_imm == 0xf8 && g_ctx.R[12] == 0x0f &&
                 U32(g_ctx.R[13]) == 0x1234;
        snprintf(msg, sizeof msg, "NtClose -> syscall event (ev %d imm 0x%x r12 0x%x)", ev, g_cpu.event_imm, g_ctx.R[12]);
        check(ok, msg);
    }
    /* informational: run the 32-bit loader entry with a minimal TEB/PEB and report how far it gets.
       Every system call is answered with STATUS_SUCCESS (r0 = 0) except a few that must fail. */
    {
        uint32_t teb = TEB32, peb = 0x7ffdf000u, ctxp = galloc(0x1a0);
        memset(G(teb), 0, 0x1000); memset(G(peb), 0, 0x1000);
        uint32_t w;
        w = STACK_TOP;            memcpy(G(teb + 4), &w, 4);      /* StackBase */
        w = STACK_TOP - 0x40000;  memcpy(G(teb + 8), &w, 4);      /* StackLimit */
        memcpy(G(teb + 0x18), &teb, 4);                           /* Self */
        memcpy(G(teb + 0x30), &peb, 4);                           /* PEB */
        w = 0x00400000;           memcpy(G(peb + 8), &w, 4);      /* ImageBaseAddress (fake) */
        uint32_t args[] = { ctxp, img_base };
        uint32_t fn = export_addr("LdrInitializeThunk");
        memset(&g_ctx, 0, sizeof g_ctx);
        g_ctx.Cpsr = 0x10 | CPSR_T;
        g_ctx.R[0] = args[0]; g_ctx.R[1] = args[1];
        g_ctx.R[13] = STACK_TOP - 0x100; g_ctx.R[14] = RET_MAGIC | 1; g_ctx.R[15] = fn;
        int nsys = 0;
        uint64_t start = g_cpu.insn_count;
        for (;;) {
            ev = arm32_run(&g_cpu, 20000000);
            if (ev == ARM32_EV_UDF && g_cpu.event_imm == 0xf8) {
                if (nsys < 12)
                    printf("  LdrInitializeThunk: syscall #%d service 0x%03x in %s (after %llu insns)\n", nsys,
                           g_ctx.R[12], sym_for(g_ctx.R[15]),
                           (unsigned long long)(g_cpu.insn_count - start));
                nsys++;
                g_ctx.R[15] += 2;                  /* what the backend does: skip UDF, r0 = status */
                g_ctx.R[0] = 0;
                if (nsys >= 200) { printf("  stopping after %d syscalls\n", nsys); break; }
                continue;
            }
            printf("  LdrInitializeThunk stopped: event %d imm 0x%x insn 0x%08x at 0x%08x (%s) after %d syscalls, %llu insns\n",
                   ev, g_cpu.event_imm, g_cpu.event_insn, g_ctx.R[15], sym_for(g_ctx.R[15]), nsys,
                   (unsigned long long)(g_cpu.insn_count - start));
            break;
        }
    }
    printf("ntdll real-code tests: %d passed, %d failed (%s)\n", passes, fails, test_cache ? "block cache" : "plain interpreter");
    return fails;
}

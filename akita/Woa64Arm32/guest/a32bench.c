/*
 * a32bench.exe: speed of the software ARM32 CPU on the device. Thumb-2, no CRT, imports ntdll only. Not part of the
 * image (a32hello.exe is the self-test); pushed and started by hand. Results go to C:\Data\a32bench.txt.
 *
 * Each workload is a hand-written loop whose guest instruction count is fixed: FIXED + PER_ITER * iterations, counting
 * the instructions of the workload function from its first to its return (the host harness checks the formulas).
 * The iteration count is calibrated so that each timed run takes about 0.75 s. Timing is RtlQueryPerformanceCounter,
 * which the ARM32 ntdll answers from CNTVCT without a system call.
 *   int-branch    ALU work with a data-dependent branch, a multiply and a bitfield extract (12 / iteration)
 *   copy-words    16 KB copied with LDR/STR post-increment, 4 words per inner iteration (10245 / 16 KB)
 *   ptr-chase     a random cycle through 65536 nodes (1 MB): load next, load value, add; 4 nodes per iteration
 *   calls         a direct BL to a leaf with PUSH/POP {.., pc} and a virtual call (two objects, alternating)
 *   vfp-neon      VMLA/VMUL/VADD.F64, VMLA.F32 Q, VADD.I32 Q, VEOR Q
 *   syscall       NtGetCurrentProcessorNumber through its ntdll stub: the cost of a guest system call round trip
 *   memcpy-ntdll  ntdll's memcpy (its NEON path), 16 KB per call; its count was taken on the host (it is ntdll's code)
 * Exit code 0x32. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
typedef long NTSTATUS;
typedef void *HANDLE;
typedef unsigned short WCHAR;
typedef unsigned long ULONG;
typedef unsigned long long u64;

typedef struct { unsigned short Length, MaximumLength; WCHAR *Buffer; } UNICODE_STRING;
typedef struct { ULONG Length; HANDLE RootDirectory; UNICODE_STRING *ObjectName; ULONG Attributes;
                 void *SecurityDescriptor, *SecurityQualityOfService; } OBJECT_ATTRIBUTES;
typedef struct { union { NTSTATUS Status; void *Pointer; }; ULONG Information; } IO_STATUS_BLOCK;

__declspec(dllimport) NTSTATUS __stdcall NtCreateFile(HANDLE *, ULONG, OBJECT_ATTRIBUTES *, IO_STATUS_BLOCK *, void *,
                                                      ULONG, ULONG, ULONG, ULONG, void *, ULONG);
__declspec(dllimport) NTSTATUS __stdcall NtWriteFile(HANDLE, HANDLE, void *, void *, IO_STATUS_BLOCK *, void *, ULONG,
                                                     void *, ULONG *);
__declspec(dllimport) NTSTATUS __stdcall NtClose(HANDLE);
__declspec(dllimport) int __stdcall RtlQueryPerformanceCounter(long long *);
__declspec(dllimport) int __stdcall RtlQueryPerformanceFrequency(long long *);
__declspec(dllimport) NTSTATUS __stdcall NtTerminateProcess(HANDLE, NTSTATUS);
__declspec(dllimport) ULONG __stdcall NtGetCurrentProcessorNumber(void);
__declspec(dllimport) void *__cdecl memcpy(void *, const void *, unsigned int);

/* ---- the workloads: unsigned w_x(unsigned iters, const void *arg), iters >= 1; checksum in r0 ---- */
__asm__(
    ".text\n\t.thumb\n\t.p2align 2\n"

    /* int-branch: fixed 7 (push, 3 movs, ldr; mov, pop), 12 per iteration (both ways of the branch) */
    "\t.global w_int\n\t.thumb_func\nw_int:\n\t"
    "push {r4-r7, lr}\n\tmovs r2, #0\n\tmovs r3, #1\n\tmovs r4, #0\n\tldr r6, =0x9e3779b9\n"
    "1:\n\tadds r2, r2, r3\n\teor.w r4, r4, r2, ror #7\n\tand r5, r4, #3\n\tcmp r5, #1\n\tbeq 2f\n\t"
    "add r4, r4, #0x55\n\tb 3f\n"
    "2:\n\tsub r4, r4, #0x33\n\tnop\n"
    "3:\n\tmul r3, r3, r6\n\tubfx r7, r4, #3, #5\n\tadd r2, r2, r7\n\tsubs r0, r0, #1\n\tbne 1b\n\t"
    "eor.w r0, r2, r4\n\tpop {r4-r7, pc}\n\t.ltorg\n"

    /* copy-words: arg = {src, dst}; fixed 5, 10245 per iteration (16 KB) */
    "\t.global w_copy\n\t.thumb_func\nw_copy:\n\t"
    "push {r4-r8, lr}\n\tldr r8, [r1]\n\tldr r12, [r1, #4]\n"
    "1:\n\tmov r1, r8\n\tmov r2, r12\n\tmov.w r3, #1024\n"
    "2:\n\tldr r4, [r1], #4\n\tldr r5, [r1], #4\n\tldr r6, [r1], #4\n\tldr r7, [r1], #4\n\t"
    "str r4, [r2], #4\n\tstr r5, [r2], #4\n\tstr r6, [r2], #4\n\tstr r7, [r2], #4\n\t"
    "subs r3, r3, #1\n\tbne 2b\n\t"
    "subs r0, r0, #1\n\tbne 1b\n\t"
    "mov r0, r7\n\tpop {r4-r8, pc}\n"

    /* ptr-chase: arg = {first node}; node = {next, value, -, -}; fixed 5, 14 per iteration (4 nodes) */
    "\t.global w_chase\n\t.thumb_func\nw_chase:\n\t"
    "push {r4, lr}\n\tldr r1, [r1]\n\tmovs r2, #0\n"
    "1:\n\t"
    "ldr r3, [r1, #4]\n\tldr r1, [r1]\n\tadd r2, r3\n\t"
    "ldr r3, [r1, #4]\n\tldr r1, [r1]\n\tadd r2, r3\n\t"
    "ldr r3, [r1, #4]\n\tldr r1, [r1]\n\tadd r2, r3\n\t"
    "ldr r3, [r1, #4]\n\tldr r1, [r1]\n\tadd r2, r3\n\t"
    "subs r0, r0, #1\n\tbne 1b\n\t"
    "mov r0, r2\n\tpop {r4, pc}\n"

    /* calls: arg = {objA, objB}; obj = {vtable, value}; vtable = {-, method}. fixed 8, 16 per iteration:
     * mov, bl, leaf (4), ldr vtable, ldr method, mov, blx, method (3), eor (next object), subs, bne */
    "\t.global w_calls\n\t.thumb_func\nw_calls:\n\t"
    "push {r4-r8, lr}\n\tldr r6, [r1]\n\tldr r7, [r1, #4]\n\teor.w r7, r7, r6\n\tmovs r5, #0\n\tmov r4, r0\n"
    "1:\n\tmov r0, r6\n\tbl w_leaf\n\t"
    "ldr r3, [r6]\n\tldr r3, [r3, #4]\n\tmov r0, r6\n\tblx r3\n\t"
    "eor.w r6, r6, r7\n\tsubs r4, r4, #1\n\tbne 1b\n\t"
    "mov r0, r5\n\tpop {r4-r8, pc}\n"
    "\t.thumb_func\nw_leaf:\n\tpush {r4, lr}\n\tldr r4, [r0, #4]\n\tadd r5, r4\n\tpop {r4, pc}\n"
    "\t.global w_meth_a\n\t.thumb_func\nw_meth_a:\n\tldr r1, [r0, #4]\n\tadd.w r5, r5, r1, lsl #1\n\tbx lr\n"
    "\t.global w_meth_b\n\t.thumb_func\nw_meth_b:\n\tldr r1, [r0, #4]\n\teor.w r5, r5, r1, lsl #3\n\tbx lr\n"

    /* vfp-neon: arg = 4 doubles (d0-d3) then 2 + 4 quads of floats / words (q2, q3, q8-q11); fixed 9,
     * 8 per iteration. Only caller-saved registers (d0-d7, d16-d31). */
    "\t.global w_fp\n\t.thumb_func\nw_fp:\n\t"
    "vldmia r1!, {d0-d3}\n\tvld1.32 {d4-d7}, [r1]!\n\tvld1.32 {d16-d19}, [r1]!\n\tvld1.32 {d20-d23}, [r1]\n"
    "1:\n\tvmla.f64 d2, d0, d1\n\tvmul.f64 d3, d3, d1\n\tvadd.f64 d3, d3, d0\n\t"
    "vmla.f32 q8, q2, q3\n\tvadd.i32 q9, q9, q10\n\tveor q11, q11, q9\n\t"
    "subs r0, r0, #1\n\tbne 1b\n\t"
    "vcvt.s32.f64 s0, d2\n\tvmov r0, s0\n\tvmov.32 r1, d22[0]\n\teors r0, r1\n\tbx lr\n"

    /* syscall: arg = {the function}; fixed 6, 4 per iteration plus the ntdll stub */
    "\t.global w_sys\n\t.thumb_func\nw_sys:\n\t"
    "push {r4-r6, lr}\n\tmov r4, r0\n\tldr r5, [r1]\n\tmovs r6, #0\n"
    "1:\n\tblx r5\n\tadd r6, r0\n\tsubs r4, r4, #1\n\tbne 1b\n\t"
    "mov r0, r6\n\tpop {r4-r6, pc}\n");

extern unsigned w_int(unsigned, const void *), w_copy(unsigned, const void *), w_chase(unsigned, const void *),
    w_calls(unsigned, const void *), w_fp(unsigned, const void *), w_sys(unsigned, const void *);
extern char w_meth_a[], w_meth_b[];

/* instructions of the 15254 ARM32 ntdll's NtGetCurrentProcessorNumber stub: PUSH {r0-r3}; MOV.W r12, #0xEA;
 * UDF #0xF8 (the system call); ADD SP, #16; BX LR. The UDF counts here; the interpreter's own counter skips it. */
#define SYS_STUB 5

static unsigned mc(unsigned iters, const void *arg);

enum { W_INT, W_COPY, W_CHASE, W_CALLS, W_FP, W_SYS, W_MEMCPY, NW };
static const struct {
    const char *name;
    unsigned (*fn)(unsigned, const void *);
    unsigned fixed, per;        /* guest instructions: fixed + per * iterations (0: not known) */
    unsigned bytes;             /* bytes copied per iteration, for MB/s */
} wl[NW] = {
    { "int-branch",   w_int,   7, 12, 0 },
    { "copy-words",   w_copy,  5, 10245, 16384 },
    { "ptr-chase",    w_chase, 5, 14, 0 },
    { "calls",        w_calls, 8, 16, 0 },
    { "vfp-neon",     w_fp,    9, 8, 0 },
    { "syscall",      w_sys,   6, 4 + SYS_STUB, 0 },
    { "memcpy-ntdll", mc,      15, 2598, 16384 },    /* counted by the host harness: this build of mc(), 15254 ntdll */
};

static unsigned buf_src[4096], buf_dst[4096];                   /* 16 KB each */
static unsigned nodes[65536 * 4];                               /* 1 MB */
static unsigned objs[2][2], vtab[2][2];
static unsigned fpdata[4 * 2 + 12 * 4] __attribute__((aligned(16)));

static unsigned mc(unsigned iters, const void *arg)
{
    (void)arg;
    for (unsigned i = 0; i < iters; i++) memcpy(buf_dst, buf_src, sizeof buf_src);
    return buf_dst[100];
}

/* 64-bit unsigned division without the CRT's helper */
static u64 udiv64(u64 n, u64 d)
{
    if (!d) return 0;
    u64 q = 0, r = 0;
    for (int i = 63; i >= 0; i--) {
        r = (r << 1) | ((n >> i) & 1);
        if (r >= d) { r -= d; q |= 1ull << i; }
    }
    return q;
}

static u64 qpc(void) { long long c = 0; RtlQueryPerformanceCounter(&c); return (u64)c; }

static char *put_s(char *p, const char *s) { while (*s) *p++ = *s++; return p; }
/* v right-aligned in w columns, with dec decimals (v is scaled by 10^dec) */
static char *put_u(char *p, u64 v, int w, int dec)
{
    char d[24];
    int n = 0;
    do {
        u64 q = udiv64(v, 10);
        d[n++] = (char)('0' + (v - q * 10));
        v = q;
        if (n == dec) d[n++] = '.';
    } while (v || n <= dec);
    for (int i = n; i < w; i++) *p++ = ' ';
    while (n) *p++ = d[--n];
    return p;
}
static char *put_x(char *p, unsigned v)
{
    for (int i = 28; i >= 0; i -= 4) *p++ = "0123456789abcdef"[(v >> i) & 15];
    return p;
}

static unsigned wlen(const WCHAR *s) { unsigned n = 0; while (s[n]) n++; return n; }

static HANDLE create(WCHAR *path)
{
    UNICODE_STRING u = { (unsigned short)(wlen(path) * 2), (unsigned short)(wlen(path) * 2 + 2), path };
    OBJECT_ATTRIBUTES oa = { sizeof(oa), 0, &u, 0x40, 0, 0 };
    IO_STATUS_BLOCK io;
    HANDLE h = 0;
    if (NtCreateFile(&h, 0x120116 | 0x100000, &oa, &io, 0, 0x80, 0, 5 /* FILE_OVERWRITE_IF */, 0x20 | 0x40, 0, 0) < 0)
        return 0;
    return h;
}

static void setup(void)
{
    unsigned seed = 12345;
    for (unsigned i = 0; i < 4096; i++) { seed = seed * 1103515245u + 12345u; buf_src[i] = seed; }
    /* a single random cycle over all nodes (Sattolo): next pointers, values */
    static unsigned perm[65536];
    for (unsigned i = 0; i < 65536; i++) perm[i] = i;
    for (unsigned i = 65535; i > 0; i--) {
        seed = seed * 1103515245u + 12345u;
        unsigned j = (seed >> 8) % i, t = perm[i];
        perm[i] = perm[j]; perm[j] = t;
    }
    for (unsigned i = 0; i < 65536; i++) {
        nodes[perm[i] * 4] = (unsigned)&nodes[perm[(i + 1) & 65535] * 4];
        nodes[perm[i] * 4 + 1] = i;
    }
    vtab[0][1] = (unsigned)w_meth_a | 1;
    vtab[1][1] = (unsigned)w_meth_b | 1;
    objs[0][0] = (unsigned)vtab[0]; objs[0][1] = 3;
    objs[1][0] = (unsigned)vtab[1]; objs[1][1] = 5;
    static const double fd[4] = { 1.0000001, 0.9999999, 0.0, 1.0 };
    memcpy(fpdata, fd, sizeof fd);
    float *f = (float *)(fpdata + 8);
    for (int i = 0; i < 8; i++) f[i] = 0.001f * (float)(i + 1);       /* q2, q3 */
    for (int i = 8; i < 12; i++) f[i] = 0.0f;                         /* q8 */
    for (int i = 12; i < 24; i++) fpdata[8 + i] = (unsigned)i * 0x01010101u;   /* q9, q10, q11 */
}

int _fltused;

void __stdcall a32_main(void)
{
    setup();
    long long freq = 0;
    RtlQueryPerformanceFrequency(&freq);
    if (freq <= 0) freq = 1;
    const void *arg[NW];
    static unsigned copy_arg[2], chase_arg[1], calls_arg[2], sys_arg[1];
    copy_arg[0] = (unsigned)buf_src; copy_arg[1] = (unsigned)buf_dst;
    chase_arg[0] = (unsigned)&nodes[0];
    calls_arg[0] = (unsigned)objs[0]; calls_arg[1] = (unsigned)objs[1];
    sys_arg[0] = (unsigned)NtGetCurrentProcessorNumber;
    arg[W_INT] = 0; arg[W_COPY] = copy_arg; arg[W_CHASE] = chase_arg; arg[W_CALLS] = calls_arg;
    arg[W_FP] = fpdata; arg[W_SYS] = sys_arg; arg[W_MEMCPY] = 0;

    static char text[2048];
    char *t = text;
    t = put_s(t, "a32bench: ARM32 software CPU speed; QPC frequency ");
    t = put_u(t, (u64)freq, 0, 0);
    t = put_s(t, " Hz; insns = guest instructions in the workload function (fixed + per iteration * iters)\r\n");
    t = put_s(t, "workload           iters        insns           us     MIPS  other         checksum\r\n");
    u64 tot_insns = 0, tot_us = 0;
    const u64 target = ((u64)freq * 3) >> 2, probe = udiv64((u64)freq, 20);
    for (int w = 0; w < NW; w++) {
        /* calibrate: grow the count until a run takes 1/20 s, then scale to 0.75 s */
        unsigned iters = 16, sum;
        u64 dt;
        for (;;) {
            u64 t0 = qpc();
            wl[w].fn(iters, arg[w]);
            dt = qpc() - t0;
            if (dt >= probe || iters >= (1u << 28)) break;
            iters *= 4;
        }
        if (!dt) dt = 1;
        u64 n = udiv64((u64)iters * target, dt);
        if (n < 1) n = 1;
        if (n > 0xffffffffull) n = 0xffffffffull;
        iters = (unsigned)n;
        u64 t0 = qpc();
        sum = wl[w].fn(iters, arg[w]);
        dt = qpc() - t0;
        u64 us = udiv64(dt * 1000000ull, (u64)freq);
        if (!us) us = 1;
        u64 insns = wl[w].per ? wl[w].fixed + (u64)wl[w].per * iters : 0;
        t = put_s(t, wl[w].name);
        { int l = 0; while (wl[w].name[l]) l++; for (; l < 12; l++) *t++ = ' '; }
        t = put_u(t, iters, 12, 0);
        if (insns) t = put_u(t, insns, 13, 0); else t = put_s(t, "            -");
        t = put_u(t, us, 13, 0);
        if (insns) { t = put_u(t, udiv64(insns * 100, us), 9, 2); tot_insns += insns; tot_us += us; }
        else t = put_s(t, "        -");
        if (wl[w].bytes) { t = put_s(t, "  MB/s   "); t = put_u(t, udiv64((u64)wl[w].bytes * iters, us), 6, 0); }
        else if (w == W_SYS) { t = put_s(t, "  ns/call"); t = put_u(t, udiv64(us * 1000, iters), 6, 0); }
        else t = put_s(t, "             ");
        t = put_s(t, "  ");
        t = put_x(t, sum);
        t = put_s(t, "\r\n");
    }
    t = put_s(t, "total (known)                 ");
    t = put_u(t, tot_insns, 13, 0);
    t = put_u(t, tot_us, 13, 0);
    t = put_u(t, udiv64(tot_insns * 100, tot_us ? tot_us : 1), 9, 2);
    t = put_s(t, "\r\n");

    HANDLE h = create(L"\\??\\C:\\Data\\a32bench.txt");
    if (h) {
        IO_STATUS_BLOCK io;
        NtWriteFile(h, 0, 0, 0, &io, text, (ULONG)(t - text), 0, 0);
        NtClose(h);
    }
    NtTerminateProcess((HANDLE)-1, 0x32);
}

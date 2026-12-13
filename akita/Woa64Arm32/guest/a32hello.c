/*
 * a32hello.exe: the first ARM32 program for the software WoW64 backend. Thumb-2, no CRT, imports ntdll only.
 * It computes a few things that need different parts of the interpreter (integer divide, long multiply, VFP, NEON
 * through ntdll's memcpy/memset), writes them to C:\Data\a32hello.txt and also opens a file whose name carries the
 * result, so the EL2 monitor's file-open trace shows it without reading the phone's disk: \??\C:\Data\A32-<x>-<y>.
 * Exit code 0x32 when every check passed, else 0xA0000000 | failed bits 0-11 << 16 | a diagnostic word (see the end
 * of a32_main; the file name has all 14 bits). Checks 12 and 13 run code in A32 (ARM) state. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
typedef long NTSTATUS;
typedef void *HANDLE;
typedef unsigned short WCHAR;
typedef unsigned long ULONG;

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
__declspec(dllimport) NTSTATUS __stdcall NtTerminateProcess(HANDLE, NTSTATUS);
__declspec(dllimport) void *__cdecl memcpy(void *, const void *, unsigned int);
__declspec(dllimport) void *__cdecl memset(void *, int, unsigned int);
__declspec(dllimport) void *__stdcall RtlAddVectoredExceptionHandler(ULONG, void *);
__declspec(dllimport) ULONG __stdcall RtlRemoveVectoredExceptionHandler(void *);
__declspec(dllimport) void __stdcall RtlRaiseException(void *);
__declspec(dllimport) NTSTATUS __stdcall RtlCreateUserThread(HANDLE, void *, unsigned char, ULONG, ULONG, ULONG, void *,
                                                             void *, HANDLE *, void *);
__declspec(dllimport) void __stdcall RtlExitUserThread(NTSTATUS);
__declspec(dllimport) NTSTATUS __stdcall NtWaitForSingleObject(HANDLE, unsigned char, long long *);
__declspec(dllimport) NTSTATUS __stdcall NtSuspendThread(HANDLE, ULONG *);
__declspec(dllimport) NTSTATUS __stdcall NtResumeThread(HANDLE, ULONG *);
__declspec(dllimport) NTSTATUS __stdcall NtGetContextThread(HANDLE, void *);
__declspec(dllimport) NTSTATUS __stdcall NtSetContextThread(HANDLE, void *);
__declspec(dllimport) NTSTATUS __stdcall NtTerminateThread(HANDLE, NTSTATUS);
__declspec(dllimport) NTSTATUS __stdcall NtDelayExecution(unsigned char, long long *);

#define FILE_GENERIC_WRITE        0x120116
#define SYNCHRONIZE               0x100000
#define FILE_OVERWRITE_IF         5
#define FILE_SYNCHRONOUS_IO_NONALERT 0x20
#define FILE_NON_DIRECTORY_FILE   0x40
#define OBJ_CASE_INSENSITIVE      0x40

int _fltused;

static unsigned wlen(const WCHAR *s) { unsigned n = 0; while (s[n]) n++; return n; }

static HANDLE create(WCHAR *path)
{
    UNICODE_STRING u = { (unsigned short)(wlen(path) * 2), (unsigned short)(wlen(path) * 2 + 2), path };
    OBJECT_ATTRIBUTES oa = { sizeof(oa), 0, &u, OBJ_CASE_INSENSITIVE, 0, 0 };
    IO_STATUS_BLOCK io;
    HANDLE h = 0;
    if (NtCreateFile(&h, FILE_GENERIC_WRITE | SYNCHRONIZE, &oa, &io, 0, 0x80, 0, FILE_OVERWRITE_IF,
                     FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, 0, 0) < 0)
        return 0;
    return h;
}

static WCHAR *hex(WCHAR *p, unsigned v)
{
    for (int i = 28; i >= 0; i -= 4) *p++ = L"0123456789ABCDEF"[(v >> i) & 15];
    return p;
}

static char *hexa(char *p, const char *label, unsigned v)
{
    while (*label) *p++ = *label++;
    for (int i = 28; i >= 0; i -= 4) *p++ = "0123456789ABCDEF"[(v >> i) & 15];
    *p++ = '\r'; *p++ = '\n';
    return p;
}

/* ---- exception dispatch: a guest fault goes host fault -> wow64 -> wowarmsw -> the guest's KiUserExceptionDispatcher
 * -> vectored handler -> NtContinue. a32_faults(n) sets r4-r11, d8 and FPSCR (round towards zero) to known values,
 * runs fault n at label a32_f<n> with r1 = 0x10, and returns r0 (the handler sets it in the context) in r0 and
 * 1 in r1 when r4-r11, d8 and FPSCR survived. */
__asm__(
    ".text\n\t.thumb\n\t.p2align 2\n\t.global a32_faults\n\t.thumb_func\n"
    "a32_faults:\n\t"
    "push {r4-r11, lr}\n\tvpush {d8}\n\tvmrs r2, fpscr\n\tpush {r2, r3}\n\t"
    "mov r3, #0x00c00000\n\tvmsr fpscr, r3\n\t"
    "ldr r4, =0x44444444\n\tldr r5, =0x55555555\n\tldr r6, =0x66666666\n\tldr r7, =0x77777777\n\t"
    "ldr r8, =0x88888888\n\tldr r9, =0x99999999\n\tldr r10, =0xaaaaaaaa\n\tldr r11, =0xbbbbbbbb\n\t"
    "vmov d8, r4, r5\n\tmovs r1, #0x10\n\t"
    "cmp r0, #1\n\tbeq 1f\n\tcmp r0, #2\n\tbeq 2f\n\tcmp r0, #3\n\tbeq 3f\n\tcmp r0, #4\n\tbeq 4f\n\t"
    "cmp r0, #5\n\tbeq 5f\n"
    ".global a32_f0\na32_f0:\n\tldr r0, [r1]\n\tb 9f\n"                 /* read of the null page */
    "1:\n.global a32_f1\na32_f1:\n\tstr r1, [r1]\n\tb 9f\n"             /* write */
    "2:\n.global a32_f2\na32_f2:\n\tudf #0xfe\n\tb 9f\n"                /* __debugbreak */
    "3:\n.global a32_f3\na32_f3:\n\tudf #0xf9\n\tb 9f\n"                /* __brkdiv0 */
    "4:\n.global a32_f4\na32_f4:\n\tudf #0x20\n\tb 9f\n"                /* unassigned 16-bit UDF */
    "5:\n.global a32_f5\na32_f5:\n\tudf.w #0x123\n\tb 9f\n"             /* 32-bit UDF */
    "9:\n\tmovs r1, #0\n\t"
    "ldr r2, =0x44444444\n\tcmp r4, r2\n\tbne 8f\n\tldr r2, =0x55555555\n\tcmp r5, r2\n\tbne 8f\n\t"
    "ldr r2, =0x66666666\n\tcmp r6, r2\n\tbne 8f\n\tldr r2, =0x77777777\n\tcmp r7, r2\n\tbne 8f\n\t"
    "ldr r2, =0x88888888\n\tcmp r8, r2\n\tbne 8f\n\tldr r2, =0x99999999\n\tcmp r9, r2\n\tbne 8f\n\t"
    "ldr r2, =0xaaaaaaaa\n\tcmp r10, r2\n\tbne 8f\n\tldr r2, =0xbbbbbbbb\n\tcmp r11, r2\n\tbne 8f\n\t"
    "vmov r2, r3, d8\n\tcmp r2, r4\n\tbne 8f\n\tcmp r3, r5\n\tbne 8f\n\t"
    "vmrs r2, fpscr\n\tmov r3, #0x00c00000\n\tcmp r2, r3\n\tbne 8f\n\t"
    "movs r1, #1\n"
    "8:\n\tpop {r2, r3}\n\tvmsr fpscr, r2\n\tvpop {d8}\n\tpop {r4-r11, pc}\n\t.ltorg\n");
extern unsigned long long a32_faults(unsigned n);
extern char a32_f0[], a32_f1[], a32_f2[], a32_f3[], a32_f4[], a32_f5[];

/* a32_v8(out[11], in[6]): ARMv8 VFP / NEON instructions (as .inst.w: the guest is built for ARMv7) from FPSCR = 0;
 * out = s6..s12, d18, FPSCR, MVFR2. Only caller-saved registers (d0-d7, d16-d31) are touched. */
__asm__(
    ".text\n\t.thumb\n\t.p2align 2\n\t.global a32_v8\n\t.thumb_func\n"
    "a32_v8:\n\t"
    "vmrs r12, fpscr\n\tmovs r2, #0\n\tvmsr fpscr, r2\n\t"
    "vldmia r1, {s0-s5}\n\tvmov s9, r2\n\t"
    ".inst.w 0xfeb83a40\n\t"                      /* vrinta.f32 s6, s0 */
    ".inst.w 0xfefb3a60\n\t"                      /* vrintm.f32 s7, s1 */
    ".inst.w 0xeeb24a41\n\t"                      /* vcvtb.f32.f16 s8, s2 */
    ".inst.w 0xeef34a61\n\t"                      /* vcvtb.f16.f32 s9, s3 */
    ".inst.w 0xfe825a22\n\t"                      /* vmaxnm.f32 s10, s4, s5 */
    ".inst.w 0xfefc5ae0\n\t"                      /* vcvta.s32.f32 s11, s1 */
    "vcmp.f32 s0, s5\n\tvmrs APSR_nzcv, fpscr\n\t"
    ".inst.w 0xfe306a22\n\t"                      /* vselgt.f32 s12, s0, s5 */
    "vmov.f64 d16, d0\n\t"
    ".inst.w 0xfffa1420\n\t"                      /* vrintn.f32 d17, d16 */
    ".inst.w 0xfff62620\n\t"                      /* vcvt.f16.f32 d18, q8 */
    "vstmia r0, {s6-s12}\n\tvstr d18, [r0, #28]\n\t"
    "vmrs r2, fpscr\n\tstr r2, [r0, #36]\n\t"
    ".inst.w 0xeef52a10\n\t"                      /* vmrs r2, mvfr2 */
    "str r2, [r0, #40]\n\t"
    "vmsr fpscr, r12\n\tbx lr\n");
extern void a32_v8(unsigned *out, const unsigned *in);

/* a32_arm(out[20], in[4]): A32 (ARM state) code, entered with BLX from Thumb. Data processing with shifts and
 * conditions, long multiply, parallel add + SEL, SDIV, CLZ/RBIT/BFI, SSAT + MRS, SMLAD, LDRD, a literal load, a call
 * to Thumb code (in[2]) with BLX and back, CRC32W, VFP, NEON, AESE; returns to Thumb with POP {.., pc}. in = { 0x12345678,
 * 5, Thumb helper | 1, 0x80000000 }. Only caller-saved VFP registers (q0, q1, d16, d17) are touched.
 * a32_afaults(n): fault n in A32 state with r1 = 0x10; the handler sets r0 and skips 4 bytes.
 * The Windows target only assembles Thumb, so the A32 code is given as words (assembled for ARMv8.1-A, listed beside). */
__asm__(
    ".text\n\t.p2align 2\n\t"
    ".global a32_arm\na32_arm:\n\t"
    ".word 0xe92d4ff0\n\t"      /* push {r4-r11, lr} */
    ".word 0xe1a0b000\n\t"      /* mov r11, r0 */
    ".word 0xe3a06000\n\t"      /* mov r6, #0 */
    ".word 0xe12cf006\n\t"      /* msr APSR_nzcvqg, r6 */
    ".word 0xe891003c\n\t"      /* ldm r1, {r2, r3, r4, r5} */
    ".word 0xe0926203\n\t"      /* adds r6, r2, r3, lsl #4 */
    ".word 0xe48b6004\n\t"      /* str r6, [r11], #4 */
    ".word 0xe3530005\n\t"      /* cmp r3, #5 */
    ".word 0x03a06001\n\t"      /* moveq r6, #1 */
    ".word 0x13a06002\n\t"      /* movne r6, #2 */
    ".word 0xc2866008\n\t"      /* addgt r6, r6, #8 */
    ".word 0xa2866010\n\t"      /* addge r6, r6, #16 */
    ".word 0xe48b6004\n\t"      /* str r6, [r11], #4 */
    ".word 0xe0876592\n\t"      /* umull r6, r7, r2, r5 */
    ".word 0xe8ab00c0\n\t"      /* stm r11!, {r6, r7} */
    ".word 0xe6526f95\n\t"      /* uadd8 r6, r2, r5 */
    ".word 0xe6827fb3\n\t"      /* sel r7, r2, r3 */
    ".word 0xe8ab00c0\n\t"      /* stm r11!, {r6, r7} */
    ".word 0xe716f315\n\t"      /* sdiv r6, r5, r3 */
    ".word 0xe16f7f13\n\t"      /* clz r7, r3 */
    ".word 0xe6ff8f32\n\t"      /* rbit r8, r2 */
    ".word 0xe8ab01c0\n\t"      /* stm r11!, {r6, r7, r8} */
    ".word 0xe6a76012\n\t"      /* ssat r6, #0x8, r2 */
    ".word 0xe10f7000\n\t"      /* mrs r7, apsr */
    ".word 0xe7cb8413\n\t"      /* bfi r8, r3, #8, #4 */
    ".word 0xe8ab01c0\n\t"      /* stm r11!, {r6, r7, r8} */
    ".word 0xe7065312\n\t"      /* smlad r6, r2, r3, r5 */
    ".word 0xe1c180d0\n\t"      /* ldrd r8, r9, [r1] */
    ".word 0xe08870e9\n\t"      /* add r7, r8, r9, ror #1 */
    ".word 0xe59fa044\n\t"      /* ldr r10, [pc, #0x44] */
    ".word 0xe8ab04c0\n\t"      /* stm r11!, {r6, r7, r10} */
    ".word 0xe1a00002\n\t"      /* mov r0, r2 */
    ".word 0xe12fff34\n\t"      /* blx r4 */
    ".word 0xe48b0004\n\t"      /* str r0, [r11], #4 */
    ".word 0xe1426043\n\t"      /* crc32w r6, r2, r3 */
    ".word 0xee003a10\n\t"      /* vmov s0, r3 */
    ".word 0xeeb80ac0\n\t"      /* vcvt.f32.s32 s0, s0 */
    ".word 0xee300a00\n\t"      /* vadd.f32 s0, s0, s0 */
    ".word 0xee107a10\n\t"      /* vmov r7, s0 */
    ".word 0xee802b90\n\t"      /* vdup.32 d16, r2 */
    ".word 0xf2e41530\n\t"      /* vshl.i32 d17, d16, #0x4 */
    ".word 0xec598b31\n\t"      /* vmov r8, r9, d17 */
    ".word 0xf3000150\n\t"      /* veor q0, q0, q0 */
    ".word 0xf3022152\n\t"      /* veor q1, q1, q1 */
    ".word 0xf3b00302\n\t"      /* aese.8 q0, q1 */
    ".word 0xee109a10\n\t"      /* vmov r9, s0 */
    ".word 0xe8ab03c0\n\t"      /* stm r11!, {r6, r7, r8, r9} */
    ".word 0xe8bd8ff0\n\t"      /* pop {r4-r11, pc} */
    ".word 0xa32a32a3\n\t"      /* literal */
    ".global a32_afaults\na32_afaults:\n\t"
    ".word 0xe92d4010\n\t"      /* push {r4, lr} */
    ".word 0xe3a01010\n\t"      /* mov r1, #16 */
    ".word 0xe3500001\n\t"      /* cmp r0, #1 */
    ".word 0x0a000005\n\t"      /* beq 0xec <a32_af1> */
    ".word 0xe3500002\n\t"      /* cmp r0, #2 */
    ".word 0x0a000005\n\t"      /* beq 0xf4 <a32_af2> */
    ".word 0xe3500003\n\t"      /* cmp r0, #3 */
    ".word 0x0a000005\n\t"      /* beq 0xfc <a32_af3> */
    ".global a32_af0\na32_af0:\n\t"
    ".word 0xe7f000f0\n\t"      /* udf #0x0 */
    ".word 0xea000005\n\t"      /* b 0x104 <a32_af3+0x8> */
    ".global a32_af1\na32_af1:\n\t"
    ".word 0xe5910000\n\t"      /* ldr r0, [r1] */
    ".word 0xea000003\n\t"      /* b 0x104 <a32_af3+0x8> */
    ".global a32_af2\na32_af2:\n\t"
    ".word 0xf3666bb3\n\t"      /* vqrdmlah.s32 d22, d22, d19 */
    ".word 0xea000001\n\t"      /* b 0x104 <a32_af3+0x8> */
    ".global a32_af3\na32_af3:\n\t"
    ".word 0xe1012092\n\t"      /* swp r2, r2, [r1] */
    ".word 0xeaffffff\n\t"      /* b 0x104 <a32_af3+0x8> */
    ".word 0xe8bd8010\n\t"      /* pop {r4, pc} */
    ".thumb\n\t.p2align 1\n\t.global a32_thumb_inc\n\t.thumb_func\n"
    "a32_thumb_inc:\n\tadds r0, #1\n\tbx lr\n");
extern char a32_arm[], a32_afaults[], a32_thumb_inc[], a32_af0[], a32_af1[], a32_af2[], a32_af3[];

typedef struct { ULONG Code, Flags; void *Record; void *Address; ULONG NumberParameters; ULONG Info[15]; } EXREC32;
typedef struct { EXREC32 *Record; ULONG *Context; } EXPTRS32;  /* ARM CONTEXT as words: R0 = [1], Pc = [16] */
static volatile ULONG vh_code, vh_addr, vh_info0, vh_info1, vh_count, vh_skip, vh_pc, vh_cpsr;

static long __stdcall veh(EXPTRS32 *ep)
{
    vh_count++;
    vh_code = ep->Record->Code;
    vh_addr = (ULONG)ep->Record->Address;
    vh_info0 = ep->Record->Info[0];
    vh_info1 = ep->Record->Info[1];
    vh_pc = ep->Context[16];
    vh_cpsr = ep->Context[17];
    if (vh_code == 0xE0000A32u) return -1;      /* RtlRaiseException: the context is already its caller's */
    ep->Context[16] += vh_skip;                 /* past the faulting instruction */
    ep->Context[1] = 0x01234A32u;               /* r0 */
    return -1;                                  /* EXCEPTION_CONTINUE_EXECUTION */
}

/* ---- threads: atomics (LDREX/STREX, LDREXD/STREXD) under contention, and per-thread FPSCR */
#define NITER 100000
static volatile unsigned cnt32;
static volatile unsigned long long cnt64;
static volatile unsigned thr_fp[3];
static const unsigned thr_mode[3] = { 0x00c00000u, 0x00400000u, 0x00800000u };   /* RZ, RP, RM */
static const unsigned thr_num[3] = { 0x3f800000u, 0xbf800000u, 0x3f800000u };    /* 1, -1, 1 (divided by 3) */
static const unsigned thr_want[3] = { 0x3eaaaaaau, 0xbeaaaaaau, 0x3eaaaaaau };   /* round to nearest: ...ab */

static void set_fpscr(unsigned v) { __asm__ volatile("vmsr fpscr, %0" : : "r"(v) : "memory"); }
static unsigned fdiv_bits(unsigned a, unsigned b)
{
    unsigned q;
    __asm__ volatile("vmov s0, %1\n\tvmov s1, %2\n\tvdiv.f32 s2, s0, s1\n\tvmov %0, s2"
                     : "=r"(q) : "r"(a), "r"(b) : "s0", "s1", "s2");
    return q;
}
static void work(void)
{
    for (int i = 0; i < NITER; i++) {
        __atomic_fetch_add(&cnt32, 1, __ATOMIC_SEQ_CST);
        __atomic_fetch_add(&cnt64, 3, __ATOMIC_SEQ_CST);
    }
}
static NTSTATUS __stdcall thread_main(void *arg)
{
    unsigned i = (unsigned)arg;
    set_fpscr(thr_mode[i]);                     /* kept while the others run in theirs */
    work();
    thr_fp[i] = fdiv_bits(thr_num[i], 0x40400000u);
    RtlExitUserThread(0);
    return 0;
}

/* ---- suspend + Get/SetThreadContext from another thread. a32_spin(state) loops forever: r4 counts, is stored to
 * state[0], then a 32-bit LDM and an ADD.W. The test suspends it, reads its context (PC must be in the loop, r4 must
 * agree with state[0]), redirects it to spin_done and resumes it. If the interpreter finished a half-done
 * instruction after the context was taken, it would overwrite the new PC and the spinner would never stop. */
__asm__(
    ".text\n\t.thumb\n\t.p2align 2\n\t.global a32_spin\n\t.thumb_func\n"
    "a32_spin:\n\tmovs r4, #0\n"
    ".global a32_spin_loop\na32_spin_loop:\n\t"
    "adds r4, #1\n\tstr r4, [r0]\n\tldm.w r0, {r1, r2, r3}\n\tadd.w r5, r4, r1\n\tb a32_spin_loop\n"
    ".global a32_spin_end\na32_spin_end:\n\tnop\n");
extern char a32_spin[], a32_spin_loop[], a32_spin_end[];
static volatile unsigned spin_state[4];

static void __stdcall spin_done(volatile unsigned *s)
{
    s[1] = 0x5EED0A32u;
    RtlExitUserThread(0);
}

static volatile unsigned vin[4] = { 1000000007u, 97u, 0x12345678u, 3u };
static volatile double din[2] = { 2.0, 0.1 };

void __stdcall a32_main(void)
{
    unsigned ok = 0, failed = 0;
    /* integer divide (SDIV/UDIV or ntdll's helpers) */
    unsigned q = vin[0] / vin[1], r = vin[0] % vin[1];
    if (q == 10309278u && r == 41u) ok |= 1; else failed |= 1;
    /* 64-bit multiply */
    unsigned long long m = (unsigned long long)vin[2] * vin[2];
    if (m == 0x14B66DC1DF4D840ull) ok |= 2; else failed |= 2;
    /* VFP: sqrt(2) * 10 + 0.1, truncated */
    double s, x = din[0];
    __asm__("vsqrt.f64 %P0, %P1" : "=w"(s) : "w"(x));
    s = s * 10.0 + din[1];
    if ((int)(s * 1000.0) == 14242) ok |= 4; else failed |= 4;
    /* NEON paths of ntdll's memset/memcpy over an unaligned 300-byte block */
    static unsigned char a[512], b[512];
    unsigned sum = 0;
    memset(a + 3, 0x5A, 300);
    memcpy(b + 1, a + 3, 300);
    for (int i = 0; i < 512; i++) sum += b[i];
    if (sum == 0x5A * 300) ok |= 8; else failed |= 8;
    /* RtlQueryPerformanceCounter: ARM32 ntdll reads CNTVCT (MRRC p15, 1, c14) itself when SharedUserData allows */
    long long c1 = 0, c2 = 0;
    RtlQueryPerformanceCounter(&c1);
    for (volatile int i = 0; i < 1000; i++) ;
    RtlQueryPerformanceCounter(&c2);
    if (c1 > 0 && c2 > c1) ok |= 16; else failed |= 16;
    /* ARMv8 CRC32B (PF_ARM_V8_CRC32 is reported to ARM32 code), as .inst so the v7 target assembles it */
    {
        register unsigned a0 __asm__("r0") = 0xffffffffu, a1 __asm__("r1") = 0x61, a2 __asm__("r2");
        __asm__ volatile(".inst.w 0xfac0f281" : "=r"(a2) : "r"(a0), "r"(a1));   /* crc32b r2, r0, r1 */
        if (a2 == 0x174841bcu) ok |= 32; else failed |= 32;
    }
    /* VPMIN.F32 (NEON with bits 11:8 = 1111 under U = 1) and CNTFRQ */
    {
        float pm[2];
        __asm__ volatile("vmov.f32 d16, #1.0\n\tvmov.f32 d17, #-2.0\n\tvpmin.f32 d18, d16, d17\n\tvst1.32 {d18}, [%0]"
                         : : "r"(pm) : "d16", "d17", "d18", "memory");
        unsigned frq;
        __asm__ volatile("mrc p15, #0, %0, c14, c0, #0" : "=r"(frq));
        if (pm[0] == 1.0f && pm[1] == -2.0f && frq) ok |= 64; else failed |= 64;
    }
    /* The FP environment: FPSCR's RMode / FZ reach the host FPU and its cumulative flags come back (VFP); Advanced
     * SIMD ignores them (FZ, DN, round to nearest) and VRECPE gives the hardware's 8-bit estimate */
    {
        static volatile unsigned fv[4] = { 0x3f800000u, 0x40400000u, 0x00000001u, 0x40800000u };   /* 1, 3, denormal, 4 */
        unsigned save, rz, fz, q, z, nz[2], re;
        __asm__ volatile(
            "vmrs %[save], fpscr\n\t"
            "vmov s0, %[one]\n\tvmov s1, %[three]\n\tvmov s2, %[den]\n\tvmov s3, %[four]\n\t"
            "mov r12, #0x00c00000\n\tvmsr fpscr, r12\n\t"                 /* round towards zero, flags clear */
            "vdiv.f32 s4, s0, s1\n\t"
            "vmrs %[rz], fpscr\n\tvmov %[q], s4\n\t"
            "mov r12, #0x01000000\n\tvmsr fpscr, r12\n\t"                 /* FZ */
            "vadd.f32 s5, s2, s2\n\t"                                     /* 2 * denormal: 0 under FZ, IDC */
            "vmrs %[fz], fpscr\n\tvmov %[z], s5\n\t"
            "mov r12, #0\n\tvmsr fpscr, r12\n\t"                          /* back to IEEE defaults: NEON still flushes */
            "vdup.32 d16, %[den]\n\tvmov.i32 d17, #0\n\tvadd.f32 d18, d16, d17\n\tvmov %[n0], %[n1], d18\n\t"
            "vdup.32 d19, %[four]\n\tvrecpe.f32 d20, d19\n\tvmov.32 %[re], d20[0]\n\t"
            "vmsr fpscr, %[save]"
            : [save] "=&r"(save), [rz] "=&r"(rz), [fz] "=&r"(fz), [q] "=&r"(q), [z] "=&r"(z),
              [n0] "=&r"(nz[0]), [n1] "=&r"(nz[1]), [re] "=&r"(re)
            : [one] "r"(fv[0]), [three] "r"(fv[1]), [den] "r"(fv[2]), [four] "r"(fv[3])
            : "r12", "s0", "s1", "s2", "s3", "s4", "s5", "d16", "d17", "d18", "d19", "d20", "memory");
        if (q == 0x3eaaaaaau && (rz & 0x10) && z == 0 && (fz & 0x80) && nz[0] == 0 && nz[1] == 0 && re == 0x3e7f8000u)
            ok |= 128;
        else failed |= 128;
    }
    /* Exception dispatch through a vectored handler and back (NtContinue): code, address, parameters, the context
     * change, preserved registers; then RtlRaiseException (NtRaiseException). diag = first failure. */
    unsigned diag = 0;
    {
        static const struct { ULONG skip, code, info0; } fc[6] = {
            { 2, 0xC0000005u, 0 }, { 2, 0xC0000005u, 1 }, { 2, 0x80000003u, ~0u },
            { 2, 0xC0000094u, ~0u }, { 2, 0xC000001Du, ~0u }, { 4, 0xC000001Du, ~0u } };
        char *const fa[6] = { a32_f0, a32_f1, a32_f2, a32_f3, a32_f4, a32_f5 };
        void *vh = RtlAddVectoredExceptionHandler(1, (void *)veh);
        unsigned good = vh != 0;
        for (unsigned i = 0; good && i < 6; i++) {
            vh_skip = fc[i].skip; vh_count = 0;
            unsigned long long r = a32_faults(i);
            unsigned c_ok = vh_code == fc[i].code, a_ok = (vh_addr | 1) == ((ULONG)fa[i] | 1);
            unsigned i_ok = fc[i].info0 == ~0u || (vh_info0 == fc[i].info0 && vh_info1 == 0x10);
            unsigned r0_ok = (unsigned)r == 0x01234A32u, regs_ok = (unsigned)(r >> 32) == 1;
            if (vh_count != 1 || !c_ok || !a_ok || !i_ok || !r0_ok || !regs_ok) {
                diag = ((i + 1) << 12) | ((vh_count & 15) << 8) | (c_ok << 4) | (a_ok << 3) | (i_ok << 2) |
                       (r0_ok << 1) | regs_ok;
                good = 0;
            }
        }
        if (good) {
            EXREC32 er = { 0xE0000A32u, 0, 0, 0, 1, { 0x5150 } };
            vh_count = 0;
            RtlRaiseException(&er);
            if (vh_count != 1 || vh_code != 0xE0000A32u || vh_info0 != 0x5150) {
                diag = 0x7000 | ((vh_count & 15) << 8) | (vh_code == 0xE0000A32u);
                good = 0;
            }
        }
        if (vh) RtlRemoveVectoredExceptionHandler(vh);
        if (good) ok |= 256; else failed |= 256;
    }
    /* Three more threads: contended 32- and 64-bit atomics, each thread in its own rounding mode */
    {
        HANDLE th[3] = { 0, 0, 0 };
        ULONG cid[2];
        unsigned created = 0;
        for (unsigned i = 0; i < 3; i++)
            if (RtlCreateUserThread((HANDLE)-1, 0, 0, 0, 0, 0, (void *)thread_main, (void *)i, &th[i], cid) >= 0)
                created++;
        work();
        for (unsigned i = 0; i < 3; i++)
            if (th[i]) { NtWaitForSingleObject(th[i], 0, 0); NtClose(th[i]); }
        unsigned mine = fdiv_bits(0x3f800000u, 0x40400000u);          /* this thread: round to nearest */
        unsigned fp_ok = mine == 0x3eaaaaabu;
        for (unsigned i = 0; i < 3; i++) fp_ok &= thr_fp[i] == thr_want[i];
        if (created == 3 && cnt32 == 4u * NITER && cnt64 == 12ull * NITER && fp_ok) ok |= 512;
        else {
            failed |= 512;
            if (!diag) diag = 0x8000 | (created << 8) | ((cnt32 == 4u * NITER) << 2) | ((cnt64 == 12ull * NITER) << 1) |
                              fp_ok;
        }
    }
    /* Suspend a spinning thread, check and change its context, resume: 8 rounds, a new spinner each */
    {
        static ULONG ctx[0x1A0 / 4] __attribute__((aligned(8)));
        unsigned good = 1, d = 0;
        for (unsigned round = 0; good && round < 8; round++) {
            HANDLE h = 0;
            ULONG cid[2], cnt;
            spin_state[0] = spin_state[1] = 0;
            if (RtlCreateUserThread((HANDLE)-1, 0, 0, 0, 0, 0, (void *)a32_spin, (void *)spin_state, &h, cid) < 0) {
                good = 0; d = 1; break;
            }
            for (int w = 0; w < 400 && spin_state[0] < 1000; w++) { long long t = -10000; NtDelayExecution(0, &t); }
            unsigned started = spin_state[0] >= 1000;
            NTSTATUS s1 = NtSuspendThread(h, &cnt);
            for (unsigned i = 0; i < 0x1A0 / 4; i++) ctx[i] = 0;
            ctx[0] = 0x00200003;                                   /* CONTEXT_ARM | CONTROL | INTEGER */
            NTSTATUS s2 = NtGetContextThread(h, ctx);
            ULONG pc = ctx[16] & ~1u, r4 = ctx[5], mem = spin_state[0];
            unsigned pc_ok = pc >= ((ULONG)a32_spin_loop & ~1u) && pc < ((ULONG)a32_spin_end & ~1u);
            unsigned r4_ok = r4 == mem || r4 == mem + 1;          /* before or after its str */
            ctx[16] = (ULONG)spin_done | 1;                        /* Pc */
            ctx[1] = (ULONG)spin_state;                            /* r0 */
            NTSTATUS s3 = NtSetContextThread(h, ctx);
            NtResumeThread(h, &cnt);
            long long to = -30000000;                              /* 3 s */
            NTSTATUS sw = NtWaitForSingleObject(h, 0, &to);
            if (sw != 0) { NtTerminateThread(h, 1); NtWaitForSingleObject(h, 0, 0); }
            NtClose(h);
            unsigned done_ok = sw == 0 && spin_state[1] == 0x5EED0A32u;
            if (!started || s1 < 0 || s2 < 0 || s3 < 0 || !pc_ok || !r4_ok || !done_ok) {
                good = 0;
                d = ((round + 1) << 8) | (started << 7) | ((s1 >= 0) << 6) | ((s2 >= 0) << 5) | ((s3 >= 0) << 4) |
                    (pc_ok << 3) | (r4_ok << 2) | ((sw == 0) << 1) | done_ok;
            }
        }
        if (good) ok |= 1024;
        else { failed |= 1024; if (!diag) diag = 0x9000 | (d & 0xfff); }
    }
    /* ARMv8 VFP / NEON and half precision on the device's FPU (values from Unicorn ARMv8); diag = mismatch mask */
    {
        static const unsigned in[6] = { 0x40200000u, 0xc0200000u, 0x3c00c000u, 0x3eaaaaabu, 0x7fc00000u, 0x3f800000u };
        static const unsigned want[11] = { 0x40400000u, 0xc0400000u, 0xc0000000u, 0x00003555u, 0x3f800000u,
                                           0xfffffffdu, 0x40200000u, 0xc1004100u, 0xc0004000u, 0x20000010u, 0x43u };
        unsigned out[11], bad = 0;
        a32_v8(out, in);
        for (unsigned i = 0; i < 11; i++) if (out[i] != want[i]) bad |= 1u << i;
        if (!bad) ok |= 2048;
        else { failed |= 2048; if (!diag) diag = 0xB000 | bad; }
    }
    /* A32 state: integer, media, interworking both ways, CRC32, VFP, NEON and AES in ARM encodings (values from
     * Unicorn ARMv8); diag = mismatch mask */
    {
        static volatile unsigned ain[4] = { 0x12345678u, 5u, 0, 0x80000000u };
        static const unsigned want[20] = {
            0x123456c8u, 0x11u, 0, 0x091a2b3cu, 0x92345678u, 5u, 0xe6666667u, 29u, 0x1e6a2c48u, 0x7fu,
            0x68000010u, 0x1e6a2548u, 0x8001b058u, 0x9234567au, 0xa32a32a3u, 0x12345679u, 0xb9f7a8fcu, 0x41200000u,
            0x23456780u, 0x63636363u };
        unsigned out[20], bad = 0;
        ain[2] = (unsigned)a32_thumb_inc | 1u;
        ((void (*)(unsigned *, volatile unsigned *))((unsigned)a32_arm & ~1u))(out, ain);
        for (unsigned i = 0; i < 20; i++) if (out[i] != want[i]) bad |= 1u << i;
        if (!bad) ok |= 4096;
        else { failed |= 4096; if (!diag) diag = 0xC000 | (bad & 0xfff) | (bad >> 12 ? 0x1000 : 0); }
    }
    /* Faults in A32 state: UDF, a data abort, an ARMv8.1 instruction and SWP; the context must say ARM state
     * (Pc bit 0 and Cpsr.T clear) and NtContinue must go back to A32 code */
    {
        static const ULONG code[4] = { 0xC000001Du, 0xC0000005u, 0xC000001Du, 0xC000001Du };
        char *const fa[4] = { a32_af0, a32_af1, a32_af2, a32_af3 };
        void *vh = RtlAddVectoredExceptionHandler(1, (void *)veh);
        unsigned good = vh != 0;
        for (unsigned i = 0; good && i < 4; i++) {
            vh_skip = 4; vh_count = 0;
            unsigned r = ((unsigned (*)(unsigned))((unsigned)a32_afaults & ~1u))(i);
            unsigned c_ok = vh_code == code[i], a_ok = vh_addr == ((ULONG)fa[i] & ~1u);
            unsigned s_ok = !(vh_pc & 1) && !(vh_cpsr & 0x20);
            unsigned i_ok = i != 1 || (vh_info0 == 0 && vh_info1 == 0x10), r0_ok = r == 0x01234A32u;
            if (vh_count != 1 || !c_ok || !a_ok || !s_ok || !i_ok || !r0_ok) {
                if (!diag) diag = 0xD000 | ((i + 1) << 8) | ((vh_count & 3) << 6) | (c_ok << 4) | (a_ok << 3) | (s_ok << 2) |
                       (i_ok << 1) | r0_ok;
                good = 0;
            }
        }
        if (vh) RtlRemoveVectoredExceptionHandler(vh);
        if (good) ok |= 8192; else failed |= 8192;
    }

    char text[256], *t = text;
    const char *hdr = "a32hello: ARM32 code ran on the software WoW64 backend\r\n";
    while (*hdr) *t++ = *hdr++;
    t = hexa(t, "passed  ", ok);
    t = hexa(t, "failed  ", failed);
    t = hexa(t, "quot    ", q);
    t = hexa(t, "mul hi  ", (unsigned)(m >> 32));
    t = hexa(t, "vfp     ", (unsigned)(s * 1000.0));
    t = hexa(t, "sum     ", sum);

    HANDLE h = create(L"\\??\\C:\\Data\\a32hello.txt");
    if (h) {
        IO_STATUS_BLOCK io;
        NtWriteFile(h, 0, 0, 0, &io, text, (ULONG)(t - text), 0, 0);
        NtClose(h);
    }
    WCHAR name[64] = L"\\??\\C:\\Data\\A32-", *p = name + wlen(name);
    p = hex(p, ok); *p++ = L'-'; p = hex(p, failed); *p = 0;
    h = create(name);
    if (h) NtClose(h);
    /* the exit code is what the monitor sees: 0x32, or 0xA | failed (bits 0-11) << 16 | diag (16 bits); all 14 checks
     * passed: A32-00003FFF-00000000 */
    NtTerminateProcess((HANDLE)-1, failed ? 0xA0000000u | ((failed & 0xfff) << 16) | (diag & 0xffff) : 0x32);
}

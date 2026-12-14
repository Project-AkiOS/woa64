/*
 * shader_test.c: host test of Woa64GpuUmd's in-process shader compile (shader.c) with the contained compiler library
 * (w64gpucc built with stubs/w64gpucc_contain.h), natively on the Linux host.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * For every vertex and pixel shader blob of a directory (dwmcore's, extracted from the kit's dwmcore.dll), it does
 * what the runtime and the DLL do: the runtime hands the driver the token stream and D3D11_1DDIARG_SIGNATURE_ENTRY2
 * signatures (rebuilt here from the blob's own ISGN/OSGN: register, mask, system value, type; no names), the DLL
 * builds its container from those and compiles. Each must compile, and give the same Valhall code as the original
 * container compiled directly (the varyings are named differently, so the code may differ only where varying slots
 * are assigned: counted and reported, not failed). Timings and the process's peak memory are printed.
 * DIR --report-only: a set the compiler need not cover completely (failures listed, not failed).
 * Then robustness: corrupted token streams through the same path, with the compiler's fatal paths (abort, exit,
 * unreachable) caught as the DLL catches them, and SIGSEGV/SIGBUS/SIGFPE/SIGILL standing in for the hardware
 * exceptions the DLL's SEH catches. Nothing may end the process.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>

#include "w64umd.h"
#include "w64gpucc.h"
#include "w64dxbc.h"

static int gFail;
#define CHECK(c, ...) do { if (!(c)) { gFail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__);   \
                                        printf("\n"); } } while (0)

/* observe.c's lock (census.c's in the DLL) */
void w64u_lock(void) {}
void w64u_unlock(void) {}

/* the containment, as umd.c does it with SEH */
static sigjmp_buf gJump;
static volatile int gArmed, gFatalKind, gFatalLine, gSignal;
static const char *volatile gFatalFile;

void w64gpucc_fatal(const char *file, int line, int kind)
{
    gFatalFile = file;
    gFatalLine = line;
    gFatalKind = kind;
    if (gArmed) {
        siglongjmp(gJump, 1);
    }
    fprintf(stderr, "fatal outside a compile: %s:%d\n", file, line);
    _exit(3);
}

static void OnSignal(int Sig)
{
    if (gArmed) {
        gSignal = Sig;
        siglongjmp(gJump, 2);
    }
    signal(Sig, SIG_DFL);
    raise(Sig);
}

static int Contained(const W64U_JOB *Job, W64U_CRESULT *Out)
{
    int r;

    gFatalKind = gSignal = 0;
    r = sigsetjmp(gJump, 1);
    if (r == 0) {
        gArmed = 1;
        (void)w64u_compile(Job, Out);
        gArmed = 0;
        return 0;
    }
    gArmed = 0;
    memset(Out, 0, sizeof(*Out));
    if (r == 1) {
        Out->Status = W64UMD_C_FATAL;
        Out->Detail = (ULONG)gFatalLine;
        const char *b = strrchr(gFatalFile, '/');
        snprintf(Out->Message, sizeof(Out->Message), "%s at %s:%d",
                 gFatalKind == 1 ? "abort" : gFatalKind == 2 ? "exit" : "unreachable", b ? b + 1 : gFatalFile,
                 gFatalLine);
    } else {
        Out->Status = W64UMD_C_EXCEPTION;
        Out->Detail = (ULONG)gSignal;
        snprintf(Out->Message, sizeof(Out->Message), "signal %d", gSignal);
    }
    return 0;
}

static double Ms(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

/* the runtime's view of a blob: tokens and ENTRY2 signatures */
static W64U_JOB *JobOf(const void *Blob, size_t Size, char *Why, size_t WhySize)
{
    struct w64dxbc_container c;
    W64U_JOB *j;
    unsigned i;

    if (w64dxbc_parse(Blob, Size, &c, Why, WhySize) != 0) {
        return NULL;
    }
    if (c.code == NULL || (c.program_type != 0 && c.program_type != 1)) {
        snprintf(Why, WhySize, "not a VS/PS");
        return NULL;
    }
    if (c.isgn.count > W64U_SIG_MAX || c.osgn.count > W64U_SIG_MAX) {
        snprintf(Why, WhySize, "signature too large");
        return NULL;
    }
    j = calloc(1, offsetof(W64U_JOB, Code) + (size_t)c.num_tokens * 4);
    j->Stage = c.program_type;
    j->Tokens = c.num_tokens;
    memcpy(j->Code, c.code, (size_t)c.num_tokens * 4);
    j->Inputs = c.isgn.count;
    j->Outputs = c.osgn.count;
    for (i = 0; i < c.isgn.count + c.osgn.count; i++) {
        const struct w64dxbc_signature_element *e = i < c.isgn.count ? &c.isgn.elements[i] :
                                                                         &c.osgn.elements[i - c.isgn.count];
        W64D_SIGENTRY *d = i < c.isgn.count ? &j->In[i] : &j->Out[i - c.isgn.count];
        /* the runtime passes D3D10_SB_NAME values; pixel shader targets come as UNDEFINED (0) */
        d->SystemValue = e->system_value >= 64 ? 0 : e->system_value;
        d->Register = e->reg;
        d->Mask = e->mask;
        d->RegisterComponentType = e->component_type;
        d->MinPrecision = e->min_precision;
        d->Stream = 0;
    }
    return j;
}

static long PeakKb(void)
{
    struct rusage u;

    getrusage(RUSAGE_SELF, &u);
    return u.ru_maxrss;
}

int main(int argc, char **argv)
{
    const char *Dir = argc > 1 ? argv[1] : "/mnt/c/AkiWP/re/gpu/dxbc/blobs";
    int ReportOnly = argc > 2 && strcmp(argv[2], "--report-only") == 0;   /* a set the compiler need not cover */
    DIR *d = opendir(Dir);
    struct dirent *de;
    int Total = 0, Ok = 0, Same = 0, Skipped = 0, Fuzz = 0, FuzzStatus[12] = { 0 };
    double TimeMs = 0, MaxMs = 0, t0;
    long Kb0;
    unsigned Seed = 12345;
    struct sigaction sa;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = OnSignal;
    sa.sa_flags = SA_NODEFER;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
    if (d == NULL) {
        printf("no blob directory %s: skipped\n", Dir);
        return 0;
    }
    Kb0 = PeakKb();
    while ((de = readdir(d)) != NULL) {
        char Path[1024], Why[256], Err[256];
        FILE *f;
        long n;
        void *Blob, *Mine;
        W64U_JOB *j;
        W64U_CRESULT r;
        struct w64gpucc_dxbc_options Opt;
        struct w64gpucc_result Ref, Res;
        size_t MineSize;
        int k;

        if (strstr(de->d_name, ".dxbc") == NULL) {
            continue;
        }
        snprintf(Path, sizeof(Path), "%s/%s", Dir, de->d_name);
        f = fopen(Path, "rb");
        fseek(f, 0, SEEK_END);
        n = ftell(f);
        fseek(f, 0, SEEK_SET);
        Blob = malloc(n);
        if (fread(Blob, 1, n, f) != (size_t)n) {
            n = 0;
        }
        fclose(f);
        j = JobOf(Blob, n, Why, sizeof(Why));
        if (j == NULL) {
            Skipped++;
            free(Blob);
            continue;
        }
        Total++;
        t0 = Ms();
        Contained(j, &r);
        t0 = Ms() - t0;
        TimeMs += t0;
        if (t0 > MaxMs) {
            MaxMs = t0;
        }
        if (ReportOnly && r.Status != W64UMD_C_OK) {
            printf("  not compiled: %s: status %u %s\n", de->d_name, r.Status, r.Message);
        } else {
            CHECK(r.Status == W64UMD_C_OK, "%s: status %u %s", de->d_name, r.Status, r.Message);
        }
        Ok += r.Status == W64UMD_C_OK;

        /* against the original container */
        memset(&Opt, 0, sizeof(Opt));
        memset(&Ref, 0, sizeof(Ref));
        memset(&Res, 0, sizeof(Res));
        MineSize = w64u_container(j, NULL, 0);
        Mine = malloc(MineSize);
        CHECK(w64u_container(j, Mine, MineSize) == MineSize, "container size");
        if (w64gpucc_compile_dxbc(Blob, n, &Opt, &Ref, Err, sizeof(Err)) == 0 &&
            w64gpucc_compile_dxbc(Mine, MineSize, &Opt, &Res, Err, sizeof(Err)) == 0) {
            CHECK(Ref.info.instructions == r.Instructions && Ref.size == r.OutBytes &&
                  Ref.info.dxbc_instructions == r.DxbcInstructions, "%s: %u/%zu vs %u/%u", de->d_name,
                  Ref.info.instructions, Ref.size, r.Instructions, r.OutBytes);
            Same += Ref.size == Res.size && memcmp(Ref.code, Res.code, Ref.size) == 0;
            w64gpucc_free(&Ref);
            w64gpucc_free(&Res);
        }
        free(Mine);

        /* robustness: corrupted token streams (the version and length tokens kept, so the front end goes deep) */
        for (k = 0; k < 40 && j->Tokens > 4; k++) {
            W64U_JOB *m = malloc(offsetof(W64U_JOB, Code) + (size_t)j->Tokens * 4);
            ULONG e, Hits = 1 + (Seed = Seed * 1103515245 + 12345) % 4;
            memcpy(m, j, offsetof(W64U_JOB, Code) + (size_t)j->Tokens * 4);
            for (e = 0; e < Hits; e++) {
                ULONG At = 2 + (Seed = Seed * 1103515245 + 12345) % (j->Tokens - 2);
                Seed = Seed * 1103515245 + 12345;
                switch (Seed >> 29) {
                case 0: m->Code[At] ^= 1u << ((Seed >> 8) & 31); break;
                case 1: m->Code[At] = Seed; break;
                case 2: m->Code[At] = 0; break;
                case 3: m->Code[At] &= 0xFFFF; break;
                default: m->Code[At] ^= (Seed >> 4) & 0x7FF; break;
                }
            }
            Contained(m, &r);
            Fuzz++;
            FuzzStatus[r.Status < 12 ? r.Status : 11]++;
            if (r.Status == W64UMD_C_FATAL || r.Status == W64UMD_C_EXCEPTION) {
                static int Shown;
                if (Shown++ < 4) {
                    printf("  contained: %s (%s)\n", r.Message, de->d_name);
                }
            }
            free(m);
        }
        free(j);
        free(Blob);
    }
    closedir(d);
    printf("in-DLL compile path: %d of %d VS/PS compiled (%d skipped: libraries), %d byte-identical to the original "
           "container; %.1f ms in all, %.2f ms mean, %.2f ms slowest; peak RSS +%ld KiB\n", Ok, Total, Skipped, Same,
           TimeMs, Total ? TimeMs / Total : 0, MaxMs, PeakKb() - Kb0);
    printf("robustness: %d corrupted streams: ok %d, format %d, unsupported %d, internal %d, FATAL %d, EXCEPTION %d "
           "(all contained)\n", Fuzz, FuzzStatus[0], FuzzStatus[1], FuzzStatus[2], FuzzStatus[3], FuzzStatus[4],
           FuzzStatus[5]);
    CHECK(Total > 0, "no shaders");
    printf("shader test %s\n", gFail ? "FAILED" : "passed");
    return gFail != 0;
}

/*
 * Woa64GpuTest: a user-mode client of \\.\Woa64Gpu, for test images. A service of its own process (LocalSystem,
 * started at boot by the service control manager): it waits for the kept GPU, then compiles test shaders here, on the
 * phone, with Woa64GpuCompiler (w64gpucc) and runs them through IOCTL_W64GPU_COMPUTE:
 *   1. a store of a constant chosen at run time (so the code cannot have come from anywhere else);
 *   2. a store per invocation indexed by its global id, x * x + a constant, over 16 and then 256 workgroups;
 *   3. the driver's own hand-assembled shader;
 *   4. two clients (two handles), each with buffer objects of its own at the same GPU addresses: the shader, its
 *      descriptors and the command stream written here into them, submitted in turn (IOCTL_W64GPU_SUBMIT), each
 *      client's output read straight from its mapping; a job storing to an unmapped address ends as an access
 *      violation and the next jobs run; then a freed buffer's stream refused.
 * What came back goes to C:\Data\Users\Public\Documents\Woa64Gpu.log (Device Portal's file API reads PublicDocuments).
 * Then it stops.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <windows.h>
#include <winsvc.h>
#include <winternl.h>
#include <winioctl.h>
#include <stdio.h>
#include <string.h>
#include "w64gpucc.h"
#include "w64gpu.h"

NTSYSAPI NTSTATUS NTAPI NtDelayExecution(BOOLEAN, PLARGE_INTEGER);

static SERVICE_STATUS_HANDLE gService;
static FILE *gLog;
static WCHAR gName[] = L"Woa64GpuTest";
static UCHAR gIn[sizeof(W64GPU_COMPUTE) + W64GPU_SHADER_MOST + 8];
static UCHAR gOut[sizeof(W64GPU_RESULT) + 4096];

static void SleepMs(ULONG Ms)
{
    LARGE_INTEGER T;

    T.QuadPart = -10000LL * Ms;
    (void)NtDelayExecution(FALSE, &T);
}

static void Report(DWORD State)
{
    SERVICE_STATUS S;

    memset(&S, 0, sizeof(S));
    S.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    S.dwCurrentState = State;
    (void)SetServiceStatus(gService, &S);
}

static DWORD WINAPI Control(DWORD Code, DWORD Type, LPVOID Data, LPVOID Context)
{
    (void)Type;
    (void)Data;
    (void)Context;
    return Code == SERVICE_CONTROL_INTERROGATE ? NO_ERROR : ERROR_CALL_NOT_IMPLEMENTED;
}

/* a job: Code over Groups x 1 x 1 workgroups on a buffer of OutBytes (zeroed); the buffer's words in gOut after the
 * result. TRUE if the job ran. */
static BOOL Job(HANDLE Gpu, const char *What, const void *Code, ULONG CodeBytes, const struct w64gpucc_info *Info,
                ULONG Groups, ULONG OutBytes)
{
    W64GPU_COMPUTE *J = (W64GPU_COMPUTE *)gIn;
    W64GPU_RESULT *R = (W64GPU_RESULT *)gOut;
    IO_STATUS_BLOCK Io;
    NTSTATUS Status;

    if (CodeBytes > W64GPU_SHADER_MOST || OutBytes > sizeof(gOut) - sizeof(*R)) {
        fprintf(gLog, "%s: too big (%lu bytes of code)\n", What, CodeBytes);
        return FALSE;
    }
    memset(gIn, 0, sizeof(gIn));
    memset(gOut, 0, sizeof(gOut));
    J->Version = W64GPU_VERSION;
    J->ShaderBytes = CodeBytes;
    J->InBytes = 8;
    J->OutBytes = OutBytes;
    J->Groups[0] = Groups;
    J->Groups[1] = 1;
    J->Groups[2] = 1;
    J->TimeoutMs = 1000;
    if (Info != NULL) {
        J->Preload = (ULONG)(Info->preload >> 48);
        J->WorkRegisters = Info->work_reg_count;
    }
    memcpy(J + 1, Code, CodeBytes);
    Status = NtDeviceIoControlFile(Gpu, NULL, NULL, NULL, &Io, IOCTL_W64GPU_COMPUTE, gIn,
                                   sizeof(*J) + CodeBytes + 8, gOut, sizeof(*R) + OutBytes);
    fprintf(gLog, "%s: %lu bytes of code, preload %lx, %lu groups: status %08lx, job %08lx, %lu us, word 0 %08lx\n", What, CodeBytes,
            J->Preload, Groups, (ULONG)Status, (ULONG)R->Status, R->Microseconds, *(ULONG *)(R + 1));
    return NT_SUCCESS(Status) && R->Status == 0;
}

static ULONG64 gFaultAddress;

typedef struct _CLIENT {
    HANDLE Gpu;
    W64GPU_BO Code, Data;
} CLIENT;

#define DESC_OFF    0x000u      /* shader program, +0x40 local storage, +0x80 push constants */
#define STREAM_OFF  0x400u
#define OUT_OFF     0x1000u

static NTSTATUS Ioctl(HANDLE Gpu, ULONG Code, void *In, ULONG InBytes, void *Out, ULONG OutBytes)
{
    IO_STATUS_BLOCK Io;

    return NtDeviceIoControlFile(Gpu, NULL, NULL, NULL, &Io, Code, In, InBytes, Out, OutBytes);
}

static BOOL ClientMake(CLIENT *C, OBJECT_ATTRIBUTES *Oa, const char *Who)
{
    W64GPU_BO_CREATE Make;
    IO_STATUS_BLOCK Io;
    NTSTATUS S0, S1 = -1, S2 = -1;

    memset(C, 0, sizeof(*C));
    S0 = NtCreateFile(&C->Gpu, GENERIC_READ | GENERIC_WRITE | SYNCHRONIZE, Oa, &Io, NULL, 0, 0, FILE_OPEN,
                      FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
    if (NT_SUCCESS(S0)) {
        memset(&Make, 0, sizeof(Make));
        Make.Version = W64GPU_VERSION;
        Make.Bytes = 0x1000;
        Make.Flags = W64GPU_BO_EXECUTE;
        S1 = Ioctl(C->Gpu, IOCTL_W64GPU_BO_CREATE, &Make, sizeof(Make), &C->Code, sizeof(C->Code));
        Make.Bytes = 0x10000;
        Make.Flags = 0;
        S2 = Ioctl(C->Gpu, IOCTL_W64GPU_BO_CREATE, &Make, sizeof(Make), &C->Data, sizeof(C->Data));
    } else {
        C->Gpu = NULL;
    }
    fprintf(gLog, "client %s: open %08lx, code bo %08lx at gpu %llx, data bo %08lx at gpu %llx (%lu bytes)\n", Who,
            (ULONG)S0, (ULONG)S1, C->Code.GpuVa, (ULONG)S2, C->Data.GpuVa, C->Data.Bytes);
    return NT_SUCCESS(S0) && NT_SUCCESS(S1) && NT_SUCCESS(S2);
}

/* the client's job: its shader over Groups x 1 x 1 workgroups storing into its data buffer at OUT_OFF; everything
 * the GPU reads is written here. The job's status. */
static LONG ClientRun(CLIENT *C, const char *Who, const struct w64gpucc_result *Res, ULONG Groups, ULONG64 Where)
{
    UCHAR *Data = (UCHAR *)(ULONG_PTR)C->Data.UserVa;
    ULONG *D = (ULONG *)(Data + DESC_OFF);
    ULONG64 *Cmd = (ULONG64 *)(Data + STREAM_OFF);
    ULONG64 Spd = C->Data.GpuVa + DESC_OFF, Out = Where != 0 ? Where : C->Data.GpuVa + OUT_OFF;
    W64GPU_SUBMIT Submit;
    W64GPU_RESULT R;
    NTSTATUS Status;
    ULONG N = 0, i;

    memcpy((void *)(ULONG_PTR)C->Code.UserVa, Res->code, Res->size);
    memset(Data, 0, OUT_OFF + Groups * 4);
    D[0] = 8 | 1 << 4 | (Res->info.work_reg_count <= 32 ? 2u << 30 : 0);    /* shader program: compute */
    D[1] = (ULONG)(Res->info.preload >> 48);
    D[2] = (ULONG)C->Code.GpuVa;
    D[3] = (ULONG)(C->Code.GpuVa >> 32);
    D[0x40 / 4 + 1] = 31;                                           /* local storage: none */
    D[0x80 / 4] = (ULONG)Out;                                       /* push constant 0: where to store */
    D[0x80 / 4 + 1] = (ULONG)(Out >> 32);
    Cmd[N++] = 34ULL << 56 | 1;                                     /* REQ_RESOURCE compute */
    Cmd[N++] = 28ULL << 56 | 0ULL << 32 | 3;                        /* SB_SEL_ENDPOINT 3 */
    Cmd[N++] = 28ULL << 56 | 9ULL << 32 | 0x8;                      /* SB_MASK_WAIT 0x8 */
    Cmd[N++] = 28ULL << 56 | 1ULL << 32 | 0;                        /* SB_SEL_OTHER 0 */
    Cmd[N++] = 28ULL << 56 | 2ULL << 32 | 1;                        /* SB_SEL_DEFERRED 1 */
    Cmd[N++] = 28ULL << 56 | 8ULL << 32 | 0xf0;                     /* SB_MASK_STREAM 0xf0 */
    Cmd[N++] = 2ULL << 56 | 62ULL << 48 | 0;                        /* iteration trace ids */
    Cmd[N++] = 2ULL << 56 | 63ULL << 48 | 0;
    Cmd[N++] = 1ULL << 56 | 16ULL << 48 | Spd;                      /* r16:r17 the shader program */
    Cmd[N++] = 1ULL << 56 | 24ULL << 48 | (Spd + 0x40);             /* r24:r25 the local storage */
    Cmd[N++] = 1ULL << 56 | 8ULL << 48 | (Spd + 0x80);              /* r8:r9 the push constants ... */
    Cmd[N++] = 2ULL << 56 | 9ULL << 48 | (ULONG)((Spd + 0x80) >> 32) | 1u << 24;    /* ... one of them */
    Cmd[N++] = 1ULL << 56 | 0ULL << 48 | 0;                         /* r0:r1 no resource table */
    Cmd[N++] = 2ULL << 56 | 32ULL << 48 | 0;                        /* global attribute offset */
    Cmd[N++] = 2ULL << 56 | 33ULL << 48 | 0;                        /* workgroup size 1x1x1 */
    for (i = 34; i <= 36; i++) {
        Cmd[N++] = 2ULL << 56 | (ULONG64)i << 48 | 0;               /* job offset */
    }
    Cmd[N++] = 2ULL << 56 | 37ULL << 48 | Groups;                   /* job size */
    Cmd[N++] = 2ULL << 56 | 38ULL << 48 | 1;
    Cmd[N++] = 2ULL << 56 | 39ULL << 48 | 1;
    Cmd[N++] = 4ULL << 56 | 1;                                      /* RUN_COMPUTE */
    Cmd[N++] = 3ULL << 56 | 0xffffULL << 16;                        /* WAIT on every scoreboard */
    memset(&Submit, 0, sizeof(Submit));
    memset(&R, 0, sizeof(R));
    Submit.Version = W64GPU_VERSION;
    Submit.StreamVa = C->Data.GpuVa + STREAM_OFF;
    Submit.StreamBytes = N * 8;
    Submit.TimeoutMs = 1000;
    Status = Ioctl(C->Gpu, IOCTL_W64GPU_SUBMIT, &Submit, sizeof(Submit), &R, sizeof(R));
    fprintf(gLog, "client %s: submit %lu instructions, %lu groups: status %08lx, job %08lx, %lu us\n", Who, N, Groups,
            (ULONG)Status, (ULONG)R.Status, R.Microseconds);
    if (R.Status != 0 || R.Fault != 0) {
        fprintf(gLog, "  fault %08lx at gpu %llx\n", R.Fault, R.FaultAddress);
    }
    gFaultAddress = R.FaultAddress;
    return NT_SUCCESS(Status) ? R.Status : (LONG)Status;
}

static ULONG ClientWrong(const CLIENT *C, ULONG Groups, ULONG Value)
{
    const ULONG *Words = (const ULONG *)((const UCHAR *)(ULONG_PTR)C->Data.UserVa + OUT_OFF);
    ULONG i, Bad = 0;

    for (i = 0; i < Groups; i++) {
        Bad += Words[i] != i * i + Value;
    }
    return Bad;
}

/* 4: two clients, the same GPU addresses, different pages behind them */
static ULONG TestClients(OBJECT_ATTRIBUTES *Oa, ULONG Value)
{
    struct w64gpucc_result ResA, ResB;
    CLIENT A, B;
    W64GPU_BO_FREE Free;
    ULONG Passed = 0, Round, BadA, BadB;
    LONG Sa, Sb;
    BOOL Ok;

    Ok = ClientMake(&A, Oa, "a");
    Ok = ClientMake(&B, Oa, "b") && Ok;
    if (Ok && w64gpucc_test_shader(1, Value + 0xa00, &ResA) == 0) {
        if (w64gpucc_test_shader(1, Value + 0xb00, &ResB) == 0) {
            Passed = 0x30;
            for (Round = 0; Round < 3; Round++) {
                ULONG Groups = 64u << (2 * Round);      /* 64, 256, 1024 */

                Sa = ClientRun(&A, "a", &ResA, Groups, 0);
                Sb = ClientRun(&B, "b", &ResB, Groups, 0);
                BadA = ClientWrong(&A, Groups, Value + 0xa00);  /* (after b's job: a's pages untouched by it) */
                BadB = ClientWrong(&B, Groups, Value + 0xb00);
                fprintf(gLog, "  round %lu: a %lu wrong, b %lu wrong of %lu\n", Round, BadA, BadB, Groups);
                if (Sa != 0 || BadA != 0) {
                    Passed &= ~0x10u;
                }
                if (Sb != 0 || BadB != 0) {
                    Passed &= ~0x20u;
                }
            }
            /* a's shader storing where nothing is mapped: the job ends as an access violation naming the address,
             * and both clients' buffers serve the next jobs as before */
            {
                ULONG64 Nowhere = A.Data.GpuVa + 0x40000000;

                Sa = ClientRun(&A, "a (faulting)", &ResA, 4, Nowhere);
                BadA = Sa == (LONG)0xc0000005 && gFaultAddress >= Nowhere && gFaultAddress < Nowhere + 16;
                Sa = ClientRun(&A, "a", &ResA, 256, 0);
                Sb = ClientRun(&B, "b", &ResB, 256, 0);
                if (BadA && Sa == 0 && Sb == 0 && ClientWrong(&A, 256, Value + 0xa00) == 0 &&
                    ClientWrong(&B, 256, Value + 0xb00) == 0) {
                    Passed |= 0x80;
                }
            }
            /* a's data buffer freed: its stream is no longer a's to submit; b still runs */
            Free.GpuVa = A.Data.GpuVa;
            Sa = (LONG)Ioctl(A.Gpu, IOCTL_W64GPU_BO_FREE, &Free, sizeof(Free), NULL, 0);
            {
                W64GPU_SUBMIT Submit;
                W64GPU_RESULT R;

                memset(&Submit, 0, sizeof(Submit));
                Submit.Version = W64GPU_VERSION;
                Submit.StreamVa = A.Data.GpuVa + STREAM_OFF;
                Submit.StreamBytes = 64;
                Submit.TimeoutMs = 1000;
                Sb = (LONG)Ioctl(A.Gpu, IOCTL_W64GPU_SUBMIT, &Submit, sizeof(Submit), &R, sizeof(R));
            }
            fprintf(gLog, "free a's data bo: %08lx; its stream submitted after: %08lx\n", (ULONG)Sa, (ULONG)Sb);
            if (Sa == 0 && Sb == (LONG)0xc000000d && ClientRun(&B, "b", &ResB, 16, 0) == 0 &&
                ClientWrong(&B, 16, Value + 0xb00) == 0) {
                Passed |= 0x40;
            }
            w64gpucc_free(&ResB);
        }
        w64gpucc_free(&ResA);
    }
    if (A.Gpu != NULL) {
        NtClose(A.Gpu);
    }
    if (B.Gpu != NULL) {
        NtClose(B.Gpu);
    }
    return Passed;
}

static void Test(void)
{
    /* the driver's own shader (Mesa's Valhall assembler): stores 0x600df00d at the data buffer's start */
    static const UCHAR Shader[32] = {
        0x80, 0x00, 0x00, 0x00, 0x00, 0xc2, 0x91, 0x00, 0x81, 0x00, 0x00, 0x00, 0x00, 0xc3, 0x91, 0x00,
        0xc0, 0x0d, 0xf0, 0x0d, 0x60, 0xc0, 0x10, 0x01, 0x42, 0x00, 0x00, 0x18, 0x02, 0x40, 0x61, 0x78,
    };
    const ULONG *Words = (const ULONG *)(gOut + sizeof(W64GPU_RESULT));
    struct w64gpucc_result Res;
    W64GPU_INFO Info;
    IO_STATUS_BLOCK Io;
    UNICODE_STRING Name;
    OBJECT_ATTRIBUTES Oa;
    LARGE_INTEGER T0, T1, Freq;
    NTSTATUS Status = 0;
    HANDLE Gpu = NULL;
    ULONG Try, Value, i, Bad, Passed = 0, Groups;

    memset(&Info, 0, sizeof(Info));
    RtlInitUnicodeString(&Name, L"\\??\\Woa64Gpu");
    InitializeObjectAttributes(&Oa, &Name, OBJ_CASE_INSENSITIVE, NULL, NULL);
    /* the driver's run takes its time after boot (the firmware is read from Android's vendor partition) */
    for (Try = 0; Try < 90; Try++) {
        if (Gpu == NULL) {
            Status = NtCreateFile(&Gpu, GENERIC_READ | GENERIC_WRITE | SYNCHRONIZE, &Oa, &Io, NULL, 0, 0, FILE_OPEN,
                                  FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
            if (!NT_SUCCESS(Status)) {
                Gpu = NULL;
            }
        }
        if (Gpu != NULL) {
            Status = NtDeviceIoControlFile(Gpu, NULL, NULL, NULL, &Io, IOCTL_W64GPU_INFO, NULL, 0, &Info, sizeof(Info));
            if (NT_SUCCESS(Status) && Info.Ready) {
                break;
            }
        }
        SleepMs(2000);
    }
    fprintf(gLog, "open: %lu tries, status %08lx, gpu id %08lx, glb %08lx, jobs %lu, restarts %lu\n", Try, (ULONG)Status,
            Info.GpuId, Info.GlbVersion, Info.Jobs, Info.Restarts);
    if (Gpu == NULL || !NT_SUCCESS(Status) || !Info.Ready) {
        return;
    }
    QueryPerformanceFrequency(&Freq);
    QueryPerformanceCounter(&T0);
    Value = 0xc0de0000u | (T0.LowPart & 0xffff);    /* (a constant no shader built elsewhere could hold) */
    if (w64gpucc_init() != 0) {
        fprintf(gLog, "w64gpucc_init failed\n");
        NtClose(Gpu);
        return;
    }

    /* 1: a constant store, compiled here */
    QueryPerformanceCounter(&T0);
    i = (ULONG)w64gpucc_test_shader(0, Value, &Res);
    QueryPerformanceCounter(&T1);
    fprintf(gLog, "compile 1: result %lu, %lu us\n", i, (ULONG)((T1.QuadPart - T0.QuadPart) * 1000000 / Freq.QuadPart));
    if (i == 0) {
        w64gpucc_disassemble(gLog, Res.code, Res.size);
        if (Job(Gpu, "job 1 (constant)", Res.code, (ULONG)Res.size, &Res.info, 1, 16) && Words[0] == Value) {
            Passed |= 1;
        }
        fprintf(gLog, "  expected %08lx\n", Value);
        w64gpucc_free(&Res);
    }

    /* 2: a store per invocation, compiled here: 16 and 256 workgroups */
    QueryPerformanceCounter(&T0);
    i = (ULONG)w64gpucc_test_shader(1, Value, &Res);
    QueryPerformanceCounter(&T1);
    fprintf(gLog, "compile 2: result %lu, %lu us\n", i, (ULONG)((T1.QuadPart - T0.QuadPart) * 1000000 / Freq.QuadPart));
    if (i == 0) {
        w64gpucc_disassemble(gLog, Res.code, Res.size);
        for (Groups = 16; Groups <= 256; Groups *= 16) {
            Bad = Groups;
            if (Job(Gpu, "job 2 (indexed)", Res.code, (ULONG)Res.size, &Res.info, Groups, Groups * 4)) {
                for (Bad = 0, i = 0; i < Groups; i++) {
                    Bad += Words[i] != i * i + Value;
                }
            }
            fprintf(gLog, "  %lu of %lu words wrong; words 1..3 %08lx %08lx %08lx\n", Bad, Groups, Words[1], Words[2],
                    Words[3]);
            if (Bad == 0) {
                Passed |= Groups == 16 ? 2 : 4;
            }
        }
        w64gpucc_free(&Res);
    }
    Passed |= TestClients(&Oa, Value);
    w64gpucc_finish();

    /* 3: the hand-assembled shader (the driver's own regions again, after the clients') */
    if (Job(Gpu, "job 3 (hand-assembled)", Shader, sizeof(Shader), NULL, 1, 16) && Words[0] == 0x600df00d) {
        Passed |= 8;
    }
    fprintf(gLog, "passed: %lx of ff\n", Passed);

    /* the verdict where the monitor's trace has it too: a last job whose word is 0x7e570000 | Passed (the driver
     * traces a user-mode job's first word) */
    if (w64gpucc_init() == 0) {
        if (w64gpucc_test_shader(0, 0x7e570000u | Passed, &Res) == 0) {
            (void)Job(Gpu, "verdict", Res.code, (ULONG)Res.size, &Res.info, 1, 16);
            w64gpucc_free(&Res);
        }
        w64gpucc_finish();
    }
    NtClose(Gpu);
}

static VOID WINAPI ServiceMain(DWORD Argc, LPWSTR *Argv)
{
    (void)Argc;
    (void)Argv;
    gService = RegisterServiceCtrlHandlerExW(gName, Control, NULL);
    if (gService == NULL) {
        return;
    }
    Report(SERVICE_RUNNING);
    gLog = fopen("C:\\Data\\Users\\Public\\Documents\\Woa64Gpu.log", "w");
    if (gLog == NULL) {
        gLog = fopen("NUL", "w");
    }
    if (gLog != NULL) {
        fprintf(gLog, "Woa64GpuTest\n");
        Test();
        fclose(gLog);
    }
    Report(SERVICE_STOPPED);
}

int main(void)
{
    static SERVICE_TABLE_ENTRYW Table[] = { { gName, ServiceMain }, { NULL, NULL } };

    (void)StartServiceCtrlDispatcherW(Table);
    return 0;
}

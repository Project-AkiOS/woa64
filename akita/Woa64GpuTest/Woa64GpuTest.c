/*
 * Woa64GpuTest: a user-mode client of \\.\Woa64Gpu, for test images. A service of its own process (LocalSystem,
 * started at boot by the service control manager): it waits for the kept GPU, then compiles test shaders here, on the
 * phone, with Woa64GpuCompiler (w64gpucc) and runs them through IOCTL_W64GPU_COMPUTE:
 *   1. a store of a constant chosen at run time (so the code cannot have come from anywhere else);
 *   2. a store per invocation indexed by its global id, x * x + a constant, over 16 and then 256 workgroups;
 *   3. the driver's own hand-assembled shader.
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
    w64gpucc_finish();

    /* 3: the hand-assembled shader */
    if (Job(Gpu, "job 3 (hand-assembled)", Shader, sizeof(Shader), NULL, 1, 16) && Words[0] == 0x600df00d) {
        Passed |= 8;
    }
    fprintf(gLog, "passed: %lx of f\n", Passed);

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

/*
 * shader.c: the in-process compile of a runtime shader for the Mali (stage 2, observe only: the result is reported,
 * never used). The runtime gives a driver the shader's token stream and its input/output signatures as
 * D3D11_1DDIARG_SIGNATURE_ENTRY2 arrays, not the DXBC container the application compiled; our compiler
 * (w64gpucc, ..\compiler) takes a container. So one is built here: ISG1, OSG1 and SHEX chunks around the tokens.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * The runtime's signature entries carry no semantic names: after linking, the runtime matches a vertex shader's
 * outputs to a pixel shader's inputs by register and component. The container therefore names every element
 * without a system value "W64R" with semantic index 4 * register + first component, which pairs exactly the elements
 * the runtime pairs (the compiler links varyings by name and index). System values keep their number
 * (D3D10_SB_NAME, the same values as D3D_NAME below 64); pixel shader outputs without one are render targets
 * (SV_Target, register = target).
 *
 * Runs on the compile thread only (observe.c, w64u_worker), one job at a time; the platform contains it (umd.c).
 */
#include <stdlib.h>
#include <string.h>

#include "w64umd.h"
#include "w64gpucc.h"
#include "w64dxbc.h"

#define ELEMENT_BYTES   32u                 /* ISG1/OSG1: stream, name, index, system value, type, register,
                                               mask, rw mask, 2 pad, min precision */

static void Put32(unsigned char *p, ULONG v)
{
    p[0] = (unsigned char)v;
    p[1] = (unsigned char)(v >> 8);
    p[2] = (unsigned char)(v >> 16);
    p[3] = (unsigned char)(v >> 24);
}

static ULONG FirstComponent(ULONG Mask)
{
    ULONG c;

    for (c = 0; c < 4 && !(Mask & (1u << c)); c++) {
    }
    return c == 4 ? 0 : c;
}

/* bytes of a signature chunk's body for N elements */
static size_t SigBytes(ULONG N)
{
    /* header (count, offset), elements, then the three names "W64R", "SV_Target", "SV" (each padded to 4) */
    return 8 + (size_t)N * ELEMENT_BYTES + 8 + 12 + 4;
}

static void Signature(unsigned char *d, const W64D_SIGENTRY *E, ULONG N, int PsOutputs, int Inputs)
{
    const ULONG Names = 8 + N * ELEMENT_BYTES;      /* offsets are from the chunk body's start */
    const ULONG NameW64R = Names, NameTarget = Names + 8, NameSv = Names + 20;
    ULONG i;

    Put32(d, N);
    Put32(d + 4, 8);
    for (i = 0; i < N; i++) {
        unsigned char *e = d + 8 + i * ELEMENT_BYTES;
        ULONG Sv = E[i].SystemValue, Name, Index;
        memset(e, 0, ELEMENT_BYTES);
        if (Sv != 0 && Sv < 64) {
            Name = NameSv;
            Index = 0;
        } else if (PsOutputs) {
            Name = NameTarget;
            Index = E[i].Register;
            Sv = 64;                                    /* D3D_NAME_TARGET */
        } else {
            Name = NameW64R;
            Index = 4 * E[i].Register + FirstComponent(E[i].Mask);
            Sv = 0;
        }
        Put32(e + 0, E[i].Stream);
        Put32(e + 4, Name);
        Put32(e + 8, Index);
        Put32(e + 12, Sv);
        Put32(e + 16, E[i].RegisterComponentType);
        Put32(e + 20, E[i].Register);
        e[24] = E[i].Mask;
        e[25] = Inputs ? E[i].Mask : 0;                 /* read mask (inputs) / never-written mask (outputs) */
        Put32(e + 28, E[i].MinPrecision);
    }
    memcpy(d + NameW64R, "W64R\0\0\0\0", 8);
    memcpy(d + NameTarget, "SV_Target\0\0\0", 12);
    memcpy(d + NameSv, "SV\0\0", 4);
}

size_t w64u_container(const W64U_JOB *Job, void *Buffer, size_t Size)
{
    unsigned char *p = (unsigned char *)Buffer;
    size_t In = SigBytes(Job->Inputs), Out = SigBytes(Job->Outputs), Code = (size_t)Job->Tokens * 4;
    size_t Header = 32 + 3 * 4, Total = Header + 8 + In + 8 + Out + 8 + Code, At;

    if (Buffer == NULL) {
        return Total;
    }
    if (Size < Total || Job->Tokens < 2) {
        return 0;
    }
    memset(p, 0, Header);
    memcpy(p, "DXBC", 4);                               /* checksum (bytes 4..19) left zero: not checked */
    Put32(p + 20, 1);
    Put32(p + 24, (ULONG)Total);
    Put32(p + 28, 3);
    At = Header;
    Put32(p + 32, (ULONG)At);
    memcpy(p + At, "ISG1", 4);
    Put32(p + At + 4, (ULONG)In);
    Signature(p + At + 8, Job->In, Job->Inputs, 0, 1);
    At += 8 + In;
    Put32(p + 36, (ULONG)At);
    memcpy(p + At, "OSG1", 4);
    Put32(p + At + 4, (ULONG)Out);
    Signature(p + At + 8, Job->Out, Job->Outputs, Job->Stage == 0, 0);
    At += 8 + Out;
    Put32(p + 40, (ULONG)At);
    memcpy(p + At, "SHEX", 4);
    Put32(p + At + 4, (ULONG)Code);
    memcpy(p + At + 8, Job->Code, Code);
    return Total;
}

static ULONG MessageHash(const char *m)
{
    ULONG h = 2166136261u;

    while (*m) {
        h = (h ^ (unsigned char)*m++) * 16777619u;
    }
    return h;
}

static int gInit;                                       /* 1 ready, -1 failed */

/* the compiler, set up once (on the compile thread): 0 when it is ready */
int w64u_cc_ready(void)
{
    if (gInit == 0) {
        gInit = w64gpucc_init() == 0 ? 1 : -1;
    }
    return gInit > 0 ? 0 : -1;
}

int w64u_compile(const W64U_JOB *Job, W64U_CRESULT *Out)
{
    struct w64gpucc_dxbc_options Options;
    struct w64gpucc_result Res;
    size_t Size = w64u_container(Job, NULL, 0);
    void *Blob;
    char Error[160];
    int Ret;

    memset(Out, 0, sizeof(*Out));
    if (w64u_cc_ready() != 0) {
        Out->Status = W64UMD_C_INIT;
        return 0;
    }
    Blob = malloc(Size);
    if (Blob == NULL) {
        Out->Status = W64UMD_C_NO_MEMORY;
        return 0;
    }
    Size = w64u_container(Job, Blob, Size);
    memset(&Options, 0, sizeof(Options));
    memset(&Res, 0, sizeof(Res));
    Error[0] = 0;
    Ret = Size != 0 ? w64gpucc_compile_dxbc(Blob, Size, &Options, &Res, Error, sizeof(Error)) : W64DXBC_ERROR_FORMAT;
    free(Blob);
    switch (Ret) {
    case 0:
        Out->Status = W64UMD_C_OK;
        break;
    case W64DXBC_ERROR_FORMAT:
        Out->Status = W64UMD_C_FORMAT;
        break;
    case W64DXBC_ERROR_UNSUPPORTED:
        Out->Status = W64UMD_C_UNSUPPORTED;
        break;
    default:
        Out->Status = W64UMD_C_INTERNAL;
        break;
    }
    if (Ret == 0) {
        Out->OutBytes = (ULONG)Res.size;
        Out->Instructions = Res.info.instructions;
        Out->DxbcInstructions = Res.info.dxbc_instructions;
        Out->WorkRegs = Res.info.work_reg_count;
        Out->TlsBytes = Res.info.tls_size;
        w64gpucc_free(&Res);
    } else {
        Error[sizeof(Error) - 1] = 0;
        Out->Detail = MessageHash(Error);
        memcpy(Out->Message, Error, sizeof(Out->Message) - 1);
        Out->Message[sizeof(Out->Message) - 1] = 0;
    }
    return 0;
}

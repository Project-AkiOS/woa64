/*
 * w64gpu.h: Woa64Gpu's private interface, \\.\Woa64Gpu (SYSTEM and administrators only).
 *
 * The GPU is kept on after its bring-up (Parameters\Keep = 1) with one command stream group whose address space holds
 * only a ring, a code region, a descriptor page and a data buffer: a caller's shader runs there and sees nothing else
 * of the GPU (the firmware's own memory is in address space 0).
 *
 *   IOCTL_W64GPU_INFO      out: W64GPU_INFO
 *   IOCTL_W64GPU_COMPUTE   in:  W64GPU_COMPUTE, then ShaderBytes of Valhall code, then PushQwords push constants, then
 *                               InBytes for the data buffer; out: W64GPU_RESULT, then OutBytes of the data buffer after
 *                               the job. Push constant 0 is the data buffer's GPU address (the caller's start at 1).
 *                               The job: Groups[0..2] workgroups of one invocation each; done when the queue stored
 *                               its sequence number after a wait on every scoreboard.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#pragma once

#define W64GPU_DEVICE_TYPE      0x8a41u
#define IOCTL_W64GPU_INFO       CTL_CODE(W64GPU_DEVICE_TYPE, 0x800, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_W64GPU_COMPUTE    CTL_CODE(W64GPU_DEVICE_TYPE, 0x801, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

#define W64GPU_VERSION          2u
#define W64GPU_SHADER_MOST      0x4000u         /* bytes of code */
#define W64GPU_PUSH_MOST        15u             /* the caller's push constants (64-bit) after the buffer's address */
#define W64GPU_DATA_MOST        0x10000u        /* the data buffer */
#define W64GPU_GROUPS_MOST      0x10000u        /* workgroups along each axis */

typedef struct _W64GPU_INFO {
    ULONG Version;              /* W64GPU_VERSION */
    ULONG GpuId, CsfId, GlbVersion;
    ULONG64 ShaderPresent;
    ULONG Ready;                /* 1: jobs can be given */
    ULONG Jobs;                 /* given so far */
    ULONG Restarts;             /* the GPU brought up again after a job that did not finish */
    ULONG Reserved;
} W64GPU_INFO;

typedef struct _W64GPU_COMPUTE {
    ULONG Version;              /* W64GPU_VERSION */
    ULONG ShaderBytes, PushQwords, InBytes, OutBytes;
    ULONG Groups[3];
    ULONG TimeoutMs;            /* 1..5000 */
    ULONG Preload;              /* the registers r48..r63 the shader wants preloaded, bit n for r(48 + n): the
                                 * compiler's preload mask >> 48 (r60..r62: the global invocation id) */
    ULONG WorkRegisters;        /* registers the shader uses: 32 or fewer, or up to 64 (0: 64) */
} W64GPU_COMPUTE;

typedef struct _W64GPU_RESULT {
    LONG Status;                /* NTSTATUS of the job: 0, or STATUS_IO_TIMEOUT (the GPU was then restarted; INFO's Ready says if it is back) */
    ULONG Sequence;             /* the job's number */
    ULONG Microseconds;         /* from the doorbell to the sequence number seen */
    ULONG Extract;              /* how far the queue had read */
} W64GPU_RESULT;

/*
 * w64gpu.h: Woa64Gpu's private interface, \\.\Woa64Gpu (SYSTEM and administrators only).
 *
 * The GPU is kept on after its bring-up (Parameters\Keep = 1) with one command stream group whose address space holds
 * only a ring, a code region, a descriptor page and a data buffer: a caller's shader runs there and sees nothing else
 * of the GPU (the firmware's own memory is in address space 0).
 *
 * Every open handle is a client with a GPU address space of its own above W64GPU_CLIENT_VA (the driver's ring and
 * sync object are below it, shared): buffer objects are made in it and mapped into the caller's process, and a job is
 * a command stream the caller wrote into one of them (it sets up its own resources, scoreboards and registers; the
 * driver calls it from its ring, then flushes the GPU's caches and counts the job done). Closing the handle frees all.
 *
 *   IOCTL_W64GPU_BO_CREATE in:  W64GPU_BO_CREATE; out: W64GPU_BO (zeroed pages, write-combined for the caller)
 *   IOCTL_W64GPU_BO_FREE   in:  W64GPU_BO_FREE
 *   IOCTL_W64GPU_SUBMIT    in:  W64GPU_SUBMIT; out: W64GPU_RESULT
 *   IOCTL_W64GPU_HEAP      in:  W64GPU_HEAP_CREATE; out: W64GPU_HEAP. The client's tiler heap (one): a zeroed context
 *                               page the firmware keeps its state in and chunks in a list (each chunk's first word
 *                               the next one's address | its size >> 12, the last 0), in the client's address space
 *                               but not in its process. It lives until the handle closes. A pass that runs
 *                               out of chunks is given one more, up to W64GPU_HEAP_CHUNKS_MOST (then it ends as a
 *                               timeout).
 *
 * The first interface, kept (a job in the driver's own regions, copied in and out):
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

#define IOCTL_W64GPU_BO_CREATE  CTL_CODE(W64GPU_DEVICE_TYPE, 0x802, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_W64GPU_BO_FREE    CTL_CODE(W64GPU_DEVICE_TYPE, 0x803, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_W64GPU_SUBMIT     CTL_CODE(W64GPU_DEVICE_TYPE, 0x804, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

#define IOCTL_W64GPU_HEAP       CTL_CODE(W64GPU_DEVICE_TYPE, 0x805, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

#define W64GPU_VERSION          6u
#define W64GPU_HEAP_CHUNKS_MOST 16u
#define W64GPU_CLIENT_VA        0x100000000ULL  /* a client's buffer objects are at and above this GPU address */
#define W64GPU_BO_MOST          0x1000000u      /* bytes of one buffer object */
#define W64GPU_BOS_MOST         64u             /* buffer objects of a client */
#define W64GPU_CLIENT_MOST      0x8000000u      /* bytes of all of a client's buffer objects (a replay job of
                                                   the display driver: two targets and two copies of a surface) */
#define W64GPU_BO_EXECUTE       1u              /* shader code: the GPU executes it and cannot write it */
#define W64GPU_STREAM_MOST      0x10000u        /* bytes of a submitted command stream */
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
    ULONG TilerFeatures;        /* the TILER_FEATURES register (bits 8-11: hierarchy levels) */
    ULONG HeapGrows;            /* chunks given to tiler heaps that ran out during a pass */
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

typedef struct _W64GPU_BO_CREATE {
    ULONG Version;              /* W64GPU_VERSION */
    ULONG Bytes;                /* rounded up to pages */
    ULONG Flags;                /* W64GPU_BO_EXECUTE */
    ULONG Reserved;
} W64GPU_BO_CREATE;

typedef struct _W64GPU_BO {
    ULONG64 GpuVa;              /* in the client's GPU address space; also the buffer object's name */
    ULONG64 UserVa;             /* in the caller's process (read/write, never executable) */
    ULONG Bytes;
    ULONG Reserved;
} W64GPU_BO;

typedef struct _W64GPU_BO_FREE {
    ULONG64 GpuVa;
} W64GPU_BO_FREE;

typedef struct _W64GPU_HEAP_CREATE {
    ULONG Version;              /* W64GPU_VERSION */
    ULONG ChunkBytes;           /* a power of two, 0x20000..0x200000 */
    ULONG Chunks;               /* 1..W64GPU_HEAP_CHUNKS_MOST */
    ULONG Reserved;
} W64GPU_HEAP_CREATE;

typedef struct _W64GPU_HEAP {
    ULONG64 ContextVa;          /* the heap context */
    ULONG64 FirstChunkVa;       /* the head of the chunk list */
    ULONG ChunkBytes, Chunks;
} W64GPU_HEAP;

typedef struct _W64GPU_SUBMIT {
    ULONG Version;              /* W64GPU_VERSION */
    ULONG StreamBytes;          /* whole 64-bit instructions */
    ULONG64 StreamVa;           /* inside one of the client's buffer objects */
    ULONG TimeoutMs;            /* 1..5000 */
    ULONG Reserved;
} W64GPU_SUBMIT;

typedef struct _W64GPU_RESULT {
    LONG Status;                /* NTSTATUS of the job: 0; STATUS_ACCESS_VIOLATION (it touched an address not mapped,
                                 * or against its mapping: Fault, FaultAddress); STATUS_ILLEGAL_INSTRUCTION (the
                                 * command stream stopped with a fatal error: Fault is the queue's CS_FATAL);
                                 * STATUS_IO_TIMEOUT. After any of the three the GPU was restarted (INFO's Ready says
                                 * if it is back); buffer objects stay as they were */
    ULONG Sequence;             /* the job's number */
    ULONG Microseconds;         /* from the doorbell to the sequence number seen */
    ULONG Extract;              /* how far the queue had read */
    ULONG Fault;                /* the address space's fault status, or the queue's fatal word; with Status 0, the
                                 * queue's (non-fatal) fault word if the job changed it */
    ULONG Reserved;
    ULONG64 FaultAddress;
} W64GPU_RESULT;

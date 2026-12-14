/*
 * w64rj.h: a replay job, what Woa64GpuUmd.dll builds and the miniport (Woa64Display) runs on the Mali through
 * Woa64Gpu's kernel interface (stage 3 step A). Self-contained: the GPU buffers it needs, what goes into them, where
 * their GPU addresses must be written once they exist, and the command stream to run. The miniport knows nothing of
 * descriptors or draws: it makes the buffers, copies, fills, relocates, submits, reads the target back.
 *
 *   W64RJ_HEADER
 *   W64RJ_BUFFER [Buffers]      each one GPU buffer object (zeroed pages; EXECUTE: code)
 *   W64RJ_RELOC  [Relocs]       a bit field of a 64-bit word := (address of Target + Addend) >> Shift
 *   W64RJ_RECORD ...            Records of them, each followed by its data (DATA: Bytes, padded to 8)
 *
 * Crc32 (zlib's) covers everything after the header. Sent from the UMD in pieces (W64UMD_REPLAY escapes,
 * w64umd_esc.h). Shared by the UMD, the miniport and the host tests: Windows integer types only.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef W64RJ_H
#define W64RJ_H

#define W64RJ_MAGIC             0x4A523657u     /* "W6RJ" */
#define W64RJ_VERSION           1u
#define W64RJ_MOST              0x400000u       /* bytes of a job */
#define W64RJ_BUFFERS_MOST      48u
#define W64RJ_RELOCS_MOST       4096u
#define W64RJ_RECORDS_MOST      256u
#define W64RJ_BUFFER_MOST       0x2000000u      /* bytes of one buffer (W64CSF_BO_MOST) */
#define W64RJ_ALL_MOST          0x3800000u      /* bytes of all of them (the space holds 64 MiB, the heap's too) */

/* Kind */
#define W64RJ_KIND_A0           1u      /* a clear, then one triangle of the compiler's test shaders */
#define W64RJ_KIND_A1           2u      /* a captured dwm frame */

/* Flags */
#define W64RJ_F_PATTERN         0x01u   /* textures given a pattern (their content was not read) */
#define W64RJ_F_MISSING         0x02u   /* buffers whose content was not known: zeroes */
#define W64RJ_F_CUT             0x04u   /* the frame had draws the job leaves out (Skipped) */
#define W64RJ_F_EXACT           0x08u   /* every pixel must be ClearColour or an expected colour */

/* Relocation targets beyond the buffers */
#define W64RJ_TARGET_HEAP       0xFFFF0000u     /* the tiler heap's context */
#define W64RJ_TARGET_CHUNK      0xFFFF0001u     /* its first chunk */

/* Records */
#define W64RJ_R_DATA            1u      /* Bytes of data follow, copied to Buffer + Offset */
#define W64RJ_R_FILL            2u      /* Buffer + Offset, Bytes: A = pattern (W64RJ_P_*), B = width, C = height,
                                           D = row bytes (32-bit pixels) */
#define W64RJ_P_WORD            1u      /* every 32-bit word = E */
#define W64RJ_P_CHECKER         2u      /* w64rj_pattern(x, y, width, height, E) */

typedef struct W64RJ_HEADER {
    ULONG   Magic;                      /* 0x00 W64RJ_MAGIC */
    ULONG   Version;                    /* 0x04 */
    ULONG   Bytes;                      /* 0x08 the whole job */
    ULONG   Crc32;                      /* 0x0C */
    ULONG   Kind;                       /* 0x10 */
    ULONG   Flags;                      /* 0x14 */
    ULONG   Buffers;                    /* 0x18 */
    ULONG   Relocs;                     /* 0x1C */
    ULONG   Records;                    /* 0x20 */
    ULONG   StreamBuffer;               /* 0x24 the command stream: in this buffer */
    ULONG   StreamOffset;               /* 0x28 */
    ULONG   StreamBytes;                /* 0x2C */
    ULONG   TargetBuffer;               /* 0x30 the colour target: BGRA8 (or RGBA8), linear, read back after */
    ULONG   TargetWidth;                /* 0x34 */
    ULONG   TargetHeight;               /* 0x38 */
    ULONG   TargetStride;               /* 0x3C bytes a row */
    ULONG   HeapChunkBytes;             /* 0x40 the tiler heap (0 chunks: none) */
    ULONG   HeapChunks;                 /* 0x44 */
    ULONG   TimeoutMs;                  /* 0x48 */
    ULONG   Draws;                      /* 0x4C in the stream */
    ULONG   Skipped;                    /* 0x50 draws of the frame left out */
    ULONG   ClearColour;                /* 0x54 the pixel of an empty tile */
    ULONG   ExpectColour;               /* 0x58 pixels of this value expected ... */
    ULONG   ExpectLo;                   /* 0x5C ... at least */
    ULONG   ExpectHi;                   /* 0x60 ... at most (0, 0: no expectation) */
    ULONG   ExpectCrc;                  /* 0x64 the target's CRC a host model expects (0: none) */
    ULONG   Missing;                    /* 0x68 buffers of unknown content */
    ULONG   Patterns;                   /* 0x6C textures given a pattern */
    ULONG   Frame;                      /* 0x70 the captured frame's number (A1) */
    ULONG   Sentinel;                   /* 0x74 the target's words before the job (never a colour it writes) */
    ULONG   ExpectColour2;              /* 0x78 counted as ExpectColour too (a rounding either way) */
    ULONG   TilerFeatures;              /* 0x7C the TILER_FEATURES the descriptors assume (the miniport refuses
                                           a job made for another tiler) */
} W64RJ_HEADER;                         /* 0x80 */

typedef struct W64RJ_BUFFER {
    ULONG   Bytes;
    ULONG   Flags;                      /* W64RJ_B_* */
} W64RJ_BUFFER;
#define W64RJ_B_EXECUTE         1u

typedef struct W64RJ_RELOC {
    ULONG   Buffer;                     /* the word at Buffer + Offset (8-aligned) */
    ULONG   Offset;
    ULONG   Target;                     /* a buffer, or W64RJ_TARGET_* */
    UCHAR   Bit;                        /* the field: bits [Bit, Bit + Width) of the word */
    UCHAR   Width;                      /* 1..64 */
    UCHAR   Shift;                      /* of the address before it goes in */
    UCHAR   Reserved;
    ULONG64 Addend;
} W64RJ_RELOC;                          /* 0x18 */

typedef struct W64RJ_RECORD {
    ULONG   Type;                       /* W64RJ_R_* */
    ULONG   Buffer;
    ULONG   Offset;
    ULONG   Bytes;
    ULONG   A, B, C, D, E;
    ULONG   Reserved;
} W64RJ_RECORD;                         /* 0x28 */

/* What the miniport writes after the job (C:\Data\Woa64Replay-<kind>.res), the target beside it (.bgra, rows of
 * TargetStride bytes) and the job itself (.job). */
#define W64RJ_RESULT_MAGIC      0x52523657u     /* "W6RR" */

typedef struct W64RJ_RESULT {
    ULONG   Magic;
    ULONG   Kind;
    LONG    Stage;                      /* how far it got: W64RJ_S_* (negative: where it stopped) */
    LONG    Status;                     /* NTSTATUS of the step that failed, or of the submission */
    LONG    JobStatus;                  /* W64GPU_RESULT.Status */
    ULONG   Microseconds;
    ULONG   Fault;
    ULONG   Extract;
    ULONG64 FaultAddress;
    ULONG   TargetCrc;                  /* zlib CRC32 of the target as read back */
    ULONG   Sentinels;                  /* pixels still the sentinel (never written) */
    ULONG   Expected;                   /* pixels of ExpectColour */
    ULONG   Clear;                      /* pixels of ClearColour */
    ULONG   Other;                      /* pixels none of these */
    ULONG   Pass;                       /* 1: every check passed */
    ULONG   GpuJobsBefore;              /* W64GPU_INFO.Jobs before the submission */
    ULONG   Restarts;                   /* W64GPU_INFO.Restarts after it */
    ULONG   SetupUs;                    /* buffers made, filled and relocated */
    ULONG   Reserved[3];
} W64RJ_RESULT;                         /* 0x58 */

#define W64RJ_S_RECEIVED        1
#define W64RJ_S_CHECKED         2
#define W64RJ_S_INTERFACE       3
#define W64RJ_S_BUFFERS         4
#define W64RJ_S_RELOCATED       5
#define W64RJ_S_SUBMITTED       6
#define W64RJ_S_DONE            7

/* The texture stand-in (a texture whose content was not read): a checkerboard of 16-pixel squares over a gradient,
 * BGRA8 with alpha 0xFF (Seed varies the dark squares' blue). The host model computes the same. */
static __inline ULONG w64rj_pattern(ULONG X, ULONG Y, ULONG Width, ULONG Height, ULONG Seed)
{
    ULONG R = Width > 1 ? X * 255u / (Width - 1) : 0, G = Height > 1 ? Y * 255u / (Height - 1) : 0;
    ULONG B = ((X >> 4) ^ (Y >> 4)) & 1 ? 0xC0u : (0x20u + (Seed & 0x3F));

    return 0xFF000000u | R << 16 | G << 8 | B;
}

#endif

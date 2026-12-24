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
#define W64RJ_ALL_MOST          0x7000000u      /* bytes of all of them (the space holds 128 MiB, the heap's too) */

/* Kind */
#define W64RJ_KIND_A0           1u      /* a clear, then one triangle of the compiler's test shaders */
#define W64RJ_KIND_A1           2u      /* a captured dwm frame */

/* Flags */
#define W64RJ_F_INPLACE         0x80u   /* step B: no base buffer; the target must hold its flip buffer's earlier
                                           content when the job starts (the preload reads each tile's own pixels),
                                           and only the tiles of the frame's draws are written */
#define W64RJ_F_PATTERN         0x01u   /* textures given a pattern (their content was not read) */
#define W64RJ_F_MISSING         0x02u   /* buffers whose content was not known: zeroes */
#define W64RJ_F_CUT             0x04u   /* the frame had draws the job leaves out (Skipped) */
#define W64RJ_F_EXACT           0x08u   /* every pixel must be ClearColour or an expected colour */
#define W64RJ_F_STEPB           0x10u   /* step B: one pass; its first draw copies the base
                                           buffer (W64RJ_B_BASE) into it unless the frame clears it first */
#define W64RJ_F_WHOLE           0x40u   /* every draw and clear of the frame into its target is in the job, nothing
                                           stands in: the target is the frame's picture (but for copies into it) */
/* W64RJ_A1INFO.Reserved: why the job is not W64RJ_F_WHOLE (0: it is) */
#define W64RJ_NW_CUT            0x01u   /* the capture left draws out */
#define W64RJ_NW_PATTERN        0x02u   /* a texture stood in */
#define W64RJ_NW_MISSING        0x04u   /* a buffer's content was not known */
#define W64RJ_NW_LISTED         0x08u   /* not every event is listed */
#define W64RJ_NW_WRITE          0x20u   /* a copy or an update into the target that the job does not carry */
#define W64RJ_NW_DISCARD        0x40u   /* told only: the target (or rectangles of it) discarded in the frame; the
                                           frame is whole all the same */
#define W64RJ_NW_DRAW           0x10u   /* a draw or clear into the target is not in the job (bits 8..15: its reason) */
#define W64RJ_F_CLEARS          0x20u   /* step B: the frame clears its target before drawing (no base needed) */
/* W64RJ_A1INFO.PatternWhy: why textures stood in (W64RJ_D_PATTERN; 0x200 also the F_PATTERN ones no draw flags) */
#define W64RJ_PW_NOSNAP         0x001u  /* the slot's snapshot missing (none bound, or no such snapshot) */
#define W64RJ_PW_UNKNOWN        0x002u  /* a texture of the process: no content held (not shadowed, written by
                                           something not shadowed, or its snapshot dropped: SnapsDropped) */
#define W64RJ_PW_OFF_INIT       0x004u  /* another target: no whole clear or discard before its first draw */
#define W64RJ_PW_OFF_DEAD       0x008u  /* another target: no longer what the frame drew (a write not replayed, a draw
                                           into it out of order or fallen out), or its view's format not read */
#define W64RJ_PW_SURF_FORMAT    0x010u  /* a surface of another process: its view's format not read */
#define W64RJ_PW_SURF           0x020u  /* a surface: bad handle or size, another size than its slot's, or no room */
#define W64RJ_PW_SURFS          0x040u  /* a surface: no slot left (A1_SURFS) */
#define W64RJ_PW_SHAPE          0x080u  /* content held, but not 2D, its view's format not read, or rows not packed */
#define W64RJ_PW_OFF_ROOM       0x100u  /* another target sampled: no room for its buffers (later), or its format */
#define W64RJ_PW_S_FULL         0x200u  /* the content placed found no room in S (A1_S_DATA_MOST) */
#define W64RJ_PW_OFF_LOST       0x400u  /* another target sampled: a draw into it before this one fell out */
#define W64RJ_PW_SELF           0x800u  /* the draw's own target (another target) sampled */

/* Relocation targets beyond the buffers */
#define W64RJ_TARGET_HEAP       0xFFFF0000u     /* the tiler heap's context */
#define W64RJ_TARGET_CHUNK      0xFFFF0001u     /* its first chunk */

/* Records */
#define W64RJ_R_DATA            1u      /* Bytes of data follow, copied to Buffer + Offset. E & W64RJ_DATA_SAME:
                                           A is the data's w64rj_crc32, and a loader whose buffer is kept from an
                                           earlier job may leave the bytes there when theirs have that CRC */
#define W64RJ_DATA_SAME         1u
#define W64RJ_R_FILL            2u      /* Buffer + Offset, Bytes: A = pattern (W64RJ_P_*), B = width, C = height,
                                           D = row bytes (32-bit pixels) */
#define W64RJ_P_WORD            1u      /* every 32-bit word = E */
#define W64RJ_P_CHECKER         2u      /* w64rj_pattern(x, y, width, height, E) */
#define W64RJ_R_INFO            3u      /* Bytes of data for the miniport, not for the GPU (A1: W64RJ_A1INFO); at most
                                           one, Buffer and Offset 0, Bytes at most W64RJ_INFO_MOST */
#define W64RJ_INFO_MOST         0x4000u
#define W64RJ_R_SURFACE         4u      /* A2: Buffer + Offset, Bytes: the content of a surface of another process
                                           the miniport reads (A = the allocation's kernel handle in the sending
                                           process, B = width, C = height, D = row bytes, 32-bit pixels); what it
                                           cannot read: as W64RJ_P_CHECKER with seed E */
#define W64RJ_R_KEPT            5u      /* Buffer (Offset 0, Bytes its size) is another target of the frame whose
                                           content lives on between jobs: the miniport keeps the buffer under the
                                           key (A = the resource's id, B = its serial in the sending process) with
                                           a generation, and gives the job that very buffer. C = the generation its
                                           content must have when the job starts, D = W64RJ_K_*, E = width |
                                           height << 16. No data follows. The sender counts a generation for each
                                           frame that wrote the resource, whether a job carried the writes or not;
                                           the miniport's goes to C + 1 only when a job with W64RJ_K_WRITES ran
                                           whole, so a frame's writes no job carried leave the two apart and the
                                           content is not used again until a job starts it anew (no K_NEEDS) */
#define W64RJ_K_NEEDS           1u      /* the job reads what the buffer held before it (its pass preloads it, or a
                                           draw samples it before any write): without a buffer of generation C the
                                           job's picture is not the frame's (the miniport does not show it) */
#define W64RJ_K_WRITES          2u      /* the job carries every write of the frame into it */
#define W64RJ_KEPT_MOST         8u      /* records of a job, and buffers the miniport keeps */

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
/* the base buffer's row bytes for a target of w pixels (texture rows are 64-byte aligned; the target's own rows,
   TargetStride, are not) */
#define W64RJ_BASE_STRIDE(w)    (((w) * 4u + 63u) & ~63u)
#define W64RJ_B_BASE            2u      /* step B: no content of its own; the miniport binds the earlier content of the
                                           frame's flip buffer here (the preload draw reads it), rows of
                                           TargetStride bytes, TargetWidth x TargetHeight */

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

/* A1: the captured frame drawn twice, into TargetBuffer (pass 1: ClearColour, textures of unknown content pattern
 * seed W64RJ_A1_SEED1) and Target2Buffer (pass 2: Clear2, seed W64RJ_A1_SEED2). A pixel the two passes agree on
 * depends on nothing the job did not know; the miniport compares those with the image the frame presented. Other
 * targets the frame draws into and samples (INFO's Offscreens) have buffers of their own, per pass, and each pass of
 * the stream draws them, a fragment job each, before its draws into TargetBuffer; nothing reads them back. */
#define W64RJ_A1_MAGIC          0x31413657u     /* "W6A1" */
#define W64RJ_A1_DRAWS          64u
#define W64RJ_A1_SEED1          0x05u
#define W64RJ_A1_SEED2          0x12Au  /* bit 8: the colour inverted, so the two passes' patterns differ in every
                                           channel of every pixel (no pixel that reads one can agree by chance) */

/* W64RJ_A1DRAW.Flags */
#define W64RJ_D_DRAWN           0x0001u /* in the stream */
#define W64RJ_D_PATTERN         0x0002u /* reads a texture of unknown content (a pattern stands in) */
#define W64RJ_D_MISSING         0x0004u /* reads a buffer of unknown content (zeroes stand in) */
#define W64RJ_D_ZEROED          0x0008u /* reads a buffer created without data, parts of it never written */
#define W64RJ_D_APPROX          0x0010u /* a translation that is not exact (anisotropy, mip levels) */
#define W64RJ_D_CLEAR           0x0020u /* a clear of the target (the passes' clear colour) */
#define W64RJ_D_SURFACE         0x0040u /* reads a surface of another process: its content as the miniport read it
                                           (W64RJ_R_SURFACE; the pattern of the pass where it could not) */
#define W64RJ_D_OFFSCREEN       0x0080u /* into another target of the frame (with DRAWN: in that target's own pass,
                                           before the passes that sample it; with CLEAR: its first content, a clear
                                           or a discard); the rectangle is that target's, not compared */
#define W64RJ_D_WHY(f)          ((f) >> 8)      /* not drawn: W64RJ_W_* */
#define W64RJ_W_TARGET          1u      /* draws into another target */
#define W64RJ_W_DEPTH           2u      /* depth or stencil test */
#define W64RJ_W_BLEND           3u      /* a blend the fixed function does not do (min/max, dual source, ...) */
#define W64RJ_W_COMPILE         4u      /* a shader did not compile (or has no source) */
#define W64RJ_W_TOPOLOGY        5u
#define W64RJ_W_STAGE           6u      /* no vertex or pixel shader, or vertex shader textures */
#define W64RJ_W_TLS             7u      /* the shaders need local storage */
#define W64RJ_W_EMPTY           8u      /* nothing of it inside the target */
#define W64RJ_W_ROOM            9u      /* the job had no room left */
#define W64RJ_W_LAYOUT          10u     /* an input layout or format not handled */
#define W64RJ_W_LATE_CLEAR      11u     /* a clear after draws */
#define W64RJ_W_RASTER          12u     /* wireframe */
#define W64RJ_W_ORDER           13u     /* into another target the job draws, out of the order it keeps: after the
                                           target was sampled, over content not known, after a write not replayed */
#define W64RJ_W_WRITE           14u     /* a copy, an update or a discard the job does not replay */

typedef struct W64RJ_A1DRAW {
    USHORT  Index;                      /* in the captured frame (draws and clears, from 0) */
    USHORT  Flags;
    USHORT  X0, Y0, X1, Y1;             /* what it may touch: scissor, viewport and target (X1, Y1 exclusive) */
} W64RJ_A1DRAW;                         /* 0x0C */

/* a copy into the target before its first draw (the compositor carrying the last frames' changes over from another
   flip buffer): done by the miniport on the base buffer, from its copy of that other buffer */
#define W64RJ_A1_COPIES         32u

typedef struct W64RJ_A1COPY {
    ULONG   Km;                         /* the source allocation's kernel handle in the sending process */
    USHORT  X0, Y0, X1, Y1;             /* the source rectangle */
    USHORT  Dx, Dy;                     /* where it goes in the target */
} W64RJ_A1COPY;                         /* 0x10 */

typedef struct W64RJ_A1INFO {
    ULONG   Magic;                      /* W64RJ_A1_MAGIC */
    ULONG   Size;                       /* bytes, Draw[] included */
    ULONG   Target2Buffer;              /* pass 2's target (as TargetBuffer: width, height, stride) */
    ULONG   Clear2;                     /* its empty tiles' pixel */
    ULONG   Draws;                      /* entries in Draw[] */
    ULONG   Drawn;                      /* of them in the stream (each pass) */
    ULONG   FrameDraws;                 /* the captured frame's draws and clears (more than Draws: cut) */
    ULONG   Format;                     /* the target's DXGI format */
    ULONG   Snaps, SnapBytes, SnapsUnknown, Shadows;    /* the capture's */
    ULONG   Surfaces;                   /* W64RJ_R_SURFACE surfaces (each has a record per pass) */
    ULONG   Passes;                     /* 2; 1: nothing stood in, drawn once (Target2Buffer is TargetBuffer; the
                                           buffers no record fills are not used) */
    ULONG   Offscreens;                 /* other targets the frame draws and samples: a buffer each (per pass), a
                                           pass of their own when drawn into (W64RJ_D_OFFSCREEN); with those it only
                                           samples from a kept buffer (W64RJ_R_KEPT) */
    ULONG   Reserved;
    ULONG   Copies, Pad;                /* Pad: why copies into the target are not in Copy[] (bits: 1 no room,
                                           2 no base buffer, 4 after a draw (told only), 8 an update, 0x10 no source noted,
                                           0x20 source handle not known, 0x40 not the first subresource, 0x80 its
                                           rectangle) */
    ULONG   PatternWhy;                 /* W64RJ_PW_* */
    ULONG   SnapsDropped, ShadowsRefused;   /* the capture's */
    ULONG   Kept, KeptNeeds, KeptWrites;    /* W64RJ_R_KEPT records, those with W64RJ_K_NEEDS, with W64RJ_K_WRITES */
    ULONG   KeptPad;
    W64RJ_A1COPY Copy[W64RJ_A1_COPIES];
    W64RJ_A1DRAW Draw[W64RJ_A1_DRAWS];
} W64RJ_A1INFO;                         /* 0x64 + 0x200 + 0x300 */

/* The texture stand-in (a texture whose content was not read): a checkerboard of 16-pixel squares over a gradient,
 * BGRA8 with alpha 0xFF (Seed varies the dark squares' blue; Seed bit 8 inverts red, green and blue). The host model
 * computes the same. */
static __inline ULONG w64rj_pattern(ULONG X, ULONG Y, ULONG Width, ULONG Height, ULONG Seed)
{
    ULONG R = Width > 1 ? X * 255u / (Width - 1) : 0, G = Height > 1 ? Y * 255u / (Height - 1) : 0;
    ULONG B = ((X >> 4) ^ (Y >> 4)) & 1 ? 0xC0u : (0x20u + (Seed & 0x3F));

    return (0xFF000000u | R << 16 | G << 8 | B) ^ ((Seed & 0x100u) ? 0x00FFFFFFu : 0u);
}

#endif

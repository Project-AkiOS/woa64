/*
 * w64rj_apply.h: checking and loading a replay job (w64rj.h), one copy of the code for the miniport (kernel mode),
 * the UMD (which checks what it built before sending it) and the host tests. Plain C: no allocation, no CRT but the
 * caller's W64RJ_COPY / W64RJ_FILL32 (memcpy and a word loop by default).
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef W64RJ_APPLY_H
#define W64RJ_APPLY_H

#include "w64rj.h"

#ifndef W64RJ_COPY
#define W64RJ_COPY(d, s, n) memcpy((d), (s), (n))
#endif

typedef struct W64RJ_VIEW {
    const W64RJ_HEADER *H;
    const W64RJ_BUFFER *Buf;
    const W64RJ_RELOC  *Rel;
    const UCHAR        *Rec;            /* the first record */
    ULONG               RecBytes;       /* to the job's end */
    const void         *Info;           /* the W64RJ_R_INFO record's data (NULL: none) */
    ULONG               InfoBytes;
} W64RJ_VIEW;

/* zlib's CRC-32 (the miniport's file CRC is the same). On ARM64 the processors' CRC32 instructions compute the same
   polynomial (ARMv8.1 makes them mandatory; akita's ARMv9 cores have them), 8 bytes at a time: (B0) the byte table
   took a good part of the read-back and of the job's check */
#if defined(_M_ARM64) && defined(__clang__)        /* the UMD (clang, armv8-a: the extension named here) */
#define W64RJ_CRC_ATTR      __attribute__((target("crc")))
#define W64RJ_CRC32B(c, b)  __builtin_arm_crc32b((c), (b))
#define W64RJ_CRC32D(c, d)  __builtin_arm_crc32d((c), (d))
#elif defined(_M_ARM64)                             /* the miniport (MSVC) */
#include <intrin.h>
#define W64RJ_CRC_ATTR
#define W64RJ_CRC32B(c, b)  __crc32b((c), (b))
#define W64RJ_CRC32D(c, d)  __crc32d((c), (d))
#endif
#if defined(_M_ARM64)
W64RJ_CRC_ATTR
#endif
static __inline ULONG w64rj_crc32(ULONG Crc, const void *Data, ULONG64 Bytes)
{
#if defined(_M_ARM64)
    const UCHAR *P = (const UCHAR *)Data;

    Crc = ~Crc;
    while (Bytes != 0 && ((size_t)P & 7) != 0) {
        Crc = W64RJ_CRC32B(Crc, *P++);
        Bytes--;
    }
    while (Bytes >= 32) {
        Crc = W64RJ_CRC32D(Crc, ((const unsigned __int64 *)P)[0]);
        Crc = W64RJ_CRC32D(Crc, ((const unsigned __int64 *)P)[1]);
        Crc = W64RJ_CRC32D(Crc, ((const unsigned __int64 *)P)[2]);
        Crc = W64RJ_CRC32D(Crc, ((const unsigned __int64 *)P)[3]);
        P += 32;
        Bytes -= 32;
    }
    while (Bytes >= 8) {
        Crc = W64RJ_CRC32D(Crc, *(const unsigned __int64 *)P);
        P += 8;
        Bytes -= 8;
    }
    while (Bytes != 0) {
        Crc = W64RJ_CRC32B(Crc, *P++);
        Bytes--;
    }
    return ~Crc;
#else
    static ULONG Table[256];
    static int Made;
    const UCHAR *P = (const UCHAR *)Data;
    ULONG i, k, c;

    if (!Made) {
        for (i = 0; i < 256; i++) {
            c = i;
            for (k = 0; k < 8; k++) {
                c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            }
            Table[i] = c;
        }
        Made = 1;
    }
    Crc = ~Crc;
    while (Bytes--) {
        Crc = Table[(Crc ^ *P++) & 0xFF] ^ (Crc >> 8);
    }
    return ~Crc;
#endif
}

/* 0: the job is well formed and every record and relocation stays inside its buffer; otherwise a negative number
 * naming the check that failed (W64RJ_E_*) */
#define W64RJ_E_SIZE        (-1)
#define W64RJ_E_MAGIC       (-2)
#define W64RJ_E_CRC         (-3)
#define W64RJ_E_COUNTS      (-4)
#define W64RJ_E_BUFFER      (-5)
#define W64RJ_E_STREAM      (-6)
#define W64RJ_E_TARGET      (-7)
#define W64RJ_E_HEAP        (-8)
#define W64RJ_E_RELOC       (-9)
#define W64RJ_E_RECORD      (-10)
#define W64RJ_E_TIMEOUT     (-11)

static __inline int w64rj_check(const void *Job, ULONG Bytes, W64RJ_VIEW *V)
{
    const W64RJ_HEADER *H = (const W64RJ_HEADER *)Job;
    ULONG64 Fixed, All = 0;
    const UCHAR *P, *End;
    const W64RJ_RECORD *Kept[W64RJ_KEPT_MOST];
    ULONG64 Filled = 0;                 /* buffers a record puts content into (W64RJ_BUFFERS_MOST < 64) */
    ULONG i, k, NKept = 0;

    if (Bytes < sizeof(W64RJ_HEADER) || Bytes > W64RJ_MOST) {
        return W64RJ_E_SIZE;
    }
    if (H->Magic != W64RJ_MAGIC || H->Version != W64RJ_VERSION || H->Bytes != Bytes ||
        (H->Kind != W64RJ_KIND_A0 && H->Kind != W64RJ_KIND_A1)) {
        return W64RJ_E_MAGIC;
    }
    if (w64rj_crc32(0, (const UCHAR *)Job + sizeof(*H), Bytes - sizeof(*H)) != H->Crc32) {
        return W64RJ_E_CRC;
    }
    if (H->Buffers == 0 || H->Buffers > W64RJ_BUFFERS_MOST || H->Relocs > W64RJ_RELOCS_MOST ||
        H->Records > W64RJ_RECORDS_MOST) {
        return W64RJ_E_COUNTS;
    }
    Fixed = sizeof(*H) + (ULONG64)H->Buffers * sizeof(W64RJ_BUFFER) + (ULONG64)H->Relocs * sizeof(W64RJ_RELOC);
    if (Fixed > Bytes) {
        return W64RJ_E_COUNTS;
    }
    V->H = H;
    V->Buf = (const W64RJ_BUFFER *)(H + 1);
    V->Rel = (const W64RJ_RELOC *)(V->Buf + H->Buffers);
    V->Rec = (const UCHAR *)Job + Fixed;
    V->RecBytes = Bytes - (ULONG)Fixed;
    V->Info = NULL;
    V->InfoBytes = 0;
    for (i = 0; i < H->Buffers; i++) {
        if (V->Buf[i].Bytes == 0 || V->Buf[i].Bytes > W64RJ_BUFFER_MOST ||
            (V->Buf[i].Flags & ~(W64RJ_B_EXECUTE | W64RJ_B_BASE)) != 0 ||
            V->Buf[i].Flags == (W64RJ_B_EXECUTE | W64RJ_B_BASE)) {
            return W64RJ_E_BUFFER;
        }
        All += (V->Buf[i].Bytes + 0x1FFFFFull) & ~0x1FFFFFull;      /* (each object owns whole 2 MiB steps) */
    }
    if (All > W64RJ_ALL_MOST) {
        return W64RJ_E_BUFFER;
    }
    if (H->StreamBuffer >= H->Buffers || H->StreamBytes == 0 || (H->StreamBytes & 7) != 0 ||
        (H->StreamOffset & 7) != 0 || H->StreamBytes > 0x10000 ||
        (ULONG64)H->StreamOffset + H->StreamBytes > V->Buf[H->StreamBuffer].Bytes ||
        (V->Buf[H->StreamBuffer].Flags & W64RJ_B_EXECUTE)) {
        return W64RJ_E_STREAM;
    }
    if (H->TargetBuffer >= H->Buffers || H->TargetWidth == 0 || H->TargetHeight == 0 || H->TargetWidth > 4096 ||
        H->TargetHeight > 4096 || H->TargetStride < H->TargetWidth * 4 || (H->TargetStride & 3) != 0 ||
        (ULONG64)H->TargetStride * H->TargetHeight > V->Buf[H->TargetBuffer].Bytes) {
        return W64RJ_E_TARGET;
    }
    if (H->HeapChunks > 16 || (H->HeapChunks != 0 && (H->HeapChunkBytes < 0x20000 || H->HeapChunkBytes > 0x200000 ||
                                                     (H->HeapChunkBytes & (H->HeapChunkBytes - 1)) != 0))) {
        return W64RJ_E_HEAP;
    }
    if (H->TimeoutMs == 0 || H->TimeoutMs > 5000) {
        return W64RJ_E_TIMEOUT;
    }
    for (i = 0; i < H->Relocs; i++) {
        const W64RJ_RELOC *R = &V->Rel[i];

        if (R->Buffer >= H->Buffers || (R->Offset & 7) != 0 || (ULONG64)R->Offset + 8 > V->Buf[R->Buffer].Bytes ||
            R->Width == 0 || R->Width > 64 || (ULONG)R->Bit + R->Width > 64 || R->Shift > 63 ||
            (V->Buf[R->Buffer].Flags & W64RJ_B_EXECUTE)) {
            return W64RJ_E_RELOC;
        }
        if (R->Target >= H->Buffers &&
            !(H->HeapChunks != 0 && (R->Target == W64RJ_TARGET_HEAP || R->Target == W64RJ_TARGET_CHUNK))) {
            return W64RJ_E_RELOC;
        }
    }
    P = V->Rec;
    End = V->Rec + V->RecBytes;
    for (i = 0; i < H->Records; i++) {
        const W64RJ_RECORD *R = (const W64RJ_RECORD *)P;
        ULONG64 Data = 0;

        if ((ULONG64)(End - P) < sizeof(*R) || R->Buffer >= H->Buffers ||
            (R->Type != W64RJ_R_INFO && (ULONG64)R->Offset + R->Bytes > V->Buf[R->Buffer].Bytes)) {
            return W64RJ_E_RECORD;
        }
        if (R->Type == W64RJ_R_INFO) {
            if (V->Info != NULL || R->Buffer != 0 || R->Offset != 0 || R->Bytes == 0 || R->Bytes > W64RJ_INFO_MOST ||
                (ULONG64)(End - P) < sizeof(*R) + (((ULONG64)R->Bytes + 7) & ~7ull)) {
                return W64RJ_E_RECORD;
            }
            V->Info = R + 1;
            V->InfoBytes = R->Bytes;
            Data = ((ULONG64)R->Bytes + 7) & ~7ull;
        } else if (R->Type == W64RJ_R_DATA) {
            Data = ((ULONG64)R->Bytes + 7) & ~7ull;
        } else if (R->Type == W64RJ_R_SURFACE) {
            if ((R->Offset & 3) != 0 || R->A == 0 || R->B == 0 || R->C == 0 || R->B > 8192 || R->C > 8192 ||
                (ULONG64)R->D < (ULONG64)R->B * 4 || (R->D & 3) != 0 || (ULONG64)R->D * R->C > R->Bytes) {
                return W64RJ_E_RECORD;
            }
        } else if (R->Type == W64RJ_R_FILL) {
            if ((R->Offset & 3) != 0 || (R->A != W64RJ_P_WORD && R->A != W64RJ_P_CHECKER) ||
                (R->A == W64RJ_P_WORD && (R->Bytes & 3) != 0) ||
                (R->A == W64RJ_P_CHECKER && (R->B == 0 || R->C == 0 || R->D < R->B * 4 || (R->D & 3) != 0 ||
                                             (ULONG64)R->D * R->C > R->Bytes))) {
                return W64RJ_E_RECORD;
            }
        } else if (R->Type == W64RJ_R_KEPT) {
            /* one buffer whole, not one the job itself needs, named once, as one resource */
            if (R->Offset != 0 || R->Bytes != V->Buf[R->Buffer].Bytes || V->Buf[R->Buffer].Flags != 0 ||
                R->Buffer == H->TargetBuffer || R->Buffer == H->StreamBuffer || R->D == 0 ||
                (R->D & ~(W64RJ_K_NEEDS | W64RJ_K_WRITES)) != 0 || (R->E & 0xFFFF) == 0 || (R->E >> 16) == 0 ||
                (ULONG64)(R->E & 0xFFFF) * 4 * (R->E >> 16) > R->Bytes || NKept == W64RJ_KEPT_MOST) {
                return W64RJ_E_RECORD;
            }
            for (k = 0; k < NKept; k++) {
                if (Kept[k]->Buffer == R->Buffer || (Kept[k]->A == R->A && Kept[k]->B == R->B)) {
                    return W64RJ_E_RECORD;
                }
            }
            Kept[NKept++] = R;
        } else {
            return W64RJ_E_RECORD;
        }
        if (R->Type != W64RJ_R_INFO && R->Type != W64RJ_R_KEPT) {
            Filled |= 1ull << R->Buffer;
        }
        if ((ULONG64)(End - P) < sizeof(*R) + Data) {
            return W64RJ_E_RECORD;
        }
        P += sizeof(*R) + Data;
    }
    if (P != End) {
        return W64RJ_E_RECORD;
    }
    for (k = 0; k < NKept; k++) {
        /* nothing else writes a kept buffer before the job: no other record, no relocation */
        if ((Filled >> Kept[k]->Buffer) & 1) {
            return W64RJ_E_RECORD;
        }
        for (i = 0; i < H->Relocs; i++) {
            if (V->Rel[i].Buffer == Kept[k]->Buffer) {
                return W64RJ_E_RECORD;
            }
        }
    }
    return 0;
}

/* A surface record's content (W64RJ_R_SURFACE): Read copies the surface Handle, Width x Height 32-bit pixels, into
 * Dst (rows of Pitch bytes) and returns 1, or 0 when it cannot (the record's pattern then) */
typedef int (*W64RJ_SURFACE_READ)(void *Ctx, ULONG Handle, UCHAR *Dst, ULONG Pitch, ULONG Width, ULONG Height);

/* What a load did, for a loader that keeps its buffers (w64rj_load_kept): Kept[i] buffer i holds what an earlier
 * job's load left (in: set by the caller); Lo[i], Hi[i] the bytes of it the processor wrote ([0, 0): none; the
 * caller cleans the caches over those only); Copied, Same, Filled: bytes of data copied, left as they were (the same
 * CRC), and filled */
typedef struct W64RJ_LOADED {
    UCHAR   Kept[W64RJ_BUFFERS_MOST];
    ULONG   Lo[W64RJ_BUFFERS_MOST], Hi[W64RJ_BUFFERS_MOST];
    ULONG64 Copied, Same, Filled;
} W64RJ_LOADED;

static __inline void w64rj_wrote(W64RJ_LOADED *L, ULONG Buf, ULONG Off, ULONG Bytes)
{
    if (L == 0 || Bytes == 0 || Buf >= W64RJ_BUFFERS_MOST) {
        return;
    }
    if (L->Hi[Buf] == 0) {
        L->Lo[Buf] = Off;
        L->Hi[Buf] = Off + Bytes;
    } else {
        L->Lo[Buf] = Off < L->Lo[Buf] ? Off : L->Lo[Buf];
        L->Hi[Buf] = Off + Bytes > L->Hi[Buf] ? Off + Bytes : L->Hi[Buf];
    }
}

/* every 32-bit word of [Dst, Dst + Bytes) := Word (Dst 4-aligned), eight bytes a store */
static __inline void w64rj_fill_word(UCHAR *Dst, ULONG64 Bytes, ULONG Word)
{
    ULONG64 W2 = (ULONG64)Word << 32 | Word, n;

    if (((size_t)Dst & 4) != 0 && Bytes >= 4) {
        *(volatile ULONG *)Dst = Word;
        Dst += 4;
        Bytes -= 4;
    }
    for (n = Bytes / 32; n != 0; n--) {
        ((volatile ULONG64 *)Dst)[0] = W2;
        ((volatile ULONG64 *)Dst)[1] = W2;
        ((volatile ULONG64 *)Dst)[2] = W2;
        ((volatile ULONG64 *)Dst)[3] = W2;
        Dst += 32;
    }
    for (Bytes &= 31; Bytes >= 8; Bytes -= 8) {
        *(volatile ULONG64 *)Dst = W2;
        Dst += 8;
    }
    if (Bytes >= 4) {
        *(volatile ULONG *)Dst = Word;
    }
}

/* Fills the buffers (Cpu[i]: buffer i's memory, zeroed, at least its Bytes) from the records, then writes the
 * relocations with the buffers' GPU addresses Va[i] (and the heap's). The job must have passed w64rj_check. Surface
 * records through Read (NULL: their patterns); *Surfaces (may be NULL) counts the records Read filled. Ld (may be
 * NULL): kept buffers in, what was written out (W64RJ_LOADED). */
static __inline void w64rj_load_kept(const W64RJ_VIEW *V, UCHAR *const *Cpu, const ULONG64 *Va, ULONG64 HeapVa,
                                     ULONG64 ChunkVa, W64RJ_SURFACE_READ Read, void *Ctx, ULONG *Surfaces,
                                     W64RJ_LOADED *Ld);
static __inline void w64rj_load_ex(const W64RJ_VIEW *V, UCHAR *const *Cpu, const ULONG64 *Va, ULONG64 HeapVa,
                                   ULONG64 ChunkVa, W64RJ_SURFACE_READ Read, void *Ctx, ULONG *Surfaces)
{
    w64rj_load_kept(V, Cpu, Va, HeapVa, ChunkVa, Read, Ctx, Surfaces, 0);
}

static __inline void w64rj_load_kept(const W64RJ_VIEW *V, UCHAR *const *Cpu, const ULONG64 *Va, ULONG64 HeapVa,
                                     ULONG64 ChunkVa, W64RJ_SURFACE_READ Read, void *Ctx, ULONG *Surfaces,
                                     W64RJ_LOADED *Ld)
{
    const UCHAR *P = V->Rec;
    ULONG i, x, y;

    if (Surfaces != 0) {
        *Surfaces = 0;
    }

    for (i = 0; i < V->H->Records; i++) {
        const W64RJ_RECORD *R = (const W64RJ_RECORD *)P;
        UCHAR *Dst = Cpu[R->Buffer] + R->Offset;

        if (R->Type == W64RJ_R_INFO) {
            P += sizeof(*R) + (((ULONG64)R->Bytes + 7) & ~7ull);
            continue;
        }
        if (R->Type == W64RJ_R_KEPT) {
            P += sizeof(*R);                            /* (its content is the caller's to have there) */
            continue;
        }
        if (R->Type == W64RJ_R_DATA) {
            if (Ld != 0 && Ld->Kept[R->Buffer] && (R->E & W64RJ_DATA_SAME) && w64rj_crc32(0, Dst, R->Bytes) == R->A) {
                Ld->Same += R->Bytes;                   /* (there, and cleaned when it was written) */
            } else {
                W64RJ_COPY(Dst, R + 1, R->Bytes);
                if (Ld != 0) {
                    Ld->Copied += R->Bytes;
                    w64rj_wrote(Ld, R->Buffer, R->Offset, R->Bytes);
                }
            }
            P += sizeof(*R) + (((ULONG64)R->Bytes + 7) & ~7ull);
            continue;
        }
        if (Ld != 0) {
            w64rj_wrote(Ld, R->Buffer, R->Offset, R->Bytes);
            Ld->Filled += R->Bytes;
        }
        if (R->Type == W64RJ_R_SURFACE && Read != 0 && Read(Ctx, R->A, Dst, R->D, R->B, R->C)) {
            if (Surfaces != 0) {
                (*Surfaces)++;
            }
        } else if (R->Type == W64RJ_R_FILL && R->A == W64RJ_P_WORD) {
            w64rj_fill_word(Dst, R->Bytes, R->E);
        } else {
            for (y = 0; y < R->C; y++) {
                volatile ULONG *Row = (volatile ULONG *)(Dst + (ULONG64)y * R->D);

                for (x = 0; x < R->B; x++) {
                    Row[x] = w64rj_pattern(x, y, R->B, R->C, R->E);
                }
            }
        }
        P += sizeof(*R);
    }
    for (i = 0; i < V->H->Relocs; i++) {
        const W64RJ_RELOC *R = &V->Rel[i];
        volatile ULONG64 *W = (volatile ULONG64 *)(Cpu[R->Buffer] + R->Offset);
        ULONG64 Base = R->Target == W64RJ_TARGET_HEAP ? HeapVa : R->Target == W64RJ_TARGET_CHUNK ? ChunkVa : Va[R->Target];
        ULONG64 Mask = R->Width == 64 ? ~0ull : ((1ull << R->Width) - 1);
        ULONG64 Field = ((Base + R->Addend) >> R->Shift) & Mask;

        *W = (*W & ~(Mask << R->Bit)) | Field << R->Bit;
        w64rj_wrote(Ld, R->Buffer, R->Offset, 8);
    }
}

static __inline void w64rj_load(const W64RJ_VIEW *V, UCHAR *const *Cpu, const ULONG64 *Va, ULONG64 HeapVa, ULONG64 ChunkVa)
{
    w64rj_load_ex(V, Cpu, Va, HeapVa, ChunkVa, 0, 0, 0);
}

/* the target as read back (rows of TargetStride bytes, the first TargetWidth pixels of each counted): its CRC and
 * what its pixels are */
static __inline void w64rj_stats(const W64RJ_HEADER *H, const UCHAR *Target, W64RJ_RESULT *R)
{
    ULONG x, y, Crc = 0;

    R->Sentinels = R->Expected = R->Clear = R->Other = 0;
    for (y = 0; y < H->TargetHeight; y++) {
        const ULONG *Row = (const ULONG *)(Target + (ULONG64)y * H->TargetStride);

        Crc = w64rj_crc32(Crc, Row, (ULONG64)H->TargetWidth * 4);
        for (x = 0; x < H->TargetWidth; x++) {
            ULONG P = Row[x];

            if (P == H->Sentinel) {
                R->Sentinels++;
            } else if ((H->ExpectLo | H->ExpectHi) != 0 && (P == H->ExpectColour || P == H->ExpectColour2)) {
                R->Expected++;
            } else if (P == H->ClearColour) {
                R->Clear++;
            } else {
                R->Other++;
            }
        }
    }
    R->TargetCrc = Crc;
}

/* 1: the job ran and its target is as expected (every pixel written; the expected colour's count in range; with
 * W64RJ_F_EXACT nothing but it and the clear colour) */
static __inline ULONG w64rj_passed(const W64RJ_HEADER *H, const W64RJ_RESULT *R)
{
    if (R->Stage != W64RJ_S_DONE || R->Status != 0 || R->JobStatus != 0 || R->Sentinels != 0) {
        return 0;
    }
    if ((H->ExpectLo | H->ExpectHi) != 0 && (R->Expected < H->ExpectLo || R->Expected > H->ExpectHi)) {
        return 0;
    }
    if ((H->Flags & W64RJ_F_EXACT) && R->Other != 0) {
        return 0;
    }
    if (H->ExpectCrc != 0 && R->TargetCrc != H->ExpectCrc) {
        return 0;
    }
    return 1;
}

#endif

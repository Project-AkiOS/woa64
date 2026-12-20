/*
 * w64rj_compare.h: step A1's verdict, one copy of the code for the miniport (kernel mode) and the host tests. The job
 * drew the captured frame twice (w64rj.h: pass 1 into TargetBuffer, pass 2 into the INFO record's Target2Buffer, with
 * other clear colours and inverted texture stand-ins); a pixel the passes agree on depends only on what the job knew,
 * and is compared with the image the frame presented (the reference). Plain C: no allocation, no CRT.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * A pixel is
 *   unwritten   either pass left the sentinel there
 *   tainted     the passes differ in blue, green or red (it depends on a stand-in or on the clear colour)
 *   compared    otherwise, with the reference: exact (every colour channel equal), near (at most 1 apart) or
 *               different; its alpha is counted apart (AlphaDiff: untainted alpha not the reference's)
 * Counted for the whole picture, each drawn draw's rectangle and each 64x64 tile (W64RJ_TILE, with the CRC of the
 * tile's rows in pass 1 and in the reference). The 4x reduction: each 4x4 block's mean, and the number of compared
 * pixels in it times 16 (255 for all 16).
 */
#ifndef W64RJ_COMPARE_H
#define W64RJ_COMPARE_H

#include "w64rj_apply.h"

#define W64RJ_TILE_SIZE         64u
#define W64RJ_REDUCE            4u

typedef struct W64RJ_COUNTS {
    ULONG   Compared;
    ULONG   Exact;
    ULONG   Near;
    ULONG   Different;
    ULONG   Tainted;
    ULONG   Unwritten;
    ULONG   AlphaDiff;
    ULONG   MaxDiff;                    /* the largest channel difference among the compared */
} W64RJ_COUNTS;                         /* 0x20 */

typedef struct W64RJ_TILE {
    ULONG   Crc1;                       /* zlib CRC-32 of the tile's rows (width * 4 bytes each), pass 1 */
    ULONG   CrcRef;                     /* ... of the reference (0 without one) */
    W64RJ_COUNTS N;
} W64RJ_TILE;                           /* 0x28 */

/* The tile file (C:\Data\Woa64Replay-A1.tiles): this header, then TilesX * TilesY W64RJ_TILEs, row by row */
#define W64RJ_TILES_MAGIC       0x54413657u     /* "W6AT" */
typedef struct W64RJ_TILES_HEADER {
    ULONG   Magic;
    ULONG   Width, Height;              /* the compared area */
    ULONG   TilesX, TilesY;
    ULONG   Frame;
    ULONG   HaveReference;
    ULONG   Reserved;
    W64RJ_COUNTS All;
} W64RJ_TILES_HEADER;                   /* 0x40 */

typedef struct W64RJ_COMPARE {
    ULONG   Width, Height;              /* the compared area: the target, cut to the reference */
    ULONG   TilesX, TilesY;
    W64RJ_COUNTS All;
    W64RJ_COUNTS Draw[W64RJ_A1_DRAWS];  /* Info->Draw[i]'s rectangle (drawn draws into the target only) */
} W64RJ_COMPARE;

/* The INFO record of an A1 job, checked against the job (V from w64rj_check); NULL if it is missing or malformed */
static __inline const W64RJ_A1INFO *w64rj_a1info(const W64RJ_VIEW *V)
{
    const W64RJ_HEADER *H = V->H;
    const W64RJ_A1INFO *I = (const W64RJ_A1INFO *)V->Info;
    ULONG64 Need = (ULONG64)H->TargetStride * H->TargetHeight;

    if (H->Kind != W64RJ_KIND_A1 || I == NULL || V->InfoBytes < sizeof(W64RJ_A1INFO) - sizeof(I->Draw) ||
        ((size_t)I & 3) != 0 || I->Magic != W64RJ_A1_MAGIC || I->Draws > W64RJ_A1_DRAWS ||
        I->Size < sizeof(W64RJ_A1INFO) - sizeof(I->Draw) + (ULONG64)I->Draws * sizeof(W64RJ_A1DRAW) ||
        I->Size > V->InfoBytes || I->Drawn > I->Draws || I->Target2Buffer >= H->Buffers ||
        (I->Passes == 1) != (I->Target2Buffer == H->TargetBuffer) || I->Passes > 2 || H->TargetBuffer >= H->Buffers || H->TargetWidth == 0 ||
        H->TargetHeight == 0 || H->TargetStride < (ULONG64)H->TargetWidth * 4 || (H->TargetStride & 3) != 0 ||
        V->Buf[H->TargetBuffer].Bytes < Need || V->Buf[I->Target2Buffer].Bytes < Need) {
        return 0;
    }
    return I;
}

static __inline void w64rj_count(W64RJ_COUNTS *C, ULONG Kind, ULONG Diff, ULONG Alpha)
{
    /* Kind: 0 unwritten, 1 tainted, 2 compared (Diff, Alpha: the alpha differs), 3 untainted without a reference */
    if (Kind == 0) {
        C->Unwritten++;
    } else if (Kind == 1) {
        C->Tainted++;
    } else if (Kind == 2) {
        C->Compared++;
        if (Diff == 0) {
            C->Exact++;
        } else if (Diff == 1) {
            C->Near++;
        } else {
            C->Different++;
        }
        if (Diff > C->MaxDiff) {
            C->MaxDiff = Diff;
        }
        C->AlphaDiff += Alpha;
    }
}

/* one pixel: Kind as w64rj_count's; *Diff the largest colour channel difference, *Alpha 1 when alpha differs */
static __inline ULONG w64rj_classify(ULONG P1, ULONG P2, const ULONG *Ref, ULONG Sentinel, ULONG *Diff, ULONG *Alpha)
{
    ULONG c, d, m = 0, R;

    *Diff = 0;
    *Alpha = 0;
    if (P1 == Sentinel || P2 == Sentinel) {
        return 0;
    }
    if (((P1 ^ P2) & 0x00FFFFFFu) != 0) {
        return 1;
    }
    if (Ref == 0) {
        return 3;
    }
    R = *Ref;
    for (c = 0; c < 24; c += 8) {
        ULONG a = (P1 >> c) & 0xFF, b = (R >> c) & 0xFF;

        d = a > b ? a - b : b - a;
        if (d > m) {
            m = d;
        }
    }
    *Diff = m;
    *Alpha = ((P1 ^ P2) >> 24) == 0 && (P1 >> 24) != (R >> 24);
    return 2;
}

/*
 * The comparison. T1, T2: the passes' targets (H's width, height and stride); Ref: the reference (RefWidth x
 * RefHeight, RefPitch bytes a row; NULL: none, only the passes are told apart). Tiles: TilesX * TilesY entries
 * (w64rj_tiles_of); Gpu4, Ref4: (Width / 4) * (Height / 4) words, Mask4 as many bytes (each may be NULL).
 */
static __inline void w64rj_tiles_of(ULONG Width, ULONG Height, ULONG *TilesX, ULONG *TilesY)
{
    *TilesX = (Width + W64RJ_TILE_SIZE - 1) / W64RJ_TILE_SIZE;
    *TilesY = (Height + W64RJ_TILE_SIZE - 1) / W64RJ_TILE_SIZE;
}

/* pixels X0..X1 of one row into N (as w64rj_classify and w64rj_count, pixel by pixel). The common case -- both
   passes and the reference the same word, not the sentinel -- is counted in bulk: (B0) the comparison pixel by
   pixel, three times over, was the loop's slowest part (1.8 s a replay) */
static __inline void w64rj_span(const ULONG *R1, const ULONG *R2, const ULONG *RR, ULONG X0, ULONG X1, ULONG Sentinel,
                                W64RJ_COUNTS *N)
{
    ULONG x, Same = 0, Diff, Alpha, Kind, P;

    for (x = X0; x < X1; x++) {
        P = R1[x];
        if (P == R2[x] && P != Sentinel && (RR == 0 || P == RR[x])) {
            Same++;                     /* exact (with a reference), or nothing to count (without) */
            continue;
        }
        Kind = w64rj_classify(P, R2[x], RR != 0 ? &RR[x] : 0, Sentinel, &Diff, &Alpha);
        w64rj_count(N, Kind, Diff, Alpha);
    }
    if (RR != 0) {
        N->Compared += Same;
        N->Exact += Same;
    }
}

static __inline void w64rj_add(W64RJ_COUNTS *To, const W64RJ_COUNTS *N)
{
    To->Compared += N->Compared;
    To->Exact += N->Exact;
    To->Near += N->Near;
    To->Different += N->Different;
    To->Tainted += N->Tainted;
    To->Unwritten += N->Unwritten;
    To->AlphaDiff += N->AlphaDiff;
    if (N->MaxDiff > To->MaxDiff) {
        To->MaxDiff = N->MaxDiff;
    }
}

/* the counts the verdict needs: the whole picture (the sum of its tiles) and each tile. Tiles: TilesX * TilesY
   entries (w64rj_tiles_of); their CRCs and the draws' counts are left 0 (w64rj_compare_extras) */
static __inline void w64rj_compare_counts(const W64RJ_HEADER *H, const UCHAR *T1, const UCHAR *T2, const UCHAR *Ref,
                                          ULONG RefWidth, ULONG RefHeight, ULONG RefPitch, W64RJ_COMPARE *C,
                                          W64RJ_TILE *Tiles)
{
    ULONG W = H->TargetWidth, Ht = H->TargetHeight, y, i, k, t;
    UCHAR *Z = (UCHAR *)C;

    for (i = 0; i < sizeof(*C); i++) {
        Z[i] = 0;
    }
    if (Ref != 0) {
        W = RefWidth < W ? RefWidth : W;
        Ht = RefHeight < Ht ? RefHeight : Ht;
    }
    C->Width = W;
    C->Height = Ht;
    w64rj_tiles_of(W, Ht, &C->TilesX, &C->TilesY);
    for (i = 0; i < C->TilesX * C->TilesY; i++) {
        Z = (UCHAR *)&Tiles[i];
        for (k = 0; k < sizeof(Tiles[i]); k++) {
            Z[k] = 0;
        }
    }

    /* every pixel, tile by tile; the whole picture is their sum */
    for (y = 0; y < Ht; y++) {
        const ULONG *R1 = (const ULONG *)(T1 + (ULONG64)y * H->TargetStride);
        const ULONG *R2 = (const ULONG *)(T2 + (ULONG64)y * H->TargetStride);
        const ULONG *RR = Ref != 0 ? (const ULONG *)(Ref + (ULONG64)y * RefPitch) : 0;
        W64RJ_TILE *Row = &Tiles[(y / W64RJ_TILE_SIZE) * C->TilesX];

        for (t = 0; t < C->TilesX; t++) {
            ULONG X0 = t * W64RJ_TILE_SIZE, X1 = X0 + W64RJ_TILE_SIZE < W ? X0 + W64RJ_TILE_SIZE : W;

            w64rj_span(R1, R2, RR, X0, X1, H->Sentinel, &Row[t].N);
        }
    }
    for (i = 0; i < C->TilesX * C->TilesY; i++) {
        w64rj_add(&C->All, &Tiles[i].N);
    }
}

/* what only the files need: each drawn draw's counts (its rectangle: with N full-screen draws, N more passes over
   the picture), the tiles' CRCs and the 4x reductions (C and Tiles from w64rj_compare_counts; Gpu4, Ref4: (Width /
   4) * (Height / 4) words, Mask4 as many bytes, each may be NULL) */
static __inline void w64rj_compare_extras(const W64RJ_HEADER *H, const W64RJ_A1INFO *I, const UCHAR *T1,
                                          const UCHAR *T2, const UCHAR *Ref, ULONG RefPitch, W64RJ_COMPARE *C,
                                          W64RJ_TILE *Tiles, ULONG *Gpu4, ULONG *Ref4, UCHAR *Mask4)
{
    ULONG W = C->Width, Ht = C->Height, x, y, k, i, Diff, Alpha;
    ULONG W4, H4;

    /* the drawn draws' rectangles */
    for (i = 0; I != 0 && i < I->Draws && i < W64RJ_A1_DRAWS; i++) {
        const W64RJ_A1DRAW *D = &I->Draw[i];
        ULONG X1 = D->X1 < W ? D->X1 : W, Y1 = D->Y1 < Ht ? D->Y1 : Ht;

        if (!(D->Flags & W64RJ_D_DRAWN) || (D->Flags & W64RJ_D_OFFSCREEN) || D->X0 >= X1) {
            continue;
        }
        for (y = D->Y0; y < Y1; y++) {
            w64rj_span((const ULONG *)(T1 + (ULONG64)y * H->TargetStride),
                       (const ULONG *)(T2 + (ULONG64)y * H->TargetStride),
                       Ref != 0 ? (const ULONG *)(Ref + (ULONG64)y * RefPitch) : 0, D->X0, X1, H->Sentinel,
                       &C->Draw[i]);
        }
    }

    /* the tiles' CRCs */
    for (k = 0; k < C->TilesX * C->TilesY; k++) {
        ULONG X0 = (k % C->TilesX) * W64RJ_TILE_SIZE, Y0 = (k / C->TilesX) * W64RJ_TILE_SIZE;
        ULONG Tw = W - X0 < W64RJ_TILE_SIZE ? W - X0 : W64RJ_TILE_SIZE;
        ULONG Th = Ht - Y0 < W64RJ_TILE_SIZE ? Ht - Y0 : W64RJ_TILE_SIZE;

        Tiles[k].Crc1 = Tiles[k].CrcRef = 0;
        for (y = Y0; y < Y0 + Th; y++) {
            Tiles[k].Crc1 = w64rj_crc32(Tiles[k].Crc1, T1 + (ULONG64)y * H->TargetStride + X0 * 4, (ULONG64)Tw * 4);
            if (Ref != 0) {
                Tiles[k].CrcRef = w64rj_crc32(Tiles[k].CrcRef, Ref + (ULONG64)y * RefPitch + X0 * 4, (ULONG64)Tw * 4);
            }
        }
    }
    /* the 4x reduction */
    W4 = W / W64RJ_REDUCE;
    H4 = Ht / W64RJ_REDUCE;
    for (y = 0; y < H4; y++) {
        for (x = 0; x < W4; x++) {
            ULONG S1[4] = { 0, 0, 0, 0 }, SR[4] = { 0, 0, 0, 0 }, n = 0, a, b, c;

            for (b = 0; b < W64RJ_REDUCE; b++) {
                ULONG Yy = y * W64RJ_REDUCE + b;
                const ULONG *R1 = (const ULONG *)(T1 + (ULONG64)Yy * H->TargetStride) + x * W64RJ_REDUCE;
                const ULONG *R2 = (const ULONG *)(T2 + (ULONG64)Yy * H->TargetStride) + x * W64RJ_REDUCE;
                const ULONG *RR = Ref != 0 ? (const ULONG *)(Ref + (ULONG64)Yy * RefPitch) + x * W64RJ_REDUCE : 0;

                for (a = 0; a < W64RJ_REDUCE; a++) {
                    for (c = 0; c < 4; c++) {
                        S1[c] += (R1[a] >> (8 * c)) & 0xFF;
                        if (RR != 0) {
                            SR[c] += (RR[a] >> (8 * c)) & 0xFF;
                        }
                    }
                    n += w64rj_classify(R1[a], R2[a], RR != 0 ? &RR[a] : 0, H->Sentinel, &Diff, &Alpha) == 2;
                }
            }
            if (Gpu4 != 0) {
                Gpu4[y * W4 + x] = (S1[0] + 8) / 16 | (S1[1] + 8) / 16 << 8 | (S1[2] + 8) / 16 << 16 |
                                   (S1[3] + 8) / 16 << 24;
            }
            if (Ref4 != 0) {
                Ref4[y * W4 + x] = (SR[0] + 8) / 16 | (SR[1] + 8) / 16 << 8 | (SR[2] + 8) / 16 << 16 |
                                   (SR[3] + 8) / 16 << 24;
            }
            if (Mask4 != 0) {
                Mask4[y * W4 + x] = (UCHAR)(n >= 16 ? 255 : n * 16);
            }
        }
    }
}

/* both: the counts and what the files need */
static __inline void w64rj_compare(const W64RJ_HEADER *H, const W64RJ_A1INFO *I, const UCHAR *T1, const UCHAR *T2,
                                   const UCHAR *Ref, ULONG RefWidth, ULONG RefHeight, ULONG RefPitch,
                                   W64RJ_COMPARE *C, W64RJ_TILE *Tiles, ULONG *Gpu4, ULONG *Ref4, UCHAR *Mask4)
{
    w64rj_compare_counts(H, T1, T2, Ref, RefWidth, RefHeight, RefPitch, C, Tiles);
    w64rj_compare_extras(H, I, T1, T2, Ref, RefPitch, C, Tiles, Gpu4, Ref4, Mask4);
}

/* a tile's letter in the summary's map */
static __inline char w64rj_tile_letter(const W64RJ_COUNTS *N)
{
    if (N->Unwritten != 0) {
        return '!';                     /* a pass left pixels unwritten */
    }
    if (N->Compared == 0) {
        return N->Tainted != 0 ? ':' : ' ';     /* nothing comparable (tainted), or no reference */
    }
    if (N->Different != 0) {
        return 'x';
    }
    return N->Near != 0 ? '-' : '.';
}

/* the verdict: 1 when something was compared (at least 4096 pixels) and at most 1 in 1000 of it differs by more
   than 1; 2 when, more strictly, nothing does */
static __inline ULONG w64rj_a1_verdict(const W64RJ_COUNTS *All)
{
    if (All->Compared < 4096 || All->Unwritten != 0) {
        return 0;
    }
    if (All->Different == 0) {
        return 2;
    }
    return (ULONG64)All->Different * 1000 <= All->Compared ? 1 : 0;
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* step B0: the running statistics of the loop (every Nth frame replayed)                                           */

typedef struct W64RJ_RANGE {
    ULONG   N, Min, Max;
    ULONG64 Sum;
} W64RJ_RANGE;

static __inline void w64rj_range_add(W64RJ_RANGE *R, ULONG V)
{
    if (R->N == 0 || V < R->Min) {
        R->Min = V;
    }
    if (V > R->Max) {
        R->Max = V;
    }
    R->N++;
    R->Sum += V;
}

static __inline ULONG w64rj_range_avg(const W64RJ_RANGE *R)
{
    return R->N != 0 ? (ULONG)(R->Sum / R->N) : 0;
}

/* why the loop stopped */
#define W64RJ_STOP_FAULT        1u      /* the job faulted (an address, a fatal stream error) */
#define W64RJ_STOP_TIMEOUT      2u      /* the job did not finish within its timeout */
#define W64RJ_STOP_FAILED       3u      /* it could not be run (the job refused, no memory, the GPU not ready) */
#define W64RJ_STOP_OFF          4u      /* switched off */

#define W64RJ_WHYS              16u

typedef struct W64RJ_LOOP {
    ULONG   Every;                      /* N */
    ULONG   Jobs;                       /* escapes with a job */
    ULONG   Replays;                    /* jobs run */
    ULONG   Busy;                       /* jobs dropped: the previous one still ran */
    ULONG   Refused[W64RJ_WHYS];        /* the UMD's reasons for no job (Why; the last entry: any larger) */
    ULONG   Verdict[3];                 /* w64rj_a1_verdict's of the replays run */
    ULONG   NoReference;                /* replays without the presented image (compared with nothing) */
    ULONG   SurfacesWanted, SurfacesRead;   /* surface records, and those filled from the surface */
    ULONG   WorstDifferent, WorstFrame, LastFrame;
    ULONG64 Compared, Different, Tainted;   /* over all replays */
    W64RJ_RANGE CaptureUs, BuildUs, SendUs; /* the UMD's: capture on the present path, build, the job's escape */
    W64RJ_RANGE SetupUs, GpuUs, CompareUs;  /* the miniport's: buffers made and loaded, the GPU, read back and compared */
    W64RJ_RANGE RefMs, SurfMs;          /* the reference and the surfaces copied, after the mark */
    /* the set-up and the read-back in parts: address space, buffers and heap made (or found, kept); the wait for the
       mark's surface copies; the job loaded (records, relocations) and the caches cleaned; the targets' caches
       invalidated and read back; the comparison (and A1's files) */
    W64RJ_RANGE AllocUs, WaitUs, LoadUs, ReadUs, CmpUs;
    ULONG   Kept;                       /* replays in a kept address space (UmdConfig KEEP) */
    ULONG   OnePass;                    /* replays drawn once (nothing stood in) */
    ULONG   Imported, ImportFailed, ImportMoved;    /* surfaces mapped in place; not (copied instead); moved meanwhile */
    ULONG   Unverified;                 /* one-pass replays with a surface not read (or moved): no verdict counted */
    /* cut 1 (UmdConfig SHOW): what became of putting each replay on the panel, by the miniport's outcome (1 shown,
       2 late, 3 hidden, 4 size, 5 timeout, 6 no adapter) and its reasons for not trying (1..5); the shown ones whose
       panel read back as written; the time to write the panel and to read it back */
    ULONG   ShowOutcome[8], ShowRefused[8];
    /* the A2 follow-up: surfaces the marks locked from the UMD's addresses, those they could not (and the first
       status of such a failure), those sent without an address */
    ULONG   Pinned, PinFailed, PinNoAddress;
    LONG    PinStatus;
    ULONG   ShowMatched;
    W64RJ_RANGE ShowWriteUs, ShowReadUs;
    /* the r163 follow-up (the miniport's RPL_SC_* and RPL_SRC_*): the replays by how their surfaces of other processes
       changed between the mark, the present and the scanout, and by what the GPU read of them; the verdicts by each
       (verdicts counted only); the fair verdicts (no surface, or one the same throughout and read as at the mark),
       the replays with a verdict left out of them, and those not judged (not the marked frame's); one surface CRC's
       time at the mark; the pins the time bound let go */
    ULONG   SurfClass[5], SrcClass[6];
    ULONG   ClassVerdict[5][3], SrcVerdict[6][3];
    ULONG   Fair[3], Unfair, NotJudged;
    W64RJ_RANGE CrcUs;
    ULONG   PinsTimedOut;
    /* the set-up's first part in parts: the interface and space, the surfaces mapped in place (of it: their caches
       cleaned), the buffers made or found, the heap made or reset */
    W64RJ_RANGE OpenUs, ImportUs, ImportCleanUs, BuffersUs, HeapUs;
    /* the load in parts: records and relocations; data copied, left in a kept buffer (the same CRC), filled, and the
       caches cleaned (KiB) */
    W64RJ_RANGE LoadedUs, CopiedKb, SameKb, FilledKb, CleanKb;
    /* cut 1 after r164: shows tried after later flips, those whose last flip had the reference picture (and so went
       to the panel), and the check time */
    ULONG   ShowChecked, ShowSame;
    W64RJ_RANGE ShowSameUs;
    ULONG   Stopped;                    /* W64RJ_STOP_*, 0: running */
    LONG    StopStatus, StopJobStatus;
    ULONG   StopFault, StopFrame, StopStage;
    ULONG64 StopFaultAddress;
} W64RJ_LOOP;

/* one replay's outcome, into the loop's statistics; returns W64RJ_STOP_* when the loop must stop (0: go on).
   Stage: W64RJ_S_* reached; Status, JobStatus, Fault, FaultAddress as W64RJ_RESULT; All: the comparison's counts
   (NULL: none made); HaveRef: compared with the presented image */
static __inline ULONG w64rj_loop_replay(W64RJ_LOOP *L, ULONG Frame, LONG Stage, LONG Status, LONG JobStatus,
                                        ULONG Fault, ULONG64 FaultAddress, const W64RJ_COUNTS *All, int HaveRef)
{
    ULONG Stop = 0, V;

    L->Replays++;
    L->LastFrame = Frame;
    if (JobStatus == (LONG)0xC00000B5 /* STATUS_IO_TIMEOUT */) {
        Stop = W64RJ_STOP_TIMEOUT;
    } else if (JobStatus != 0 || FaultAddress != 0) {
        Stop = W64RJ_STOP_FAULT;
    } else if (Stage != W64RJ_S_DONE || Status != 0) {
        Stop = W64RJ_STOP_FAILED;
    }
    if (All != 0 && Stop == 0) {
        V = w64rj_a1_verdict(All);
        L->Verdict[V]++;
        L->Compared += All->Compared;
        L->Different += All->Different;
        L->Tainted += All->Tainted;
        if (All->Different >= L->WorstDifferent) {
            L->WorstDifferent = All->Different;
            L->WorstFrame = Frame;
        }
        L->NoReference += !HaveRef;
    }
    if (Stop != 0 && L->Stopped == 0) {
        L->Stopped = Stop;
        L->StopStatus = Status;
        L->StopJobStatus = JobStatus;
        L->StopFault = Fault;
        L->StopFaultAddress = FaultAddress;
        L->StopFrame = Frame;
        L->StopStage = (ULONG)Stage;
    }
    return Stop;
}

static __inline void w64rj_loop_refused(W64RJ_LOOP *L, ULONG Why)
{
    L->Refused[Why < W64RJ_WHYS ? Why : W64RJ_WHYS - 1]++;
}

#endif

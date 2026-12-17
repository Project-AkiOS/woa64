/*
 * band_test.c: host test of the scanout's block skipping (W64_SCHED_SKIP_SAME): BlockHash and BandCopy, taken out of
 * Woa64Wddm.c by run.sh, copy frames of two flip buffers with small and large changes onto a model panel, which
 * must equal each frame exactly.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arm_acle.h>
typedef unsigned int ULONG; typedef long LONG; typedef unsigned long long ULONG64; typedef unsigned char UCHAR;
typedef long long SSIZE_T; typedef unsigned char BOOLEAN; typedef void VOID;
#define TRUE 1
#define FALSE 0
#define W64_BLOCKS_MAX 2048u
#define __crc32cd __crc32cd
#define __crc32cw __crc32cw
typedef struct { LONG left, top, right, bottom; } RECT;
typedef struct { ULONG DeskWidth, DeskHeight; LONG PanelSeq; } DISP, *PWOA64_DISPLAY;
typedef struct { PWOA64_DISPLAY Dev; ULONG64 *BlockHash; } W64_FULL;
static UCHAR *Panel; static LONG PanelPitch;
static void Woa64FbCopyRect(PWOA64_DISPLAY Dev, const UCHAR *Va, LONG Pitch, const RECT *R)
{
    Dev->PanelSeq++;
    for (LONG y = R->top; y < R->bottom; y++)
        memcpy(Panel + (size_t)y * PanelPitch, Va + (size_t)y * Pitch, Dev->DeskWidth * 4);
}
#include "extract.c"
int main(void)
{
    DISP D = { 1440, 3200, 0 }; W64_FULL F = { &D, calloc(W64_BLOCKS_MAX, 8) };
    LONG Pitch = 1440 * 4 + 256; PanelPitch = 1440 * 4;
    UCHAR *A = malloc((size_t)Pitch * 3200), *B = malloc((size_t)Pitch * 3200);
    Panel = calloc((size_t)PanelPitch, 3200);
    int fails = 0; srand(7);
    for (size_t i = 0; i < (size_t)Pitch * 3200; i++) A[i] = (UCHAR)rand();
    memcpy(B, A, (size_t)Pitch * 3200);
    for (int frame = 0; frame < 60; frame++) {
        UCHAR *S = (frame & 1) ? B : A;      /* two flip buffers */
        /* change a few random pixels, some in the last word of a row, some in a block's last row */
        int k = frame % 7;
        for (int c = 0; c < k; c++) {
            int y = rand() % 3200, x = (c == 0) ? 1439 : rand() % 1440;
            S[(size_t)y * Pitch + x * 4 + (rand() & 3)] ^= 1 + (rand() & 0x7f);
        }
        if (frame == 30) memset(S + (size_t)100 * Pitch, 0x55, (size_t)Pitch * 400);
        ULONG Calls = 0, AllRed = 0, c2, r2;
        /* four bands as ScanoutBands cuts them (step 800, multiple of 4) */
        for (int b = 0; b < 4; b++) {
            RECT R = { 0, b * 800, 1440, b == 3 ? 3200 : (b + 1) * 800 };
            BandCopy(&F, S, Pitch, &R, frame != 0, &c2, &r2);
            Calls += c2; AllRed += r2;
        }
        for (int y = 0; y < 3200; y++)
            if (memcmp(Panel + (size_t)y * PanelPitch, S + (size_t)y * Pitch, 1440 * 4)) { fails++; printf("frame %d row %d differs\n", frame, y); break; }
        printf("frame %d: %u copies, %u blocks redrawn\n", frame, Calls, AllRed);
        /* the other buffer gets this frame's content next time (dwm redraws what changed): copy */
        memcpy((frame & 1) ? A : B, S, (size_t)Pitch * 3200);
    }
    printf(fails ? "band test FAILED\n" : "band test passed\n");
    return fails != 0;
}

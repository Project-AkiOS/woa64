/*
 * w64umd_esc.h: what Woa64GpuUmd.dll and the miniport (Woa64Display, full WDDM mode) tell each other: the census of
 * the Direct3D DDI calls made in one process and its stage-2 report (escapes), the configuration the miniport hands
 * the UMD (UMDRIVERPRIVATE), and the file the miniport writes them to. Shared by the UMD, the miniport and census.py;
 * Windows types only (user or kernel headers come first).
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * The UMD sends one W64UMD_CENSUS (pfnEscapeCb, the runtime's device, no context) right after each device is
 * created, when a device is destroyed, and at most every 4 s while DDI calls come in, each followed by the report in
 * W64UMD_CHUNKs. Each one is a complete snapshot of the process: the miniport keeps the latest per process, traces a
 * summary late in the boot and writes everything to a file.
 *
 * Slot numbers (W64UMD_ENTRY):
 *   0x000 + i  entry i of the device function table the runtime negotiated (i = byte offset / 8), so the same
 *              number is the same DDI only for the same Interface (DevInterface)
 *   0x100 + i  entry i of the DXGI base function table (DXGI1_3_DDI_BASE_FUNCTIONS layout)
 *   0x180 + i  adapter function i (D3D10_2DDI_ADAPTERFUNCS order) and W64UMD_SLOT_* events
 */
#ifndef W64UMD_ESC_H
#define W64UMD_ESC_H

#define W64UMD_ESC_CODE         0x55343657u     /* "W64U": first ULONG of the private data, no WARP escape uses it */
#define W64UMD_ESC_VERSION      1u

#define W64UMD_SLOT_DEVICE      0x000u
#define W64UMD_SLOT_DXGI        0x100u
#define W64UMD_SLOT_ADAPTER     0x180u          /* + 0..4: CalcPrivateDeviceSize .. GetCaps */
#define W64UMD_SLOT_OPENADAPTER 0x185u          /* OpenAdapter10_2 itself */

#define W64UMD_MAX_ENTRIES      192u
#define W64UMD_MAX_SEQ          64u
#define W64UMD_MAX_CAPS         16u
#define W64UMD_MAX_VERSIONS     4u

/* entry: slot (10 bits) << 22 | count (22 bits, saturating) */
#define W64UMD_ENTRY(slot, count)   (((ULONG)(slot) << 22) | ((count) > 0x3FFFFFu ? 0x3FFFFFu : (ULONG)(count)))
#define W64UMD_ENTRY_SLOT(e)        ((ULONG)(e) >> 22)
#define W64UMD_ENTRY_COUNT(e)       ((ULONG)(e) & 0x3FFFFFu)

/* Flags */
#define W64UMD_F_MIXED          0x01u   /* devices of more than one Interface: device slot counts are mixed */
#define W64UMD_F_UNWRAPPED      0x02u   /* a table was left as the rasterizer filled it (no variant left, unknown
                                           Interface): its calls are not counted */
#define W64UMD_F_TRUNCATED      0x04u   /* more non-zero slots than W64UMD_MAX_ENTRIES */
#define W64UMD_F_FINAL          0x08u   /* sent from DestroyDevice */
#define W64UMD_F_FL10           0x10u   /* cap 0x82 was answered masked to 10_0 and 9_x (W64UMD_CFG_FL10) */
#define W64UMD_F_OBSERVING      0x20u   /* stage 2 observers on (a report follows each census) */

typedef struct W64UMD_CAP {
    UCHAR   Type;                       /* D3D10_2DDICAPS_TYPE (low 8 bits) */
    UCHAR   Ok;                         /* 1: S_OK */
    USHORT  DataSize;
    ULONG   Value;                      /* the first ULONG of the answer (0 when it failed or was smaller) */
} W64UMD_CAP;

typedef struct W64UMD_CENSUS {
    ULONG   Code;                       /* 0x00 W64UMD_ESC_CODE */
    ULONG   Version;                    /* 0x04 W64UMD_ESC_VERSION */
    ULONG   Size;                       /* 0x08 sizeof(W64UMD_CENSUS) */
    ULONG   Flags;                      /* 0x0C W64UMD_F_* */
    ULONG   OpenInterface;              /* 0x10 what the runtime gave OpenAdapter10_2 (first time) */
    ULONG   OpenVersion;                /* 0x14 */
    ULONG   DevInterface;               /* 0x18 the last CreateDevice */
    ULONG   DevVersion;                 /* 0x1C */
    ULONG   DevFlags;                   /* 0x20 */
    LONG    DevHr;                      /* 0x24 the rasterizer's answer */
    ULONG64 Versions[W64UMD_MAX_VERSIONS]; /* 0x28 what GetSupportedVersions offered (first time) */
    ULONG   NumVersions;                /* 0x48 */
    ULONG   NumCaps;                    /* 0x4C */
    ULONG   Devices;                    /* 0x50 created */
    ULONG   DevicesDestroyed;           /* 0x54 */
    ULONG   DevTableSlots;              /* 0x58 entries of the last device table wrapped */
    ULONG   NullDevSlots;               /* 0x5C ... of them NULL (not implemented by the rasterizer) */
    ULONG   DxgiTableSlots;             /* 0x60 */
    ULONG   NullDxgiSlots;              /* 0x64 */
    ULONG   Sends;                      /* 0x68 this one included */
    ULONG   NumEntries;                 /* 0x6C */
    ULONG64 TotalCalls;                 /* 0x70 every counted call */
    ULONG   Build;                      /* 0x78 W64UMD_BUILD of the DLL */
    ULONG   NumSeq;                     /* 0x7C */
    W64UMD_CAP Caps[W64UMD_MAX_CAPS];   /* 0x80 GetCaps types in order of first query */
    USHORT  Seq[W64UMD_MAX_SEQ];        /* 0x100 slots of the process's first calls, in order */
    ULONG   Entries[W64UMD_MAX_ENTRIES]; /* 0x180 W64UMD_ENTRY, ascending slot */
} W64UMD_CENSUS;                        /* 0x480 */

/*
 * Stage 2: the process's report (w64umd_report.h; opaque to the miniport), sent with the census in pieces of at most
 * W64UMD_CHUNK_DATA bytes, in order, each one escape with Version W64UMD_ESC_CHUNK. A report is complete when the
 * piece ending at Total arrived; the miniport keeps the latest complete one of each process.
 */
#define W64UMD_ESC_CHUNK        2u
#define W64UMD_CHUNK_DATA       0xFE0u          /* a whole escape is at most 4 KiB */
#define W64UMD_REPORT_LIMIT     0x10000u        /* the miniport refuses a larger Total */

typedef struct W64UMD_CHUNK {
    ULONG   Code;                       /* 0x00 W64UMD_ESC_CODE */
    ULONG   Version;                    /* 0x04 W64UMD_ESC_CHUNK */
    ULONG   Size;                       /* 0x08 this escape: the header and Length bytes */
    ULONG   Generation;                 /* 0x0C the report's number in the process (counts up) */
    ULONG   Total;                      /* 0x10 the report's bytes */
    ULONG   Offset;                     /* 0x14 of this piece in the report */
    ULONG   Length;                     /* 0x18 */
    ULONG   Reserved;                   /* 0x1C */
    /* Length bytes follow */
} W64UMD_CHUNK;                         /* 0x20 */

/*
 * Stage 3 step A: a replay job (..\umd\w64rj.h) for the miniport to run on the Mali, sent once by dwm.exe's UMD with
 * the census that follows its build, in W64UMD_CHUNKs of Version W64UMD_ESC_REPLAY (Generation 1, Total = the job's
 * bytes). Total 0: the UMD could not build one, Reserved says why (w64u_replay_a1's reasons: 1 the compiler was not
 * ready, 4 memory, 5 no room or a bad capture, 6 the job's finish, 10 nothing drawable or no capture; 7 an exception,
 * 8 unknown, 9 no compile thread). The miniport runs the first complete job of the boot only.
 */
#define W64UMD_ESC_REPLAY       3u
#define W64UMD_REPLAY_LIMIT     0x400000u       /* W64RJ_MOST */

/*
 * Step A1: the frame the replay job draws was captured; sent by dwm.exe's UMD from that frame's present, before the
 * present goes on (so before its flip). The miniport keeps the image that flip shows, the reference the job's
 * result is compared with. Once per boot.
 */
#define W64UMD_ESC_MARK         4u
#define W64UMD_MARK_SURFACES    8u

typedef struct W64UMD_MARK {
    ULONG   Code;                       /* 0x00 W64UMD_ESC_CODE */
    ULONG   Version;                    /* 0x04 W64UMD_ESC_MARK */
    ULONG   Size;                       /* 0x08 sizeof(W64UMD_MARK) */
    ULONG   Frame;                      /* 0x0C the captured frame's number (W64RJ_HEADER.Frame) */
    ULONG64 TickMs;                     /* 0x10 */
    ULONG   Surfaces;                   /* 0x18 step A2: surfaces the frame read that the miniport reads ... */
    ULONG   Target;                     /* 0x1C the frame's target: its allocation's kernel handle when the UMD knows it
                                           (0: not known), so the miniport need not wait for the frame's flip to
                                           know which flip buffer the frame is drawn over */
    ULONG   Km[W64UMD_MARK_SURFACES];   /* 0x20 ... their allocations' kernel handles: the miniport copies them now,
                                           for the job's W64RJ_R_SURFACE records */
    /* the A2 follow-up (r160: such a surface is in no segment, only in its backing store, which the rasterizer
       reaches through its lock): Va[i] is surface i's address in the sending process, from a lock the UMD holds
       while the escape runs (0: no lock); the miniport locks those pages for as long as it reads them. A miniport
       that knows only the first 0x30 bytes refuses this size: the UMD then sends those */
    ULONG64 Va[W64UMD_MARK_SURFACES];   /* 0x40 */
} W64UMD_MARK;                          /* 0x80 */
#define W64UMD_MARK_SIZE_A2     0x40u   /* the mark without Va */

/*
 * Step A2: what the miniport knows of an allocation the process opened (a shared surface of another process), asked
 * by dwm.exe's UMD from its OpenResource; the miniport writes the answer into the escape's data.
 */
#define W64UMD_ESC_SURFACE      5u

typedef struct W64UMD_SURFACE {
    ULONG   Code;                       /* 0x00 W64UMD_ESC_CODE */
    ULONG   Version;                    /* 0x04 W64UMD_ESC_SURFACE */
    ULONG   Size;                       /* 0x08 sizeof(W64UMD_SURFACE) */
    ULONG   Km;                         /* 0x0C in: the allocation's kernel handle, as the process opened it */
    LONG    Status;                     /* 0x10 out: NTSTATUS, 0 described (left as sent: an older miniport) */
    ULONG   Width, Height, Pitch;       /* 0x14 */
    ULONG   Bpp;                        /* 0x20 bytes a pixel */
    ULONG   Format;                     /* 0x24 DXGI_FORMAT */
    ULONG   Segment;                    /* 0x28 where the miniport reads it: 1 aperture, 0x100 system memory */
    ULONG   Reserved;                   /* 0x2C */
} W64UMD_SURFACE;                       /* 0x30 */

/*
 * Step B0 (UmdConfig W64UMD_CFG_REPLAY_LOOP): every Nth frame of dwm captured and replayed for the whole boot. Each
 * job is sent from the present that follows its build in one escape that names it in the sending process (the
 * miniport copies it in the escape); Bytes 0: the UMD could not build it, Why says why. The miniport answers in
 * Answer; anything but ACCEPTED or BUSY ends the loop.
 */
#define W64UMD_ESC_JOB          6u
#define W64UMD_JOB_ACCEPTED     1
#define W64UMD_JOB_BUSY         2       /* the previous job still runs: this one dropped */
#define W64UMD_JOB_STOPPED      3       /* the loop stopped (a fault, a timeout, switched off): no more */
#define W64UMD_JOB_REFUSED      4       /* malformed */

typedef struct W64UMD_JOB {
    ULONG   Code;                       /* 0x00 W64UMD_ESC_CODE */
    ULONG   Version;                    /* 0x04 W64UMD_ESC_JOB */
    ULONG   Size;                       /* 0x08 sizeof(W64UMD_JOB) */
    ULONG   Why;                        /* 0x0C Bytes 0: why not built (as W64UMD_ESC_REPLAY's) */
    ULONG64 Data;                       /* 0x10 the job's address in the sending process */
    ULONG   Bytes;                      /* 0x18 at most W64UMD_REPLAY_LIMIT */
    ULONG   Frame;                      /* 0x1C */
    ULONG   CaptureUs;                  /* 0x20 the capture's own time on the present path (draws and present) */
    ULONG   BuildUs;                    /* 0x24 the build on the compile thread */
    ULONG   SendUs;                     /* 0x28 the previous job's escape, as the UMD timed it */
    LONG    Answer;                     /* 0x2C out: W64UMD_JOB_* (0: not answered) */
} W64UMD_JOB;                           /* 0x30 */

/*
 * Configuration the miniport gives the UMD: QueryAdapterInfo(UMDRIVERPRIVATE) with an output of at least
 * W64UMD_CFG_QUERY_SIZE bytes (the rasterizer asks for 12) gets, after the rasterizer's three ULONGs, ULONG [4] =
 * W64UMD_CFG_MAGIC and ULONG [5] = the service's Parameters\UmdConfig (REG_DWORD, absent: 0).
 */
#define W64UMD_CFG_QUERY_SIZE   0x20u
#define W64UMD_CFG_MAGIC        0x43343657u     /* "W64C" */
#define W64UMD_CFG_FL10         0x01u   /* announce feature level 10_0 at most (cap 0x82 masked), still the
                                           rasterizer underneath */
#define W64UMD_CFG_NO_COMPILE   0x02u   /* no in-process shader compile */
#define W64UMD_CFG_NO_OBSERVE   0x04u   /* counting only (stage 1): no observers, no report */
#define W64UMD_CFG_NO_REPLAY    0x08u   /* no replay job (stage 3): neither built by the UMD nor run by the miniport */
#define W64UMD_CFG_REPLAY_SOON  0x10u   /* the replay armed 30 s after boot instead of 120 s (tests) */
#define W64UMD_CFG_REPLAY_FILES 0x20u   /* the miniport writes the full-size images of A1 too (2 x 18 MB) */
#define W64UMD_CFG_REPLAY_LOOP  0x40u   /* step B0: every Nth frame replayed, the whole boot (no single A1 job) */
#define W64UMD_CFG_REPLAY_KEEP  0x80u   /* with LOOP: the miniport keeps its GPU address space, buffers and heap
                                           across replays and maps shared surfaces in place; the job draws once
                                           where nothing stands in (the B1 groundwork) */
#define W64UMD_CFG_REPLAY_SHOW  0x10000u    /* with LOOP and KEEP (cut 1): a replay that is complete and verified
                                               (verdict 1 or 2, every pixel compared, nothing stood in or moved) is
                                               put on the panel once, when the panel still shows its frame's flip */
#define W64UMD_CFG_REPLAY_SNAP  0x20000u    /* with LOOP and KEEP: the surfaces of other processes copied right after
                                               the mark (as without KEEP) and the job drawn from that copy, not from
                                               the live pages at the job's time; with or without it the verdict is
                                               also counted apart for the replays whose surfaces stayed the same from
                                               the mark to the frame's scanout and were read as they were then (a
                                               fair verdict while other processes draw) */
#define W64UMD_CFG_STEPB        0x80000u    /* with LOOP and KEEP (step B, stage 1): the job draws its frame over the
                                               earlier content of the frame's flip buffer (a preload draw from a copy
                                               the scanout keeps of each flip buffer), and the scanout of that flip
                                               puts the Mali's picture on the panel when it is ready in time and
                                               within 1 of the rasterizer's; the rasterizer still draws every frame */
#define W64UMD_CFG_STEPB_MARK   0x100000u   /* with STEPB: a green square at the panel's top right on Mali frames */
#define W64UMD_CFG_INPLACE      0x400000u   /* with STEPB and DIRECT: the job draws over its target as it is (one target
                                               a flip buffer, kept by the miniport between that buffer's frames) and
                                               only where the frame draws; no base buffer */
#define W64UMD_CFG_DIRECT       0x200000u   /* with STEPB (the direct path's first cut): the job is built and sent
                                               from its frame's present, not compared, and the scanout of that
                                               frame's flip waits a little for it and shows the Mali's picture when
                                               the whole frame was drawn by the job (W64RJ_F_WHOLE); otherwise the
                                               rasterizer's, as ever */
/* N: bits 8..15 of UmdConfig, 0 = 30 */
#define W64UMD_CFG_REPLAY_EVERY(c) ((((c) >> 8) & 0xFFu) != 0 ? (((c) >> 8) & 0xFFu) : 30u)

/*
 * What the miniport writes at each census dump (W64_UMD_DUMP1_S, W64_UMD_DUMP2_S): \??\C:\Data\Woa64Umd-<n>.bin
 * (the Data partition's root; \SystemRoot\Woa64Umd-<n>.bin when that fails). W64UMD_FILE, then Processes times
 * { W64UMD_FILE_PROC, the census (CensusBytes), the latest complete report (ReportBytes) }. Crc32 (the zlib one) is
 * over everything after the header.
 */
#define W64UMD_FILE_MAGIC       0x46343657u     /* "W64F" */
#define W64UMD_FILE_VERSION     1u

typedef struct W64UMD_FILE {
    ULONG   Magic;
    ULONG   Version;
    ULONG   Size;                       /* the whole file */
    ULONG   Crc32;
    ULONG   Dump;                       /* 1 or 2 */
    ULONG   Seconds;                    /* since the miniport's worker started */
    ULONG   Processes;
    ULONG   Reserved;
} W64UMD_FILE;                          /* 0x20 */

typedef struct W64UMD_FILE_PROC {
    ULONG64 Name;                       /* the first 8 characters of the process name */
    ULONG64 Pid;
    ULONG   Censuses;                   /* received */
    ULONG   Reports;                    /* complete reports received */
    ULONG   ChunkErrors;                /* pieces refused (out of order, too large, ...) */
    ULONG   CensusBytes;
    ULONG   ReportBytes;
    ULONG   Reserved;
} W64UMD_FILE_PROC;                     /* 0x28 */

#endif

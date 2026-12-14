/*
 * w64umd_esc.h: what Woa64GpuUmd.dll tells the miniport (Woa64Display, full WDDM mode) through an escape: the census
 * of the Direct3D DDI calls made in one process. Shared by the UMD and the miniport; Windows types only (user or
 * kernel headers come first).
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * The UMD sends one W64UMD_CENSUS (pfnEscapeCb, the runtime's device, no context) right after each device is
 * created, when a device is destroyed, and at most every 4 s while DDI calls come in. Each one is a complete
 * snapshot of the process's counters: the miniport keeps the latest per process and traces it late in the boot.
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

#endif

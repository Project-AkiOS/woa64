/*
 * w64cap.h: one captured frame of dwm.exe, everything the replay job of step A1 is built from (observe.c records it,
 * replay.c builds the job on the compile thread). Portable: the host tests make captures of their own.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Each draw keeps the pipeline state as it was at the draw: shaders and state objects by their census index (their
 * descriptions are copied in with the capture), and every bound buffer and texture by a snapshot, the resource's
 * content at the version the draw saw (a resource written between two draws of the frame has two). Content comes from
 * the UMD's shadows of what the process gave the rasterizer: initial data, UpdateSubresourceUP, what it wrote between
 * a Map and its Unmap, and copies between resources that have shadows. Resources the GPU writes (render targets,
 * depth, UAVs) and those of other processes (opened, shared) have no shadow: their snapshots are W64C_S_UNKNOWN.
 */
#ifndef W64CAP_H
#define W64CAP_H

#include "w64ddi.h"
#include "w64umd_report.h"

#define W64C_DRAWS          64u         /* draws a capture keeps (more: Cut) */
#define W64C_SNAPS          128u
#define W64C_BLENDS         32u         /* the census tables' sizes (observe.c) */
#define W64C_DEPTHS         16u
#define W64C_RASTERS        16u
#define W64C_SAMPLERS       32u
#define W64C_LAYOUTS        24u
#define W64C_SHADERS        160u
#define W64C_NONE           0xFFFFFFFFu /* no snapshot */

/* W64C_SNAP.Status */
#define W64C_S_EXACT        1u          /* every byte as the process gave it to the rasterizer */
#define W64C_S_ZEROED       2u          /* created without data and not written whole since: unwritten bytes taken as 0 */
#define W64C_S_UNKNOWN      3u          /* no content (no shadow, or written by something not shadowed) */
#define W64C_S_SURFACE      4u          /* a surface of another process (opened) the miniport reads at the replay: Km,
                                           W, H and Format as the miniport described it, no Data */
#define W64C_S_BASE         5u          /* step B: the target's earlier content (the job's W64RJ_B_BASE buffer), no
                                           Data; only the preload draw reads it */

typedef struct W64C_SNAP {
    ULONG   Id, Version;                /* the resource and its write count when the snapshot was taken */
    UCHAR   Status, Dim;                /* Dim: D3D10DDIRESOURCE_TYPE (1 buffer, 3 2D texture), 0xFF opened */
    USHORT  Format;                     /* DXGI_FORMAT (buffers: 0) */
    ULONG   W, H;                       /* texels (buffers: bytes, 1) */
    ULONG   Pitch;                      /* bytes a row of Data */
    ULONG   Bytes;                      /* of Data, 0: none */
    ULONG   Bind;                       /* D3D10_DDI_RESOURCE_BIND_FLAG */
    ULONG   Km;                         /* W64C_S_SURFACE: the allocation's kernel handle in this process */
    ULONG   Shape;                      /* W64C_SHAPE(samples, mip levels, array size) as created; 0 not known */
    UCHAR  *Data;
} W64C_SNAP;
#define W64C_SHAPE(s, m, a) ((ULONG)(s) << 16 | (ULONG)(m) << 8 | (ULONG)(a))
#define W64C_SHAPE_ONE      W64C_SHAPE(1, 1, 1)

typedef struct W64C_VIEW {
    ULONG   Snap;                       /* its resource's snapshot, W64C_NONE */
    USHORT  Format;                     /* the view's (the resource's when the view has none) */
    UCHAR   Dim, Pad;
} W64C_VIEW;

typedef struct W64C_BUF {
    ULONG   Snap, A, B;                 /* vertex buffers: stride, offset; constant buffers: first, count (vec4s) */
} W64C_BUF;

/* Draw[]: the frame's draws, clears (W64UMD_E_CLEAR_RTV: RtId and its view's size, the colour in BlendFactor) and
   writes into resources the GPU writes that no shadow follows (W64UMD_E_COPY, _COPY_REGION, _UPDATE, _DISCARD: RtId
   the resource written, RtFormat, RtW, RtH its own, A of a discard its rectangles, 0 all of it) */
typedef struct W64C_DRAW {
    UCHAR   Kind;                       /* W64UMD_E_DRAW* */
    UCHAR   Topology;                   /* D3D10_DDI_PRIMITIVE_TOPOLOGY */
    USHORT  Pad;
    ULONG   A, B, C, D;                 /* as W64UMD_EVENT: count, start, base vertex, instances; a copy (Kind
                                           W64UMD_E_COPY, _COPY_REGION): A 1, B the source's kernel handle (0: not
                                           known), C where it goes (x | y << 16), D bit 0 not the first subresource
                                           or a depth, bit 1 Sc[0] is the source rectangle (else all of it) */
    USHORT  Vs, Ps;                     /* shader index + 1 (W64U_CAPTURE.Shader), 0: none */
    USHORT  Layout, Blend, Depth, Raster;   /* census class + 1, 0: none (the default state) */
    float   BlendFactor[4];
    ULONG   SampleMask, StencilRef;
    W64C_BUF Vb[16];
    ULONG   Ib, IbFormat, IbOffset;     /* Ib: snapshot */
    W64C_BUF Cb[2][14];                 /* [0] vertex, [1] pixel */
    W64C_VIEW Srv[2][16];
    USHORT  Smp[2][16];                 /* sampler class + 1 */
    ULONG   Rtvs, RtId;                 /* RtId: the target's resource */
    USHORT  RtFormat, RtW, RtH, DsvFormat;  /* DsvFormat 0: no depth view */
    ULONG   Vps, Scs;
    W64D_VIEWPORT Vp[4];
    W64D_RECT Sc[4];
} W64C_DRAW;

/* a target of the process whose content may live on between jobs (W64RJ_R_KEPT): what names it (the serial is never
   used again, whatever becomes of the id) and how many frames had written it when this one began */
#define W64C_KEPT           16u
typedef struct W64C_KEEP {
    ULONG   Id, Serial, Gen;
} W64C_KEEP;

struct W64U_JOB;

typedef struct W64U_CAPTURE {
    ULONG   Frame;                      /* presents before it */
    ULONG   Draws, Cut;                 /* Cut: draws past W64C_DRAWS */
    ULONG   Snaps, SnapBytes, SnapsDropped; /* SnapsDropped: no room (their draws read W64C_S_UNKNOWN) */
    ULONG   Shadows, ShadowBytes, ShadowsRefused;   /* the shadows when it was taken */
    ULONG   CaptureUs;                  /* its own time on the present path (draws, clears, the present) */
    ULONG   OnePass;                    /* the job may draw once where nothing stands in (W64UMD_CFG_REPLAY_KEEP) */
    ULONG   Direct;                     /* W64UMD_CFG_DIRECT: nothing compares the target (no sentinel fill) */
    ULONG   StepB;                      /* W64UMD_CFG_STEPB: one pass, the target preloaded from the base buffer */
    ULONG   InPlace;                    /* W64UMD_CFG_INPLACE (with StepB): the preload reads the target itself */
    ULONG   NKept;
    W64C_KEEP Kept[W64C_KEPT];          /* the targets the frame writes, then those it only samples (their content
                                           W64C_S_UNKNOWN); left out: those something not in Draw[] wrote in this
                                           frame, or may write at any time (shared, unordered access, flip buffers) */
    W64C_DRAW Draw[W64C_DRAWS];
    W64C_SNAP Snap[W64C_SNAPS];
    W64UMD_BLEND   Blend[W64C_BLENDS];
    W64UMD_DEPTH   Depth[W64C_DEPTHS];
    W64UMD_RASTER  Raster[W64C_RASTERS];
    W64UMD_SAMPLER Sampler[W64C_SAMPLERS];
    W64UMD_LAYOUT  Layout[W64C_LAYOUTS];
    ULONG   NBlend, NDepth, NRaster, NSampler, NLayout, NShader;
    const struct W64U_JOB *Shader[W64C_SHADERS];   /* each shader's token stream and signatures (never freed) */
} W64U_CAPTURE;

/* replay.c's translations of D3D state into Mali descriptors (exported for the host test). 0: done; else why not
   (W64RJ_W_*). Blend: one BLEND descriptor (16 bytes) for render target 0 of an 8-bit target; Sampler: SAMPLER (32
   bytes), *Approx set when it is not exact (anisotropy); formats: the Mali format word (0: not handled) and the bytes
   of an element / texel */
int    w64u_a1_blend(const W64UMD_BLEND *Blend, const float Factor[4], void *Out);
void   w64u_a1_sampler(const W64UMD_SAMPLER *Sampler, void *Out, int *Approx);
ULONG  w64u_a1_texture_format(ULONG Dxgi, ULONG *Bytes);
ULONG  w64u_a1_attribute_format(ULONG Dxgi, ULONG *Bytes);

/* bytes a texel of a DXGI format (0: compressed, planar, unknown: not shadowed, not sampled) */
static __inline ULONG w64c_format_bytes(ULONG F)
{
    if (F >= 1 && F <= 4) return 16;            /* R32G32B32A32 */
    if (F >= 5 && F <= 8) return 12;            /* R32G32B32 */
    if (F >= 9 && F <= 22) return 8;            /* R16G16B16A16, R32G32, R32G8X24 and its views */
    if (F >= 23 && F <= 47) return 4;           /* R10G10B10A2 .. R24G8 and its views */
    if (F >= 48 && F <= 59) return 2;           /* R8G8, R16 */
    if (F >= 60 && F <= 65) return 1;           /* R8, A8 */
    if (F == 85 || F == 86) return 2;           /* B5G6R5, B5G5R5A1 */
    if (F >= 87 && F <= 93) return 4;           /* B8G8R8A8, B8G8R8X8, R10G10B10_XR_BIAS_A2 */
    if (F == 115) return 2;                     /* B4G4R4A4 */
    return 0;
}

#endif

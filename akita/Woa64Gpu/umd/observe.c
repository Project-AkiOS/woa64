/*
 * observe.c: stage 2 of Woa64GpuUmd, observe only. The rasterizer still does all the work; these observers read the
 * arguments of the DDI calls on their way to it (census.c calls w64u_observe from the thunk, before the call) and
 * keep a shadow of what the process created and how it draws:
 *
 *  - shadow objects keyed by the rasterizer's handles (resources, views, the four state objects, samplers, input
 *    layouts, shaders), each with an id that is never reused, and census tables of the distinct descriptions;
 *  - each device's pipeline state, built from the setters as the runtime sends them, so that every draw can be
 *    described in full (W64U_STATEVIEW; the captured frame keeps it per draw: what stage 3 redraws on the GPU);
 *  - every vertex and pixel shader, compiled in-process for the Mali on a thread of its own (shader.c), with its
 *    result; call chains into a few DDIs (who asks CheckMultisampleQualityLevels thousands of times).
 *
 * Everything here runs under the census lock (w64u_lock); nothing is written back to the runtime or the rasterizer,
 * and a fault in an observer is contained by the platform (umd.c), which then switches the observers off.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <string.h>

#include "w64umd.h"
#include "w64cap.h"

void w64u_lock(void);
void w64u_unlock(void);

#define MAX_OBJ         4096u
#define MAP_SIZE        8192u           /* power of two, at least 2 * MAX_OBJ */
#define MAP_DEAD        0xFFFFFFFFu
#define MAX_RESCLS      64u
#define MAX_VIEWCLS     48u
#define MAX_BLEND       32u
#define MAX_DEPTH       16u
#define MAX_RASTER      16u
#define MAX_SAMPLER     32u
#define MAX_LAYOUT      24u
#define MAX_SHADERS     160u
#define MAX_PIPELINES   64u
#define MAX_TARGETS     24u
#define MAX_CALLERS     24u
#define MAX_MODULES     16u
#define MAX_DEV         4u
#define MAX_EVENTS      64u
#define MAX_FRAME_OBJS  128u
#define MAX_QUEUE       96u             /* jobs waiting for the compile thread */
#define MAX_WORKERS     3u              /* compile threads started at most (one at a time) */
#define NO_CLASS        0xFFFFu
#define NIL             0xFFFFFFFFu     /* end of the free list */

enum { K_NONE, K_RES, K_SRV, K_RTV, K_DSV, K_UAV, K_LAYOUT, K_BLEND, K_DEPTH, K_RASTER, K_SAMPLER, K_SHADER };

typedef struct OBJ {
    const void *H;                      /* the rasterizer's handle; NULL: free */
    ULONG   Id;
    UCHAR   Kind, Dim;
    USHORT  Format;
    USHORT  Cls;                        /* class (census table) index, NO_CLASS: none */
    USHORT  W, Hgt;
    UCHAR   Samples, Pad;
    ULONG   Info;                       /* as W64UMD_OBJECT.Info */
    ULONG   Extra;
    ULONG   Pitch;                      /* an opened surface's (the miniport's), 0: not known */
    ULONG   Km;                         /* a created resource's one allocation (its kernel handle), 0: not known */
    UCHAR   KmState;                    /* of Km: 0 not asked, 1 the miniport reads it (Pitch), 2 it does not */
    UCHAR   NoKeep;                     /* a resource something we do not see may write (never in a capture's Kept) */
    ULONG   ResAt;                      /* a view's resource: its index + 1 (good while its id is Info) */
    ULONG   Serial, Gen;                /* a resource's: its creation's number, the frames that wrote it */
    ULONG   Wrote, Unlisted;            /* gEpoch when last written; by something a capture does not list */
    ULONG   NextFree;
} OBJ;

typedef struct VBS { ULONG Id, Stride, Offset; } VBS;
typedef struct CBS { ULONG Id, First, Num; } CBS;

/* a bound object with what draws need of it (Res: a view's resource) */
typedef struct BOUND { ULONG Id; USHORT Cls, Format; USHORT W, Hgt; UCHAR Samples, Pad[3]; ULONG Res, ResAt; }
    BOUND;

typedef struct STATE {
    BOUND   Vs, Ps, Gs, Hs, Ds, Cs, Layout, Blend, Depth, Raster;
    ULONG   Topology;
    float   BlendFactor[4];
    ULONG   SampleMask, StencilRef;
    VBS     Vb[16];
    ULONG   Ib, IbFormat, IbOffset;
    CBS     Cb[2][14];                  /* [0] VS, [1] PS */
    ULONG   Srv[2][16];
    ULONG   Smp[2][16];
    USHORT  SmpCls[2][16];
    BOUND   Rtv[8];
    ULONG   Rtvs;
    BOUND   Dsv;
    ULONG   Vps, Scs;
    W64D_VIEWPORT Vp[4];
    W64D_RECT Sc[4];
} STATE;

typedef struct DEV {
    void   *H;                          /* the device handle the runtime passes (NULL: free) */
    STATE   S;
    ULONG   Draws;
} DEV;

typedef struct CHAIN {
    USHORT  Slot;
    UCHAR   Depth, Resolved;
    ULONG   Count;
    ULONG64 Pc[W64UMD_CALLER_FRAMES];
    W64UMD_FRAMEREF F[W64UMD_CALLER_FRAMES];
} CHAIN;

static W64U_OBS_PLATFORM gO;
static int              gOn;
static ULONG            gOffCode, gOffCount;

static OBJ              gObj[MAX_OBJ];
static ULONG            gMap[MAP_SIZE];
static ULONG            gFreeHead = NIL;
static ULONG            gNextSerial = 1;
static ULONG            gEpoch = 1;     /* the captured device's frame (a write counts once in each: Wrote) */
static ULONG            gDead, gLive, gPeak, gNextId = 1, gCreated, gUntracked, gClassOverflow, gUnknown;

static W64UMD_RESCLASS  gRes[MAX_RESCLS];
static W64UMD_VIEWCLASS gView[MAX_VIEWCLS];
static W64UMD_BLEND     gBlend[MAX_BLEND];
static W64UMD_DEPTH     gDepth[MAX_DEPTH];
static W64UMD_RASTER    gRaster[MAX_RASTER];
static W64UMD_SAMPLER   gSampler[MAX_SAMPLER];
static W64UMD_LAYOUT    gLayout[MAX_LAYOUT];
static ULONG            gNRes, gNView, gNBlend, gNDepth, gNRaster, gNSampler, gNLayout;

static W64UMD_SHADER    gSh[MAX_SHADERS];
static char             gShMsg[MAX_SHADERS][60];
static ULONG            gNSh, gShCreated;

static W64UMD_PIPELINE  gPipe[MAX_PIPELINES];
static W64UMD_TARGET    gTarget[MAX_TARGETS];
static ULONG            gNPipe, gNTarget;
static ULONG            gTopo[64];
static ULONG            gCheckFormat[256];
static W64UMD_CHECKMS   gCheckMs[256];
static CHAIN            gChain[MAX_CALLERS];
static ULONG            gNChain;
static W64UMD_MODULE    gModule[MAX_MODULES];
static ULONG            gNModule;
static UCHAR            gMaxBound[W64UMD_B_COUNT];
static ULONG            gDraws, gDrawsIndexed, gFrames, gFramesWithDraws;

static DEV              gDev[MAX_DEV];
static ULONG            gNDev;

/* the frame being recorded and the last complete one, for one device (the first that draws) */
static void            *gCapDev;
static W64UMD_EVENT     gEv[2][MAX_EVENTS];
static ULONG            gEvN[2], gEvDraws[2], gEvCut[2], gCur, gCapValid, gCapNumber;

/* the compile thread */
static W64U_JOB        *gQHead, *gQTail;
static ULONG            gQLen, gWorkerAlive, gWorkerStarts, gDirty;
static ULONG            gCompileUsTotal, gCompileUsMax;

/* the replay (stage 3 step A): armed once, built on the compile thread, sent once */
static ULONG            gRp, gRpWhy, gRpBytes, gRpTold;
static void            *gRpJob;
/* B0: every gEvery frames, the whole boot */
static int              gLoop, gDirect;  /* gDirect: the job is built and sent from its frame's present */
static ULONG            gEvery, gRpNext, gRpFrame, gRpCaptUs, gRpBuildUs, gRpSendUs, gLoopSent, gLoopAnswer;
static ULONG64          gCaptUs;

/* stage 3 step A1: shadows of what the process gives the rasterizer (resource content), kept while a replay may still
   be captured, and the captured frame (w64cap.h) */
typedef struct SHADOW {
    UCHAR  *Data;
    ULONG   Bytes, Pitch, W, H, Version;
    UCHAR   Status, Dim;
    USHORT  Format;
    ULONG   Bind;
} SHADOW;

typedef struct PENDING_MAP {
    const void *H;                      /* the resource (NULL: free) */
    ULONG   Sub;
    UCHAR  *Data;
    ULONG   RowPitch;
} PENDING_MAP;

#define SHADOW_BUFFER_MOST  0x400000u
#define SHADOW_TEXTURE_MOST 0x800000u
#define SHADOW_ALL_MOST     0x3000000u  /* 48 MiB */
#define SNAP_ALL_MOST       0x1800000u  /* 24 MiB */
#define MAX_PENDING_MAPS    16u

static SHADOW          *gShadow[MAX_OBJ];       /* by object index */
static int              gShadowOn, gRetain;
static ULONG            gShadowBytes, gShadowCount, gShadowRefused, gShadowLost;
static PENDING_MAP      gMapped[MAX_PENDING_MAPS];
static W64U_JOB        *gShSrc[MAX_SHADERS];    /* each compiled shader's source, kept for the replay's pair compile */
static W64U_CAPTURE    *gCapt;                  /* the frame being captured / built from */
static void            *gCaptDev;

static void CaptureFree(void);

/* -------------------------------------------------------------------------------------------------------------- */

void w64u_observe_init(const W64U_OBS_PLATFORM *Platform)
{
    ULONG i;

    w64u_lock();
    gO = *Platform;
    for (i = 0; i < MAX_OBJ; i++) {
        gObj[i].NextFree = i + 1 < MAX_OBJ ? i + 1 : NIL;
    }
    gFreeHead = 0;
    gOn = 1;
    gShadowOn = gO.Build != NULL && gO.Alloc != NULL && gO.Free != NULL;
    gRetain = gShadowOn;
    gLoop = gShadowOn && gO.SendJob != NULL && (gO.Config & W64UMD_CFG_REPLAY_LOOP) != 0;
    gEvery = W64UMD_CFG_REPLAY_EVERY(gO.Config);
    gDirect = gLoop && (gO.Config & (W64UMD_CFG_DIRECT | W64UMD_CFG_STEPB | W64UMD_CFG_REPLAY_KEEP)) ==
                       (W64UMD_CFG_DIRECT | W64UMD_CFG_STEPB | W64UMD_CFG_REPLAY_KEEP);
    w64u_unlock();
}

/* an exception left an observer (umd.c caught it): no more observing, and the lock it held is released */
static volatile int     gObsHeld;
static ULONG            gRotates;       /* RotateResourceIdentities seen */

void w64u_observe_fault(ULONG Code)
{
    gOn = 0;
    gOffCount++;
    if (gOffCode == 0) {
        gOffCode = Code;
    }
    if (gObsHeld) {
        gObsHeld = 0;
        w64u_unlock();
    }
}

int w64u_report_dirty(void)
{
    return __atomic_load_n(&gDirty, __ATOMIC_RELAXED) != 0;
}

static ULONG64 Fnv(ULONG64 h, const void *p, size_t n)
{
    const UCHAR *b = (const UCHAR *)p;

    while (n--) {
        h = (h ^ *b++) * 0x100000001B3ULL;
    }
    return h;
}
#define FNV_BASIS 0xCBF29CE484222325ULL

/* -------------------------------------------------------------------------------------------------------------- */
/* shadow objects                                                                                                  */

static ULONG MapHash(const void *h)
{
    ULONG64 v = (ULONG64)(uintptr_t)h;

    v ^= v >> 29;
    v *= 0x9E3779B97F4A7C15ULL;
    return (ULONG)(v >> 40) & (MAP_SIZE - 1);
}

static OBJ *Find(const void *h)
{
    ULONG i, n, e;

    if (h == NULL) {
        return NULL;
    }
    for (i = MapHash(h), n = 0; n < MAP_SIZE; i = (i + 1) & (MAP_SIZE - 1), n++) {
        e = gMap[i];
        if (e == 0) {
            return NULL;
        }
        if (e != MAP_DEAD && gObj[e - 1].H == h) {
            return &gObj[e - 1];
        }
    }
    return NULL;
}

static void Rebuild(void)
{
    ULONG i, k;

    memset(gMap, 0, sizeof(gMap));
    gDead = 0;
    for (i = 0; i < MAX_OBJ; i++) {
        if (gObj[i].H != NULL) {
            for (k = MapHash(gObj[i].H); gMap[k] != 0; k = (k + 1) & (MAP_SIZE - 1)) {
            }
            gMap[k] = i + 1;
        }
    }
}

static void Release(OBJ *o);

static void ShadowFree(ULONG i)
{
    SHADOW *s = gShadow[i];

    if (s != NULL) {
        gShadowBytes -= s->Bytes;
        gShadowCount--;
        gO.Free(s->Data);
        gO.Free(s);
        gShadow[i] = NULL;
    }
}

/* a new object for handle h (an object the handle still had is released first: its destroy went unseen) */
static OBJ *Insert(const void *h, UCHAR Kind)
{
    OBJ *o;
    ULONG i, k;

    if (h == NULL) {
        return NULL;
    }
    o = Find(h);
    if (o != NULL) {
        Release(o);
    }
    gCreated++;
    if (gFreeHead == NIL) {
        gUntracked++;
        return NULL;
    }
    i = gFreeHead;
    o = &gObj[i];
    gFreeHead = o->NextFree;
    memset(o, 0, sizeof(*o));
    o->H = h;
    o->Id = gNextId++;
    o->Kind = Kind;
    o->Cls = NO_CLASS;
    for (k = MapHash(h); gMap[k] != 0 && gMap[k] != MAP_DEAD; k = (k + 1) & (MAP_SIZE - 1)) {
    }
    if (gMap[k] == MAP_DEAD) {
        gDead--;
    }
    gMap[k] = i + 1;
    if (++gLive > gPeak) {
        gPeak = gLive;
    }
    return o;
}

static void Release(OBJ *o)
{
    ULONG i = (ULONG)(o - gObj), k;

    switch (o->Kind) {
    case K_RES:
        if (o->Cls != NO_CLASS && gRes[o->Cls].Live > 0) {
            gRes[o->Cls].Live--;
        }
        ShadowFree(i);
        break;
    case K_SRV: case K_RTV: case K_DSV: case K_UAV:
        if (o->Cls != NO_CLASS && gView[o->Cls].Live > 0) {
            gView[o->Cls].Live--;
        }
        break;
    default:
        break;
    }
    for (k = MapHash(o->H); gMap[k] != 0; k = (k + 1) & (MAP_SIZE - 1)) {
        if (gMap[k] == i + 1) {
            gMap[k] = MAP_DEAD;
            gDead++;
            break;
        }
    }
    o->H = NULL;
    o->Kind = K_NONE;
    o->NextFree = gFreeHead;
    gFreeHead = i;
    gLive--;
    if (gDead > MAP_SIZE / 4) {
        Rebuild();
    }
}

static void Destroy(const void *h)
{
    OBJ *o = Find(h);

    if (o != NULL) {
        Release(o);
    }
}

ULONG w64u_object_id(const void *Handle)
{
    OBJ *o;
    ULONG Id;

    w64u_lock();
    o = Find(Handle);
    Id = o != NULL ? o->Id : 0;
    w64u_unlock();
    return Id;
}

ULONG w64u_objects_live(void)
{
    return gLive;
}

/* the id of a bound handle (0: none); a handle we never saw created counts as unknown */
static ULONG IdOf(const void *h, OBJ **Out)
{
    OBJ *o = Find(h);

    if (Out != NULL) {
        *Out = o;
    }
    if (o == NULL && h != NULL) {
        gUnknown++;
    }
    return o != NULL ? o->Id : 0;
}

static BOUND Bind(const void *h)
{
    BOUND b;
    OBJ *o;

    memset(&b, 0, sizeof(b));
    b.Id = IdOf(h, &o);
    b.Cls = NO_CLASS;
    if (o != NULL) {
        b.Cls = o->Cls;
        b.Format = o->Format;
        b.W = o->W;
        b.Hgt = o->Hgt;
        b.Samples = o->Samples;
        b.Res = o->Kind >= K_SRV && o->Kind <= K_UAV ? o->Info : 0;
        b.ResAt = b.Res != 0 ? o->ResAt : 0;
    }
    return b;
}

/* a resource written on the GPU (a target drawn into, cleared or discarded, the destination of a copy or an update):
   At its index + 1, Id its id (a view may outlive its resource). Its generation goes up once a frame, captured or
   not. Listed: a capture has the write among its events, so a job can carry it */
static void WroteAt(ULONG At, ULONG Id, int Listed)
{
    OBJ *o = At != 0 && At <= MAX_OBJ ? &gObj[At - 1] : NULL;

    if (o == NULL || o->H == NULL || o->Id != Id || o->Kind != K_RES) {
        return;
    }
    if (o->Wrote != gEpoch) {
        o->Wrote = gEpoch;
        o->Gen++;
    }
    if (!Listed) {
        o->Unlisted = gEpoch;
    }
}

/* the same, by the handle of the resource or of a view of it */
static void WroteTo(const void *h, int Listed)
{
    OBJ *o = Find(h);

    if (o != NULL && o->Kind == K_RES) {
        WroteAt((ULONG)(o - gObj) + 1, o->Id, Listed);
    } else if (o != NULL && o->Kind >= K_SRV && o->Kind <= K_UAV) {
        WroteAt(o->ResAt, o->Info, Listed);
    }
}

/* a draw writes the targets bound: a capture's draw names the first only */
static void WroteTargets(const STATE *s, int Listed)
{
    ULONG i;

    for (i = 0; i < s->Rtvs && i < 8; i++) {
        WroteAt(s->Rtv[i].ResAt, s->Rtv[i].Res, Listed && i == 0);
    }
}

static OBJ *ObjById(ULONG Id)
{
    ULONG i;

    for (i = 0; Id != 0 && i < MAX_OBJ; i++) {
        if (gObj[i].H != NULL && gObj[i].Id == Id) {
            return &gObj[i];
        }
    }
    return NULL;
}

/* -------------------------------------------------------------------------------------------------------------- */
/* census tables: find a record whose first Key bytes match, or add one                                            */

static USHORT Class(void *Table, ULONG *N, ULONG Max, size_t RecSize, size_t Key, const void *Rec)
{
    UCHAR *t = (UCHAR *)Table;
    ULONG i;

    for (i = 0; i < *N; i++) {
        if (memcmp(t + i * RecSize, Rec, Key) == 0) {
            return (USHORT)i;
        }
    }
    if (*N == Max) {
        gClassOverflow++;
        return NO_CLASS;
    }
    memcpy(t + *N * RecSize, Rec, RecSize);
    return (USHORT)(*N)++;
}

static USHORT Clamp16(ULONG v)
{
    return v > 0xFFFF ? 0xFFFF : (USHORT)v;
}

static UCHAR Clamp8(ULONG v)
{
    return v > 0xFF ? 0xFF : (UCHAR)v;
}

/* -------------------------------------------------------------------------------------------------------------- */
/* shadows (stage 3 step A1): resource content as the process handed it to the rasterizer                          */

/* bind flags of resources the GPU writes (stream output, render target, depth stencil, unordered access) */
#define BIND_GPU_WRITES 0xF0u
#define BIND_RENDER_TARGET 0x20u
#define MISC_SHARED     0x02u           /* MiscFlags: other processes may open it */

static void ShadowCreate(ULONG i, const W64D_CREATERESOURCE *a, ULONG W, ULONG H)
{
    const W64D_SUBRESOURCE_UP *Init = (const W64D_SUBRESOURCE_UP *)a->pInitialDataUP;
    SHADOW *s;
    ULONG Bpp, Pitch, Bytes, y;

    if (!gShadowOn || (a->BindFlags & BIND_GPU_WRITES) || a->SampleCount > 1 ||
        a->ArraySize > 1 || W == 0) {
        return;
    }
    if (a->ResourceDimension == 1) {
        Bpp = 1;
        H = 1;
        Pitch = W;
        if (W > SHADOW_BUFFER_MOST) {
            gShadowRefused++;
            return;
        }
    } else if (a->ResourceDimension == 3 && a->MipLevels <= 1) {
        Bpp = w64c_format_bytes(a->Format);
        if (Bpp == 0 || H == 0 || (ULONG64)W * H * Bpp > SHADOW_TEXTURE_MOST) {
            gShadowRefused++;
            return;
        }
        Pitch = W * Bpp;
    } else {
        return;
    }
    Bytes = Pitch * H;
    if (gShadowBytes + Bytes > SHADOW_ALL_MOST) {
        gShadowRefused++;
        return;
    }
    s = (SHADOW *)gO.Alloc(sizeof(*s));
    if (s == NULL) {
        return;
    }
    s->Data = (UCHAR *)gO.Alloc(Bytes);
    if (s->Data == NULL) {
        gO.Free(s);
        gShadowRefused++;
        return;
    }
    s->Bytes = Bytes;
    s->Pitch = Pitch;
    s->W = W;
    s->H = H;
    s->Dim = (UCHAR)a->ResourceDimension;
    s->Format = Clamp16(a->Format);
    s->Bind = a->BindFlags;
    s->Status = W64C_S_ZEROED;
    if (Init != NULL && Init[0].pSysMem != NULL) {
        for (y = 0; y < H; y++) {
            memcpy(s->Data + (size_t)y * Pitch, (const UCHAR *)Init[0].pSysMem + (size_t)y * Init[0].SysMemPitch, Pitch);
        }
        s->Status = W64C_S_EXACT;
    }
    gShadow[i] = s;
    gShadowBytes += Bytes;
    gShadowCount++;
}

static SHADOW *ShadowOf(const void *h)
{
    OBJ *o = Find(h);

    return o != NULL && o->Kind == K_RES ? gShadow[o - gObj] : NULL;
}

/* rows [Y0, Y1) and bytes [X0, X1) of each (bytes of the shadow's rows) := Src, rows SrcPitch apart */
static void ShadowWrite(SHADOW *s, ULONG X0, ULONG X1, ULONG Y0, ULONG Y1, const UCHAR *Src, ULONG SrcPitch)
{
    ULONG y;

    if (X1 > s->Pitch) {
        X1 = s->Pitch;
    }
    if (Y1 > s->H) {
        Y1 = s->H;
    }
    for (y = Y0; y < Y1 && X0 < X1; y++) {
        memcpy(s->Data + (size_t)y * s->Pitch + X0, Src + (size_t)(y - Y0) * SrcPitch, X1 - X0);
    }
    if (X0 == 0 && X1 == s->Pitch && Y0 == 0 && Y1 == s->H) {
        s->Status = W64C_S_EXACT;
    }
    s->Version++;
}

/* the box of a write, in shadow bytes and rows; 0: nothing to write */
static int ShadowBox(const SHADOW *s, const W64D_BOX *b, ULONG *X0, ULONG *X1, ULONG *Y0, ULONG *Y1)
{
    ULONG Bpp = s->Dim == 1 ? 1 : s->Pitch / s->W;

    if (b == NULL) {
        *X0 = 0;
        *X1 = s->Pitch;
        *Y0 = 0;
        *Y1 = s->H;
    } else {
        if (b->right <= b->left || (s->Dim != 1 && b->bottom <= b->top)) {
            return 0;
        }
        *X0 = b->left * Bpp;
        *X1 = b->right * Bpp;
        *Y0 = s->Dim == 1 ? 0 : b->top;
        *Y1 = s->Dim == 1 ? 1 : b->bottom;
    }
    return *X0 < s->Pitch && *Y0 < s->H;
}

/* UpdateSubresourceUP (hDevice, hDst, DstSub, pDstBox, pSysMem, RowPitch, DepthPitch) */
static void ShadowUpdate(const ULONG64 *Args)
{
    SHADOW *s = ShadowOf((const void *)(uintptr_t)Args[1]);
    const UCHAR *Src = (const UCHAR *)(uintptr_t)Args[4];
    ULONG X0, X1, Y0, Y1;

    if (s == NULL || (ULONG)Args[2] != 0 || Src == NULL) {
        return;
    }
    if (ShadowBox(s, (const W64D_BOX *)(uintptr_t)Args[3], &X0, &X1, &Y0, &Y1)) {
        ShadowWrite(s, X0, X1, Y0, Y1, Src, s->Dim == 1 ? 0 : (ULONG)Args[5]);
    }
}

/* CopyRegion (hDevice, hDst, DstSub, DstX, DstY, DstZ, hSrc, SrcSub, pSrcBox): the source box is the ninth argument,
   on the caller's stack. Copy (hDevice, hDst, hSrc): everything */
static void ShadowCopy(const ULONG64 *Args, int Region)
{
    SHADOW *d = ShadowOf((const void *)(uintptr_t)Args[1]);
    SHADOW *s = ShadowOf((const void *)(uintptr_t)Args[Region ? 6 : 2]);
    const W64D_BOX *Box = Region ? (const W64D_BOX *)(uintptr_t)Args[W64U_STACK_ARGS] : NULL;
    ULONG X0, X1, Y0, Y1, Bpp, Dx, Dy, y, Status;

    if (d == NULL) {
        return;
    }
    if (s == NULL || (Region && ((ULONG)Args[2] != 0 || (ULONG)Args[7] != 0)) || s->Dim != d->Dim ||
        (s->Dim != 1 && s->Pitch / s->W != d->Pitch / d->W)) {
        if (!Region || (ULONG)Args[2] == 0) {
            d->Status = W64C_S_UNKNOWN;     /* written from something without a shadow */
            d->Version++;
        }
        return;
    }
    if (!ShadowBox(s, Box, &X0, &X1, &Y0, &Y1)) {
        return;
    }
    if (X1 > s->Pitch) {
        X1 = s->Pitch;
    }
    if (Y1 > s->H) {
        Y1 = s->H;
    }
    Bpp = d->Dim == 1 ? 1 : d->Pitch / d->W;
    Dx = Region ? (ULONG)Args[3] * Bpp : 0;
    Dy = Region && d->Dim != 1 ? (ULONG)Args[4] : 0;
    if (Dx >= d->Pitch || Dy >= d->H) {
        return;
    }
    if (X1 - X0 > d->Pitch - Dx) {
        X1 = X0 + d->Pitch - Dx;
    }
    if (Y1 - Y0 > d->H - Dy) {
        Y1 = Y0 + d->H - Dy;
    }
    for (y = Y0; y < Y1; y++) {
        memmove(d->Data + (size_t)(Dy + y - Y0) * d->Pitch + Dx, s->Data + (size_t)y * s->Pitch + X0, X1 - X0);
    }
    Status = d->Status;
    if (Dx == 0 && Dy == 0 && X1 - X0 == d->Pitch && Y1 - Y0 == d->H) {
        Status = s->Status;                 /* the whole of it: as good as the source */
    } else if (s->Status == W64C_S_UNKNOWN || (s->Status == W64C_S_ZEROED && Status == W64C_S_EXACT)) {
        Status = s->Status;
    }
    d->Status = (UCHAR)Status;
    d->Version++;
}

/* the Map slots whose result (the mapping) the shadows need */
static int IsMap(ULONG Slot)
{
    return Slot == W64D_DYN_IA_MAP_NOOVERWRITE || Slot == W64D_DYN_CB_MAP_DISCARD || Slot == W64D_DYN_IA_MAP_DISCARD ||
           Slot == W64D_DYN_RES_MAP_DISCARD || Slot == W64D_STAGING_MAP || Slot == W64D_RESOURCE_MAP;
}

int w64u_wants_after(ULONG Slot)
{
    return gOn && __atomic_load_n(&gShadowOn, __ATOMIC_RELAXED) && Slot < W64U_OBS_DXGI && IsMap(Slot);
}

/* after a Map (hDevice, hResource, Subresource, MapType, MapFlags, pMapped): where the process writes */
void w64u_observe_after(ULONG Slot, const ULONG64 *Args, ULONG64 Ret)
{
    const W64D_MAPPED *m = (const W64D_MAPPED *)(uintptr_t)Args[5];
    const void *h = (const void *)(uintptr_t)Args[1];
    ULONG i, Free = MAX_PENDING_MAPS;

    (void)Ret;
    if (!gOn || !IsMap(Slot)) {
        return;
    }
    w64u_lock();
    gObsHeld = 1;
    if (gShadowOn && m != NULL && m->pData != NULL && (ULONG)Args[3] != 1 /* READ */ && (ULONG)Args[2] == 0 &&
        ShadowOf(h) != NULL) {
        for (i = 0; i < MAX_PENDING_MAPS; i++) {
            if (gMapped[i].H == h && gMapped[i].Sub == 0) {
                Free = i;                   /* mapped again without an unmap seen: the newer mapping */
                break;
            }
            if (gMapped[i].H == NULL && Free == MAX_PENDING_MAPS) {
                Free = i;
            }
        }
        if (Free < MAX_PENDING_MAPS) {
            gMapped[Free].H = h;
            gMapped[Free].Sub = 0;
            gMapped[Free].Data = (UCHAR *)m->pData;
            gMapped[Free].RowPitch = m->RowPitch;
        } else {
            SHADOW *s = ShadowOf(h);
            s->Status = W64C_S_UNKNOWN;     /* written where we do not look */
            s->Version++;
            gShadowLost++;
        }
    }
    gObsHeld = 0;
    w64u_unlock();
}

/* an Unmap (hDevice, hResource, Subresource), before it: what was written goes into the shadow */
static void ShadowUnmap(const ULONG64 *Args)
{
    const void *h = (const void *)(uintptr_t)Args[1];
    SHADOW *s;
    ULONG i;

    for (i = 0; i < MAX_PENDING_MAPS; i++) {
        if (gMapped[i].H == h && gMapped[i].Sub == (ULONG)Args[2]) {
            s = ShadowOf(h);
            if (s != NULL) {
                ShadowWrite(s, 0, s->Pitch, 0, s->H, gMapped[i].Data, s->Dim == 1 ? 0 : gMapped[i].RowPitch);
            }
            gMapped[i].H = NULL;
            return;
        }
    }
}

/* the shadows are done with (the replay was built, or will not be): no more copies */
static void ShadowsOff(void)
{
    ULONG i;

    __atomic_store_n(&gShadowOn, 0, __ATOMIC_RELAXED);
    for (i = 0; i < MAX_OBJ; i++) {
        ShadowFree(i);
    }
    memset(gMapped, 0, sizeof(gMapped));
}

/* -------------------------------------------------------------------------------------------------------------- */
/* creation                                                                                                        */

static void CreateResource(const W64D_CREATERESOURCE *a, const void *h)
{
    W64UMD_RESCLASS r;
    OBJ *o;
    ULONG W = 0, H = 0;
    USHORT c;

    if (a == NULL) {
        return;
    }
    if (a->pMipInfoList != NULL) {
        W = a->pMipInfoList[0].TexelWidth;
        H = a->pMipInfoList[0].TexelHeight;
    }
    memset(&r, 0, sizeof(r));
    r.Dim = Clamp8(a->ResourceDimension);
    r.Usage = Clamp8(a->Usage);
    r.Samples = Clamp8(a->SampleCount);
    r.Flags = (UCHAR)((a->MipLevels > 1 ? 1 : 0) | (a->ArraySize > 1 ? 2 : 0) | (a->pPrimaryDesc != NULL ? 4 : 0) |
                      (a->pInitialDataUP != NULL ? 8 : 0));
    r.Format = Clamp16(a->Format);
    r.Bind = a->BindFlags;
    r.Misc = a->MiscFlags;
    r.Map = a->MapFlags;
    c = Class(gRes, &gNRes, MAX_RESCLS, sizeof(r), offsetof(W64UMD_RESCLASS, Count), &r);
    if (c != NO_CLASS) {
        gRes[c].Count++;
        gRes[c].Live++;
        if (Clamp16(W) > gRes[c].MaxW) {
            gRes[c].MaxW = Clamp16(W);
        }
        if (Clamp16(H) > gRes[c].MaxH) {
            gRes[c].MaxH = Clamp16(H);
        }
        if (Clamp8(a->MipLevels) > gRes[c].MipsMax) {
            gRes[c].MipsMax = Clamp8(a->MipLevels);
        }
    }
    o = Insert(h, K_RES);
    if (o != NULL) {
        o->Cls = c;
        o->Dim = r.Dim;
        o->Format = r.Format;
        o->W = Clamp16(W);
        o->Hgt = Clamp16(H);
        o->Samples = r.Samples;
        o->Info = a->BindFlags;
        o->Extra = ((ULONG)r.Usage << 24) | ((ULONG)r.Samples << 16) | ((ULONG)Clamp8(a->MipLevels) << 8) |
                   Clamp8(a->ArraySize);
        o->Serial = gNextSerial++;
        o->NoKeep = (a->MiscFlags & MISC_SHARED) != 0 || a->pPrimaryDesc != NULL;
        if (gO.KmNote != NULL) {
            gO.KmNote(&o->Km);          /* (the rasterizer's CreateResource follows) */
        }
        ShadowCreate((ULONG)(o - gObj), a, W, H);
    }
}

static ULONG64 Now(void)
{
    return gO.Micros != NULL ? gO.Micros() : 0;
}

/* a shared resource opened: what the miniport knows of its (first) allocation, while a replay may read it */
static void OpenResource(void *hDev, const W64D_OPENRESOURCE *a, const void *h)
{
    W64UMD_RESCLASS r;
    OBJ *o;
    USHORT c;
    ULONG Km = 0, W = 0, H = 0, Fmt = 0, Pitch = 0;

    if (gShadowOn && gO.Describe != NULL && a != NULL && a->NumAllocations >= 1 && a->pOpenAllocationInfo != NULL) {
        Km = a->pOpenAllocationInfo[0];
        if (Km == 0 || gO.Describe(hDev, Km, &W, &H, &Fmt, &Pitch) != 0 || (w64c_format_bytes(Fmt) != 4 && Fmt != 65) || W == 0 || H == 0 ||
            W > 0xFFFF || H > 0xFFFF) {
            Km = 0;
        }
    }
    memset(&r, 0, sizeof(r));
    r.Dim = 0xFF;
    c = Class(gRes, &gNRes, MAX_RESCLS, sizeof(r), offsetof(W64UMD_RESCLASS, Count), &r);
    if (c != NO_CLASS) {
        gRes[c].Count++;
        gRes[c].Live++;
    }
    o = Insert(h, K_RES);
    if (o != NULL) {
        o->Cls = c;
        o->Dim = 0xFF;
        o->Serial = gNextSerial++;
        o->NoKeep = 1;                  /* (written by its owner) */
        if (Km != 0) {
            o->W = (USHORT)W;
            o->Hgt = (USHORT)H;
            o->Format = (USHORT)Fmt;
            o->Extra = Km;
            o->Pitch = Pitch;
        }
    }
}

static void CreateView(UCHAR Kind, const void *Res, ULONG Format, ULONG Dim, ULONG Flags, const void *h)
{
    W64UMD_VIEWCLASS v;
    OBJ *r = Find(Res), *o;
    USHORT c;

    memset(&v, 0, sizeof(v));
    v.Kind = (UCHAR)(Kind - K_RES);
    v.Dim = Clamp8(Dim);
    v.Format = Clamp16(Format);
    v.ResFormat = r != NULL ? r->Format : 0;
    v.ResDim = r != NULL ? r->Dim : 0;
    v.Flags = Clamp8(Flags);
    c = Class(gView, &gNView, MAX_VIEWCLS, sizeof(v), offsetof(W64UMD_VIEWCLASS, Count), &v);
    if (c != NO_CLASS) {
        gView[c].Count++;
        gView[c].Live++;
    }
    o = Insert(h, Kind);
    if (o != NULL) {
        o->Cls = c;
        o->Dim = v.Dim;
        /* a view without a format of its own (DXGI_FORMAT_UNKNOWN) has its resource's */
        o->Format = v.Format != 0 ? v.Format : v.ResFormat;
        o->Info = r != NULL ? r->Id : 0;
        if (r != NULL) {
            o->W = r->W;
            o->Hgt = r->Hgt;
            o->Samples = r->Samples;
            o->Extra = r->Extra;
            o->ResAt = (ULONG)(r - gObj) + 1;
            if (Kind == K_UAV) {
                r->NoKeep = 1;          /* (what a shader writes through the view is not seen) */
            }
        }
    }
}

static void CreateLayout(const W64D_CREATELAYOUT *a, const void *h)
{
    W64UMD_LAYOUT l;
    OBJ *o;
    ULONG i, n;
    USHORT c = NO_CLASS;

    if (a == NULL) {
        return;
    }
    memset(&l, 0, sizeof(l));
    n = a->NumElements;
    l.Elements = Clamp8(n);
    for (i = 0; i < n && i < W64UMD_MAX_ELEMENTS && a->pVertexElements != NULL; i++) {
        const W64D_ELEMENT *e = &a->pVertexElements[i];
        l.E[i].Register = Clamp8(e->InputRegister);
        l.E[i].Slot = Clamp8(e->InputSlot);
        l.E[i].Class = Clamp8(e->InputSlotClass);
        l.E[i].StepRate = Clamp8(e->InstanceDataStepRate);
        l.E[i].Format = Clamp16(e->Format);
        l.E[i].Offset = Clamp16(e->AlignedByteOffset);
    }
    for (i = 0; i < gNLayout; i++) {
        if (gLayout[i].Elements == l.Elements && memcmp(gLayout[i].E, l.E, sizeof(l.E)) == 0) {
            c = (USHORT)i;
            break;
        }
    }
    if (c == NO_CLASS) {
        if (gNLayout < MAX_LAYOUT) {
            c = (USHORT)gNLayout++;
            gLayout[c] = l;
        } else {
            gClassOverflow++;
        }
    }
    if (c != NO_CLASS) {
        gLayout[c].Count++;
    }
    o = Insert(h, K_LAYOUT);
    if (o != NULL) {
        o->Cls = c;
    }
}

static void RtBlend(W64UMD_RTBLEND *o, const W64D_RT_BLEND *r)
{
    memset(o, 0, sizeof(*o));
    o->Enable = r->BlendEnable != 0;
    o->LogicEnable = r->LogicOpEnable != 0;
    o->Src = Clamp8(r->SrcBlend);
    o->Dst = Clamp8(r->DestBlend);
    o->Op = Clamp8(r->BlendOp);
    o->SrcA = Clamp8(r->SrcBlendAlpha);
    o->DstA = Clamp8(r->DestBlendAlpha);
    o->OpA = Clamp8(r->BlendOpAlpha);
    o->Logic = Clamp8(r->LogicOp);
    o->Mask = r->RenderTargetWriteMask;
}

static void StateObject(UCHAR Kind, const void *Desc, const void *h)
{
    OBJ *o;
    USHORT c = NO_CLASS;
    ULONG i;

    if (Desc == NULL) {
        return;
    }
    switch (Kind) {
    case K_BLEND: {
        const W64D_BLEND_DESC *a = (const W64D_BLEND_DESC *)Desc;
        W64UMD_BLEND b;
        W64UMD_RTBLEND t;
        memset(&b, 0, sizeof(b));
        b.AlphaToCoverage = a->AlphaToCoverageEnable != 0;
        b.Independent = a->IndependentBlendEnable != 0;
        RtBlend(&b.Rt0, &a->RenderTarget[0]);
        for (i = 1; i < 8 && b.Independent; i++) {
            RtBlend(&t, &a->RenderTarget[i]);
            if (memcmp(&t, &b.Rt0, sizeof(t)) != 0) {
                b.OthersDiffer = 1;
            }
        }
        c = Class(gBlend, &gNBlend, MAX_BLEND, sizeof(b), offsetof(W64UMD_BLEND, Count), &b);
        if (c != NO_CLASS) {
            gBlend[c].Count++;
        }
        break;
    }
    case K_DEPTH: {
        const W64D_DEPTH_DESC *a = (const W64D_DEPTH_DESC *)Desc;
        W64UMD_DEPTH d;
        memset(&d, 0, sizeof(d));
        d.DepthEnable = a->DepthEnable != 0;
        d.WriteMask = Clamp8(a->DepthWriteMask);
        d.Func = Clamp8(a->DepthFunc);
        d.StencilEnable = a->StencilEnable != 0;
        d.FrontEnable = a->FrontEnable != 0;
        d.BackEnable = a->BackEnable != 0;
        d.ReadMask = a->StencilReadMask;
        d.StencilWriteMask = a->StencilWriteMask;
        d.Front[0] = Clamp8(a->FrontFace.StencilFailOp);
        d.Front[1] = Clamp8(a->FrontFace.StencilDepthFailOp);
        d.Front[2] = Clamp8(a->FrontFace.StencilPassOp);
        d.Front[3] = Clamp8(a->FrontFace.StencilFunc);
        d.Back[0] = Clamp8(a->BackFace.StencilFailOp);
        d.Back[1] = Clamp8(a->BackFace.StencilDepthFailOp);
        d.Back[2] = Clamp8(a->BackFace.StencilPassOp);
        d.Back[3] = Clamp8(a->BackFace.StencilFunc);
        c = Class(gDepth, &gNDepth, MAX_DEPTH, sizeof(d), offsetof(W64UMD_DEPTH, Count), &d);
        if (c != NO_CLASS) {
            gDepth[c].Count++;
        }
        break;
    }
    case K_RASTER: {
        const W64D_RASTER_DESC *a = (const W64D_RASTER_DESC *)Desc;
        W64UMD_RASTER r;
        memset(&r, 0, sizeof(r));
        r.Fill = Clamp8(a->FillMode);
        r.Cull = Clamp8(a->CullMode);
        r.FrontCCW = a->FrontCounterClockwise != 0;
        r.DepthClip = a->DepthClipEnable != 0;
        r.Scissor = a->ScissorEnable != 0;
        r.Multisample = a->MultisampleEnable != 0;
        r.AALine = a->AntialiasedLineEnable != 0;
        r.ForcedSamples = Clamp8(a->ForcedSampleCount);
        r.DepthBias = a->DepthBias;
        r.BiasClamp = a->DepthBiasClamp;
        r.SlopeBias = a->SlopeScaledDepthBias;
        c = Class(gRaster, &gNRaster, MAX_RASTER, sizeof(r), offsetof(W64UMD_RASTER, Count), &r);
        if (c != NO_CLASS) {
            gRaster[c].Count++;
        }
        break;
    }
    case K_SAMPLER: {
        const W64D_SAMPLER_DESC *a = (const W64D_SAMPLER_DESC *)Desc;
        W64UMD_SAMPLER s;
        memset(&s, 0, sizeof(s));
        s.Filter = a->Filter;
        s.U = Clamp8(a->AddressU);
        s.V = Clamp8(a->AddressV);
        s.W = Clamp8(a->AddressW);
        s.Compare = Clamp8(a->ComparisonFunc);
        s.MaxAnisotropy = a->MaxAnisotropy;
        s.MipBias = a->MipLODBias;
        s.MinLod = a->MinLOD;
        s.MaxLod = a->MaxLOD;
        memcpy(s.Border, a->BorderColor, sizeof(s.Border));
        c = Class(gSampler, &gNSampler, MAX_SAMPLER, sizeof(s), offsetof(W64UMD_SAMPLER, Count), &s);
        if (c != NO_CLASS) {
            gSampler[c].Count++;
        }
        break;
    }
    default:
        return;
    }
    o = Insert(h, Kind);
    if (o != NULL) {
        o->Cls = c;
    }
}

/* -------------------------------------------------------------------------------------------------------------- */
/* shaders and the compile thread                                                                                  */

static void Enqueue(W64U_JOB *j)
{
    j->Next = NULL;
    if (gQTail != NULL) {
        gQTail->Next = j;
    } else {
        gQHead = j;
    }
    gQTail = j;
    gQLen++;
}

static W64U_JOB *Dequeue(void)
{
    W64U_JOB *j = gQHead;

    if (j != NULL) {
        gQHead = j->Next;
        if (gQHead == NULL) {
            gQTail = NULL;
        }
        gQLen--;
    }
    return j;
}

/* a thread to compile on: the one running, or a new one while the budget lasts. 0: there is one */
static int Worker(void)
{
    if (gWorkerAlive) {
        return 0;
    }
    if (gWorkerStarts >= MAX_WORKERS || gO.StartWorker == NULL) {
        return -1;
    }
    gWorkerStarts++;
    gWorkerAlive = 1;
    if (gO.StartWorker() != 0) {
        gWorkerAlive = 0;
        return -1;
    }
    return 0;
}

static ULONG CopySig(W64D_SIGENTRY *To, const W64D_SIGENTRY *From, ULONG N)
{
    ULONG i;

    if (From == NULL) {
        return 0;
    }
    for (i = 0; i < N && i < W64U_SIG_MAX; i++) {
        To[i] = From[i];
    }
    return i;
}

/* Stage: what the code says it is; Sigs: the runtime's signatures (vertex, geometry, pixel), else NULL */
static void CreateShader(const ULONG *Code, const W64D_SIGNATURES *Sigs, const void *h)
{
    W64U_JOB *j;
    W64UMD_SHADER *s;
    ULONG64 Hash = FNV_BASIS;
    ULONG Tokens = 0, Version = 0, Stage, i, Nin = 0, Nout = 0;
    OBJ *o;

    gShCreated++;
    if (Code != NULL) {
        Version = Code[0];
        Tokens = Code[1];
        if (Tokens < 2 || Tokens > (1u << 20)) {
            Tokens = 0;
        }
    }
    Stage = Version >> 16;
    Hash = Fnv(Hash, Code, (size_t)Tokens * 4);
    if (Sigs != NULL) {
        Nin = Sigs->pInputSignature != NULL ? Sigs->NumInputSignatureEntries : 0;
        Nout = Sigs->pOutputSignature != NULL ? Sigs->NumOutputSignatureEntries : 0;
        if (Nin > 128 || Nout > 128) {
            Nin = Nout = 0;
        }
        Hash = Fnv(Hash, Sigs->pInputSignature, (size_t)Nin * sizeof(W64D_SIGENTRY));
        Hash = Fnv(Hash, Sigs->pOutputSignature, (size_t)Nout * sizeof(W64D_SIGENTRY));
    }
    for (i = 0; i < gNSh; i++) {
        if (gSh[i].Hash == Hash && gSh[i].Version == Version) {
            break;
        }
    }
    if (i == gNSh) {
        if (gNSh == MAX_SHADERS) {
            gClassOverflow++;
            i = NO_CLASS;
        } else {
            s = &gSh[gNSh++];
            memset(s, 0, sizeof(*s));
            s->Hash = Hash;
            s->Stage = Clamp8(Stage);
            s->Inputs = Clamp8(Nin);
            s->Outputs = Clamp8(Nout);
            s->Version = Version;
            s->Tokens = Tokens;
            if (Stage != 0 && Stage != 1) {
                s->Status = W64UMD_C_STAGE;
            } else if (gO.Config & W64UMD_CFG_NO_COMPILE) {
                s->Status = W64UMD_C_DISABLED;
            } else if (Tokens == 0) {
                s->Status = W64UMD_C_FORMAT;
            } else if (gQLen >= MAX_QUEUE || gO.Alloc == NULL || gO.Compile == NULL || Worker() != 0) {
                s->Status = W64UMD_C_DROPPED;
            } else {
                j = (W64U_JOB *)gO.Alloc(offsetof(W64U_JOB, Code) + (size_t)Tokens * 4);
                if (j == NULL) {
                    s->Status = W64UMD_C_NO_MEMORY;
                } else {
                    j->Shader = i;
                    j->Stage = Stage;
                    j->Tokens = Tokens;
                    memcpy(j->Code, Code, (size_t)Tokens * 4);
                    if (Sigs != NULL) {
                        j->Inputs = CopySig(j->In, Sigs->pInputSignature, Nin);
                        j->Outputs = CopySig(j->Out, Sigs->pOutputSignature, Nout);
                    }
                    j->Queued = gO.Micros != NULL ? gO.Micros() : 0;
                    s->Status = W64UMD_C_PENDING;
                    Enqueue(j);
                    if (gO.Wake != NULL) {
                        gO.Wake();
                    }
                }
            }
        }
    }
    if (i != NO_CLASS) {
        gSh[i].Created++;
    }
    o = Insert(h, K_SHADER);
    if (o != NULL) {
        o->Cls = (USHORT)i;
        o->Info = i != NO_CLASS ? i + 1 : 0;
    }
}

/* the replay job, built on the compile thread when armed (the lock not held while building) */
static void BuildReplay(void)
{
    void *Buf = gO.Alloc(W64U_REPLAY_BUF);
    ULONG Bytes = 0, Why = 4, i;
    W64U_CAPTURE *Cap;

    /* the sources of every shader compiled so far (the queue is empty: all of the frame's) */
    w64u_lock();
    Cap = gCapt;
    if (Cap != NULL) {
        for (i = 0; i < gNSh && i < W64C_SHADERS; i++) {
            Cap->Shader[i] = gShSrc[i];
        }
        Cap->NShader = i;
    }
    w64u_unlock();
    ULONG64 t = Now();

    if (Buf != NULL && Cap != NULL) {
        Bytes = gO.Build(Cap, Buf, W64U_REPLAY_BUF, &Why);
    }
    w64u_lock();
    gRpBuildUs = (ULONG)(Now() - t);
    gRpFrame = Cap != NULL ? Cap->Frame : 0;
    gRpCaptUs = Cap != NULL ? Cap->CaptureUs : 0;
    CaptureFree();
    if (!gLoop) {
        gRetain = 0;
        for (i = 0; i < MAX_SHADERS; i++) {
            if (gShSrc[i] != NULL) {
                gO.Free(gShSrc[i]);
                gShSrc[i] = NULL;
            }
        }
    }
    if (Bytes != 0) {
        gRpJob = Buf;
        gRpBytes = Bytes;
        gRp = W64U_RP_READY;
    } else {
        gRpWhy = Why != 0 ? Why : 8;
        gRp = W64U_RP_FAILED;
    }
    __atomic_store_n(&gDirty, 1, __ATOMIC_RELAXED);     /* the next call sends a census, and with it the job */
    w64u_unlock();
    if (gDirect && gO.BuiltSet != NULL) {
        gO.BuiltSet();                                  /* (its present waits for this) */
    }
    if (Bytes == 0 && Buf != NULL) {
        gO.Free(Buf);
    }
}

ULONG w64u_replay_state(void)
{
    return __atomic_load_n(&gRp, __ATOMIC_RELAXED);
}

const void *w64u_replay_job(ULONG *Bytes, ULONG *Why)
{
    *Bytes = 0;
    *Why = 0;
    if (gLoop) {
        return NULL;                                    /* B0 sends its jobs from the presents */
    }
    if (gRp == W64U_RP_READY) {
        *Bytes = gRpBytes;
        return gRpJob;
    }
    if (gRp == W64U_RP_FAILED && !gRpTold) {
        *Why = gRpWhy;
    }
    return NULL;
}

void w64u_replay_sent(void)
{
    if (gRp == W64U_RP_READY) {
        gRp = W64U_RP_SENT;
        if (gO.Free != NULL) {
            gO.Free(gRpJob);
        }
        gRpJob = NULL;
    }
    gRpTold = 1;
}

void w64u_worker(void)
{
    W64U_JOB *j;
    W64U_CRESULT r;
    ULONG64 t0;
    W64UMD_SHADER *s;
    int Stop;

    for (;;) {
        w64u_lock();
        j = gRp == W64U_RP_ARMED && gQHead == NULL ? NULL : Dequeue();
        Stop = gRp == W64U_RP_ARMED && j == NULL;
        w64u_unlock();
        if (Stop) {
            BuildReplay();                  /* once the frame's shaders are all compiled */
            continue;
        }
        if (j == NULL) {
            gO.Wait();
            continue;
        }
        memset(&r, 0, sizeof(r));
        t0 = gO.Micros != NULL ? gO.Micros() : 0;
        Stop = gO.Compile(j, &r);
        r.Us = gO.Micros != NULL ? (ULONG)(gO.Micros() - t0) : 0;
        w64u_lock();
        s = &gSh[j->Shader];
        s->Status = Clamp8(r.Status);
        s->Detail = r.Detail;
        s->OutBytes = r.OutBytes;
        s->Instructions = r.Instructions;
        s->DxbcInstructions = Clamp16(r.DxbcInstructions);
        s->WorkRegs = Clamp8(r.WorkRegs);
        s->TlsBytes = r.TlsBytes;
        s->CompileUs = r.Us;
        s->QueueUs = (ULONG)(t0 - j->Queued);
        memcpy(gShMsg[j->Shader], r.Message, sizeof(gShMsg[0]));
        gShMsg[j->Shader][sizeof(gShMsg[0]) - 1] = 0;
        gCompileUsTotal += r.Us;
        if (r.Us > gCompileUsMax) {
            gCompileUsMax = r.Us;
        }
        __atomic_store_n(&gDirty, 1, __ATOMIC_RELAXED);
        if (Stop) {
            /* this thread ends; the next shader starts another while the budget lasts. What is queued waits */
            gWorkerAlive = 0;
            if (gQHead != NULL) {
                (void)Worker();
            }
        }
        /* a replay may still be captured: its pair compiles need the source */
        if (gRetain && j->Stage <= 1 && j->Shader < MAX_SHADERS && gShSrc[j->Shader] == NULL) {
            gShSrc[j->Shader] = j;
            j = NULL;
        }
        w64u_unlock();
        if (gO.Free != NULL && j != NULL) {
            gO.Free(j);
        }
        if (Stop) {
            return;
        }
    }
}

/* -------------------------------------------------------------------------------------------------------------- */
/* devices, state, draws                                                                                           */

static DEV *DevOf(void *h, int Create)
{
    ULONG i;

    if (h == NULL) {
        return NULL;
    }
    for (i = 0; i < MAX_DEV; i++) {
        if (gDev[i].H == h) {
            return &gDev[i];
        }
    }
    for (i = 0; i < MAX_DEV && Create; i++) {
        if (gDev[i].H == NULL) {
            memset(&gDev[i], 0, sizeof(gDev[i]));
            gDev[i].H = h;
            gDev[i].S.SampleMask = 0xFFFFFFFF;
            gNDev++;
            return &gDev[i];
        }
    }
    return NULL;
}

static void Max8(ULONG Which, ULONG v)
{
    if (v > gMaxBound[Which]) {
        gMaxBound[Which] = Clamp8(v);
    }
}

static ULONG Highest(const ULONG *Ids, ULONG N)
{
    while (N > 0 && Ids[N - 1] == 0) {
        N--;
    }
    return N;
}

static ULONG HighestCb(const CBS *Cb, ULONG N)
{
    while (N > 0 && Cb[N - 1].Id == 0) {
        N--;
    }
    return N;
}

static ULONG HighestVb(const VBS *Vb, ULONG N)
{
    while (N > 0 && Vb[N - 1].Id == 0) {
        N--;
    }
    return N;
}

static UCHAR Cls1(const BOUND *b)
{
    return b->Id == 0 || b->Cls == NO_CLASS ? 0 : Clamp8((ULONG)b->Cls + 1);
}

static void CaptureDraw(const STATE *s, UCHAR Kind, ULONG A, ULONG B, ULONG C, ULONG D);

static void CountDraw(DEV *d, UCHAR Kind, ULONG A, ULONG B, ULONG C, ULONG D)
{
    const STATE *s = &d->S;
    W64UMD_PIPELINE p;
    W64UMD_TARGET t;
    W64UMD_EVENT *e;
    ULONG i;

    WroteTargets(s, 1);
    gDraws++;
    d->Draws++;
    if (Kind == W64UMD_E_DRAW_INDEXED || Kind == W64UMD_E_DRAW_INDEXED_INSTANCED) {
        gDrawsIndexed++;
    }
    gTopo[s->Topology & 63]++;
    Max8(W64UMD_B_VB, HighestVb(s->Vb, 16));
    Max8(W64UMD_B_VS_CB, HighestCb(s->Cb[0], 14));
    Max8(W64UMD_B_PS_CB, HighestCb(s->Cb[1], 14));
    Max8(W64UMD_B_VS_SRV, Highest(s->Srv[0], 16));
    Max8(W64UMD_B_PS_SRV, Highest(s->Srv[1], 16));
    Max8(W64UMD_B_VS_SMP, Highest(s->Smp[0], 16));
    Max8(W64UMD_B_PS_SMP, Highest(s->Smp[1], 16));
    Max8(W64UMD_B_RTV, s->Rtvs);
    Max8(W64UMD_B_VIEWPORTS, s->Vps);
    Max8(W64UMD_B_SCISSORS, s->Scs);
    if (s->Vs.Id != 0 && s->Vs.Cls != NO_CLASS) {
        gSh[s->Vs.Cls].Draws++;
    }
    if (s->Ps.Id != 0 && s->Ps.Cls != NO_CLASS) {
        gSh[s->Ps.Cls].Draws++;
    }
    if (s->Blend.Id != 0 && s->Blend.Cls != NO_CLASS) {
        gBlend[s->Blend.Cls].Uses++;
    }
    if (s->Depth.Id != 0 && s->Depth.Cls != NO_CLASS) {
        gDepth[s->Depth.Cls].Uses++;
    }
    if (s->Raster.Id != 0 && s->Raster.Cls != NO_CLASS) {
        gRaster[s->Raster.Cls].Uses++;
    }
    if (s->Layout.Id != 0 && s->Layout.Cls != NO_CLASS) {
        gLayout[s->Layout.Cls].Uses++;
    }
    for (i = 0; i < 32; i++) {
        if (s->Smp[i / 16][i % 16] != 0 && s->SmpCls[i / 16][i % 16] != NO_CLASS) {
            gSampler[s->SmpCls[i / 16][i % 16]].Uses++;
        }
    }

    memset(&p, 0, sizeof(p));
    p.Vs = s->Vs.Id != 0 && s->Vs.Cls != NO_CLASS ? (USHORT)(s->Vs.Cls + 1) : 0;
    p.Ps = s->Ps.Id != 0 && s->Ps.Cls != NO_CLASS ? (USHORT)(s->Ps.Cls + 1) : 0;
    p.Layout = Cls1(&s->Layout);
    p.Blend = Cls1(&s->Blend);
    p.Depth = Cls1(&s->Depth);
    p.Raster = Cls1(&s->Raster);
    p.Topology = Clamp8(s->Topology);
    p.Rtvs = Clamp8(s->Rtvs);
    p.Rt0Format = s->Rtvs > 0 ? s->Rtv[0].Format : 0;
    p.DsvFormat = s->Dsv.Format;
    p.Rt0Samples = s->Rtvs > 0 ? s->Rtv[0].Samples : 0;
    i = Class(gPipe, &gNPipe, MAX_PIPELINES, sizeof(p), offsetof(W64UMD_PIPELINE, Draws), &p);
    if (i != NO_CLASS) {
        gPipe[i].Draws++;
    }
    for (i = 0; i < s->Rtvs + 1 && i < 9; i++) {
        const BOUND *b = i < s->Rtvs ? &s->Rtv[i] : &s->Dsv;
        ULONG k;
        if (b->Id == 0) {
            continue;
        }
        memset(&t, 0, sizeof(t));
        t.Format = b->Format;
        t.Samples = b->Samples;
        t.Kind = i < s->Rtvs ? 0 : 1;
        k = Class(gTarget, &gNTarget, MAX_TARGETS, sizeof(t), offsetof(W64UMD_TARGET, Draws), &t);
        if (k != NO_CLASS) {
            gTarget[k].Draws++;
            if (b->W > gTarget[k].MaxW) {
                gTarget[k].MaxW = b->W;
            }
            if (b->Hgt > gTarget[k].MaxH) {
                gTarget[k].MaxH = b->Hgt;
            }
        }
    }

    /* the frame being captured */
    if (gCapDev == NULL) {
        gCapDev = d->H;
    }
    if (gCapDev != d->H) {
        return;
    }
    gEvDraws[gCur]++;
    if (gRp == W64U_RP_CAPTURING && gCaptDev == d->H) {
        ULONG64 t = Now();
        CaptureDraw(s, Kind, A, B, C, D);
        gCaptUs += Now() - t;
    }
    if (gEvN[gCur] == MAX_EVENTS) {
        gEvCut[gCur] = 1;
        return;
    }
    e = &gEv[gCur][gEvN[gCur]++];
    memset(e, 0, sizeof(*e));
    e->Kind = Kind;
    e->Topology = Clamp8(s->Topology);
    e->Rtvs = Clamp8(s->Rtvs);
    e->Viewports = Clamp8(s->Vps);
    e->A = A;
    e->B = B;
    e->C = C;
    e->D = D;
    e->Vs = s->Vs.Id;
    e->Ps = s->Ps.Id;
    e->Layout = s->Layout.Id;
    e->Blend = s->Blend.Id;
    e->Depth = s->Depth.Id;
    e->Raster = s->Raster.Id;
    e->Rtv0 = s->Rtvs > 0 ? s->Rtv[0].Id : 0;
    e->Dsv = s->Dsv.Id;
    e->Vb0 = s->Vb[0].Id;
    e->Vb0Offset = s->Vb[0].Offset;
    e->Vb0Stride = Clamp16(s->Vb[0].Stride);
    e->Vbs = Clamp8(HighestVb(s->Vb, 16));
    e->Ib = s->Ib;
    e->IbOffset = s->IbOffset;
    e->IbFormat = Clamp16(s->IbFormat);
    e->VsCbs = Clamp8(HighestCb(s->Cb[0], 14));
    e->PsCbs = Clamp8(HighestCb(s->Cb[1], 14));
    e->VsCb0 = s->Cb[0][0].Id;
    e->PsCb0 = s->Cb[1][0].Id;
    e->PsSrvs = Clamp8(Highest(s->Srv[1], 16));
    e->PsSmps = Clamp8(Highest(s->Smp[1], 16));
    e->VsSrvs = Clamp8(Highest(s->Srv[0], 16));
    e->VsSmps = Clamp8(Highest(s->Smp[0], 16));
    e->PsSrv[0] = s->Srv[1][0];
    e->PsSrv[1] = s->Srv[1][1];
    e->PsSmp[0] = s->Smp[1][0];
    e->PsSmp[1] = s->Smp[1][1];
    if (s->Vps > 0) {
        e->Vp0[0] = s->Vp[0].TopLeftX;
        e->Vp0[1] = s->Vp[0].TopLeftY;
        e->Vp0[2] = s->Vp[0].Width;
        e->Vp0[3] = s->Vp[0].Height;
    }
    if (s->Scs > 0) {
        e->Sc0[0] = s->Sc[0].left;
        e->Sc0[1] = s->Sc[0].top;
        e->Sc0[2] = s->Sc[0].right;
        e->Sc0[3] = s->Sc[0].bottom;
    }
    e->BlendMask = s->SampleMask;
    e->StencilRef = s->StencilRef;
    e->StateHash = (ULONG)Fnv(FNV_BASIS, s, sizeof(*s));
}

/* a non-draw event of the captured device's frame */
static void Event(void *hDev, UCHAR Kind, ULONG A, ULONG B, ULONG C, ULONG D)
{
    W64UMD_EVENT *e;

    if (gCapDev == NULL && Kind == W64UMD_E_CLEAR_RTV) {
        gCapDev = hDev;                 /* the captured device: the first that clears a target or draws */
    }
    if (gCapDev == NULL || gCapDev != hDev) {
        return;
    }
    if (gEvN[gCur] == MAX_EVENTS) {
        gEvCut[gCur] = 1;
        return;
    }
    e = &gEv[gCur][gEvN[gCur]++];
    memset(e, 0, sizeof(*e));
    e->Kind = Kind;
    e->A = A;
    e->B = B;
    e->C = C;
    e->D = D;
}

/* -------------------------------------------------------------------------------------------------------------- */
/* the replay's capture (stage 3 step A1): the frame after the one that armed it, every draw with its whole state and
   the content of what it reads at the version it reads                                                            */

/* the snapshot of resource Id as it is now (W64C_NONE: no room) */
static ULONG Snap(ULONG Id)
{
    W64U_CAPTURE *c = gCapt;
    OBJ *o = ObjById(Id);
    SHADOW *s;
    W64C_SNAP *p;
    ULONG i, Version;

    if (o == NULL || o->Kind != K_RES) {
        return W64C_NONE;
    }
    s = gShadow[o - gObj];
    Version = s != NULL ? s->Version : 0;
    for (i = 0; i < c->Snaps; i++) {
        if (c->Snap[i].Id == Id && c->Snap[i].Version == Version) {
            return i;
        }
    }
    if (c->Snaps == W64C_SNAPS) {
        c->SnapsDropped++;
        return W64C_NONE;
    }
    p = &c->Snap[c->Snaps];
    memset(p, 0, sizeof(*p));
    p->Id = Id;
    p->Version = Version;
    p->Dim = o->Dim;
    p->Format = o->Format;
    p->W = s != NULL ? s->W : o->W;
    p->H = s != NULL ? s->H : o->Hgt;
    p->Bind = o->Info;
    p->Status = W64C_S_UNKNOWN;
    p->Shape = o->Dim != 0xFF ? o->Extra & 0xFFFFFFu : 0;    /* (CreateResource's samples, mips, array size) */
    if (o->Dim == 0xFF && o->Extra != 0) {
        p->Status = W64C_S_SURFACE;                     /* the miniport reads it (step A2) */
        p->Km = o->Extra;
        p->Pitch = o->Pitch;
    } else if (s != NULL && s->Status != W64C_S_UNKNOWN) {
        if (c->SnapBytes + s->Bytes <= SNAP_ALL_MOST && (p->Data = (UCHAR *)gO.Alloc(s->Bytes)) != NULL) {
            memcpy(p->Data, s->Data, s->Bytes);
            p->Bytes = s->Bytes;
            p->Pitch = s->Pitch;
            p->Status = s->Status;
            c->SnapBytes += s->Bytes;
        } else {
            c->SnapsDropped++;
        }
    }
    return c->Snaps++;
}

static USHORT Cls16(const BOUND *b)
{
    return b->Id == 0 || b->Cls == NO_CLASS ? 0 : (USHORT)(b->Cls + 1);
}

static W64C_DRAW *CaptureNext(void)
{
    W64U_CAPTURE *c = gCapt;
    W64C_DRAW *w;

    if (c->Draws == W64C_DRAWS) {
        c->Cut++;
        return NULL;
    }
    w = &c->Draw[c->Draws++];
    memset(w, 0, sizeof(*w));
    return w;
}

static void CaptureDraw(const STATE *s, UCHAR Kind, ULONG A, ULONG B, ULONG C, ULONG D)
{
    W64C_DRAW *w = CaptureNext();
    ULONG i, k;

    if (w == NULL) {
        return;
    }
    w->Kind = Kind;
    w->Topology = Clamp8(s->Topology);
    w->A = A;
    w->B = B;
    w->C = C;
    w->D = D;
    w->Vs = Cls16(&s->Vs);
    w->Ps = Cls16(&s->Ps);
    w->Layout = Cls16(&s->Layout);
    w->Blend = Cls16(&s->Blend);
    w->Depth = Cls16(&s->Depth);
    w->Raster = Cls16(&s->Raster);
    memcpy(w->BlendFactor, s->BlendFactor, sizeof(w->BlendFactor));
    w->SampleMask = s->SampleMask;
    w->StencilRef = s->StencilRef;
    for (i = 0; i < 16; i++) {
        w->Vb[i].Snap = s->Vb[i].Id != 0 ? Snap(s->Vb[i].Id) : W64C_NONE;
        w->Vb[i].A = s->Vb[i].Stride;
        w->Vb[i].B = s->Vb[i].Offset;
    }
    w->Ib = s->Ib != 0 ? Snap(s->Ib) : W64C_NONE;
    w->IbFormat = s->IbFormat;
    w->IbOffset = s->IbOffset;
    for (k = 0; k < 2; k++) {
        for (i = 0; i < 14; i++) {
            w->Cb[k][i].Snap = s->Cb[k][i].Id != 0 ? Snap(s->Cb[k][i].Id) : W64C_NONE;
            w->Cb[k][i].A = s->Cb[k][i].First;
            w->Cb[k][i].B = s->Cb[k][i].Num;
        }
        for (i = 0; i < 16; i++) {
            OBJ *v = s->Srv[k][i] != 0 ? ObjById(s->Srv[k][i]) : NULL;
            w->Srv[k][i].Snap = v != NULL ? Snap(v->Info) : W64C_NONE;
            w->Srv[k][i].Format = v != NULL ? v->Format : 0;
            w->Srv[k][i].Dim = v != NULL ? v->Dim : 0;
            w->Smp[k][i] = s->Smp[k][i] != 0 && s->SmpCls[k][i] != NO_CLASS ? (USHORT)(s->SmpCls[k][i] + 1) : 0;
        }
    }
    w->Rtvs = s->Rtvs;
    if (s->Rtvs > 0) {
        w->RtId = s->Rtv[0].Res;
        w->RtFormat = s->Rtv[0].Format;
        w->RtW = s->Rtv[0].W;
        w->RtH = s->Rtv[0].Hgt;
    }
    w->DsvFormat = s->Dsv.Id != 0 ? s->Dsv.Format : 0;
    w->Vps = s->Vps;
    w->Scs = s->Scs;
    memcpy(w->Vp, s->Vp, sizeof(w->Vp));
    memcpy(w->Sc, s->Sc, sizeof(w->Sc));
}

/* ClearRenderTargetView (hDevice, hRtv, Colour[4]) */
static void CaptureClear(const void *hRtv, const float *Colour)
{
    OBJ *v = Find(hRtv);
    W64C_DRAW *w = CaptureNext();

    if (w == NULL) {
        return;
    }
    w->Kind = W64UMD_E_CLEAR_RTV;
    w->RtId = v != NULL ? v->Info : 0;
    w->RtFormat = v != NULL ? v->Format : 0;
    w->RtW = v != NULL ? v->W : 0;
    w->RtH = v != NULL ? v->Hgt : 0;
    if (Colour != NULL) {
        memcpy(w->BlendFactor, Colour, sizeof(w->BlendFactor));
    }
    w->Vb[0].Snap = w->Ib = W64C_NONE;
}

/* a copy, update or discard into resource or view h: kept when the resource is one the GPU writes (no shadow follows
   it, so nothing else tells the replay its content changed), with its format and size; Rects: a discard's (0: all) */
static W64C_DRAW *CaptureWrite(UCHAR Kind, const void *h, ULONG Rects)
{
    OBJ *o = Find(h);
    W64C_DRAW *w;

    if (o != NULL && o->Kind >= K_SRV && o->Kind <= K_UAV) {
        o = ObjById(o->Info);
    }
    if (o == NULL || o->Kind != K_RES || o->Dim == 0xFF || !(o->Info & BIND_GPU_WRITES) ||
        (w = CaptureNext()) == NULL) {
        return NULL;
    }
    w->Kind = Kind;
    w->RtId = o->Id;
    w->RtFormat = o->Format;
    w->RtW = o->W;
    w->RtH = o->Hgt;
    w->A = Rects;
    w->Vb[0].Snap = w->Ib = W64C_NONE;
    return w;
}

/* a captured copy's source (see W64C_DRAW.A) */
static void CaptureCopyFrom(W64C_DRAW *w, const void *hSrc, ULONG Other, ULONG Dx, ULONG Dy, const W64D_BOX *Box)
{
    OBJ *s = Find(hSrc);

    if (w == NULL) {
        return;
    }
    w->A = 1;
    w->B = s != NULL && s->Kind == K_RES && s->Km != W64U_KM_NONE ? s->Km : 0;
    w->C = (Dx & 0xFFFF) | (Dy & 0xFFFF) << 16;
    w->D = (Other != 0 || Dx > 0xFFFF || Dy > 0xFFFF) ? 1 : 0;
    if (Box != NULL) {
        w->D |= 2;
        w->Sc[0].left = (int32_t)Box->left;
        w->Sc[0].top = (int32_t)Box->top;
        w->Sc[0].right = (int32_t)Box->right;
        w->Sc[0].bottom = (int32_t)Box->bottom;
    }
}

static void CaptureFree(void)
{
    ULONG i;

    if (gCapt == NULL) {
        return;
    }
    for (i = 0; i < gCapt->Snaps; i++) {
        gO.Free(gCapt->Snap[i].Data);
    }
    gO.Free(gCapt);
    gCapt = NULL;
}

/* resource Id into the capture's Kept, with its generation before this frame, when all that writes it is seen */
static void CaptureKeep(W64U_CAPTURE *c, ULONG Id)
{
    const OBJ *o;
    W64C_KEEP *q;
    ULONG i;

    for (i = 0; i < c->NKept; i++) {
        if (c->Kept[i].Id == Id) {
            return;
        }
    }
    o = c->NKept < W64C_KEPT ? ObjById(Id) : NULL;
    if (o == NULL || o->Kind != K_RES || o->Dim != 3 || !(o->Info & BIND_RENDER_TARGET) || o->NoKeep ||
        o->Unlisted == gEpoch || (o->Extra & 0xFFFFFFu) != W64C_SHAPE_ONE) {
        return;
    }
    q = &c->Kept[c->NKept++];
    q->Id = Id;
    q->Serial = o->Serial;
    q->Gen = o->Gen - (o->Wrote == gEpoch);
}

/* the targets the frame wrote, then the textures its pixel shaders sample whose content nothing holds */
static void CaptureKept(W64U_CAPTURE *c)
{
    ULONG i, k, m;

    for (i = 0; i < c->Draws; i++) {
        for (k = 0; k < i && c->Draw[k].RtId != c->Draw[i].RtId; k++) {
        }
        if (k == i && c->Draw[i].RtId != 0) {
            CaptureKeep(c, c->Draw[i].RtId);
        }
    }
    for (m = 0; m < c->Snaps; m++) {
        const W64C_SNAP *p = &c->Snap[m];
        int Sampled = 0;

        if (p->Status != W64C_S_UNKNOWN || p->Dim != 3 || !(p->Bind & BIND_RENDER_TARGET)) {
            continue;
        }
        for (i = 0; i < c->Draws && !Sampled; i++) {
            for (k = 0; k < 16 && !Sampled && c->Draw[i].Kind <= W64UMD_E_DRAW_INSTANCED; k++) {
                Sampled = c->Draw[i].Srv[1][k].Snap == m;
            }
        }
        if (Sampled) {
            CaptureKeep(c, p->Id);
        }
    }
}

/* a present of the captured device while capturing: the frame is complete (or empty: the next one, then) */
static void CaptureEnd(void *hDev)
{
    W64U_CAPTURE *c = gCapt;
    ULONG i, k, Km[W64UMD_MARK_SURFACES], Surfaces = 0;

    if (c->Draws == 0) {
        for (i = 0; i < c->Snaps; i++) {
            gO.Free(c->Snap[i].Data);
        }
        c->Snaps = c->SnapBytes = c->SnapsDropped = c->Cut = 0;
        return;
    }
    c->Frame = gFrames - 1;
    c->OnePass = (gO.Config & W64UMD_CFG_REPLAY_KEEP) != 0;
    c->Direct = gDirect;
    c->StepB = (gO.Config & (W64UMD_CFG_STEPB | W64UMD_CFG_REPLAY_LOOP | W64UMD_CFG_REPLAY_KEEP)) ==
               (W64UMD_CFG_STEPB | W64UMD_CFG_REPLAY_LOOP | W64UMD_CFG_REPLAY_KEEP);
    c->InPlace = c->StepB && (gO.Config & W64UMD_CFG_INPLACE) != 0;
    c->Shadows = gShadowCount;
    c->ShadowBytes = gShadowBytes;
    c->ShadowsRefused = gShadowRefused + gShadowLost;
    memcpy(c->Blend, gBlend, sizeof(c->Blend));
    memcpy(c->Depth, gDepth, sizeof(c->Depth));
    memcpy(c->Raster, gRaster, sizeof(c->Raster));
    memcpy(c->Sampler, gSampler, sizeof(c->Sampler));
    memcpy(c->Layout, gLayout, sizeof(c->Layout));
    c->NBlend = gNBlend;
    c->NDepth = gNDepth;
    c->NRaster = gNRaster;
    c->NSampler = gNSampler;
    c->NLayout = gNLayout;
    if (!gLoop) {
        ShadowsOff();                   /* the snapshots hold what the job needs */
    }
    gRp = W64U_RP_ARMED;
    /* a texture of this device the frame read and nothing in it wrote, its content not followed (a target drawn in
       an earlier frame): the miniport reads its allocation as it reads a surface of another process */
    for (i = 0; i < c->Snaps; i++) {
        W64C_SNAP *p = &c->Snap[i];
        OBJ *o = p->Status == W64C_S_UNKNOWN ? ObjById(p->Id) : NULL;
        ULONG W = 0, H = 0, Fmt = 0, Pitch = 0;

        if (o == NULL || o->Kind != K_RES || o->Dim != 3 || o->Km == 0 || o->Km == W64U_KM_NONE || o->KmState == 2 ||
            p->Shape != W64C_SHAPE_ONE || gO.Describe == NULL) {
            continue;
        }
        for (k = 0; k < c->Draws && c->Draw[k].RtId != p->Id; k++) {
        }
        if (k != c->Draws) {
            continue;
        }
        if (o->KmState == 0) {
            o->KmState = 2;
            if (gO.Describe(hDev, o->Km, &W, &H, &Fmt, &Pitch) == 0 && w64c_format_bytes(Fmt) == 4 &&
                Fmt == o->Format && W == o->W && H == o->Hgt) {
                o->KmState = 1;
                o->Pitch = Pitch;
            }
        }
        if (o->KmState == 1) {
            p->Status = W64C_S_SURFACE;
            p->Km = o->Km;
            p->Pitch = o->Pitch;
        }
    }
    CaptureKept(c);
    /* the surfaces the frame read, for the miniport to copy now (step A2) */
    for (i = 0; i < c->Snaps; i++) {
        if (c->Snap[i].Status != W64C_S_SURFACE) {
            continue;
        }
        for (k = 0; k < Surfaces && Km[k] != c->Snap[i].Km; k++) {
        }
        if (k == Surfaces && Surfaces < W64UMD_MARK_SURFACES) {
            Km[Surfaces++] = c->Snap[i].Km;
        }
    }
    if (gO.Mark != NULL) {
        /* the target, as the job's builder takes it: the last draw's (the frame presents it) */
        ULONG Target = 0;

        for (i = c->Draws; i-- > 0;) {
            if (c->Draw[i].Kind <= W64UMD_E_DRAW_INSTANCED && c->Draw[i].Rtvs != 0) {
                OBJ *o = ObjById(c->Draw[i].RtId);

                if (o != NULL && o->Kind == K_RES && o->Km != W64U_KM_NONE) {
                    Target = o->Km;
                }
                break;
            }
        }
        gO.Mark(hDev, c->Frame, Km, Surfaces, Target);  /* the miniport keeps the presented image of this frame */
    }
    if (gDirect && gO.BuiltWait != NULL) {
        /* a signal left by a build that came after its present's wait had run out (w11-192): it would end this
           frame's wait at once, before its job is built, and so every wait after it; each job then goes out a
           present late and only every other frame is captured */
        gO.BuiltWait(0);
    }
    gO.Wake();
}

/* B0: the built job (or why not) to the miniport, from the captured device's present */
static void LoopSend(void *hDev)
{
    ULONG64 t = Now();
    LONG Answer;
    int Fatal = gRp == W64U_RP_FAILED && !__atomic_load_n(&gShadowOn, __ATOMIC_RELAXED);    /* no content any more */

    Answer = gO.SendJob(hDev, gRp == W64U_RP_READY ? gRpJob : NULL, gRp == W64U_RP_READY ? gRpBytes : 0,
                        gRp == W64U_RP_READY ? 0 : gRpWhy, gRpFrame, gRpCaptUs, gRpBuildUs, gRpSendUs);
    gRpSendUs = (ULONG)(Now() - t);
    gLoopSent++;
    gLoopAnswer = (ULONG)Answer;
    if (gRpJob != NULL) {
        gO.Free(gRpJob);
        gRpJob = NULL;
    }
    if (!Fatal && (Answer == W64UMD_JOB_ACCEPTED || Answer == W64UMD_JOB_BUSY)) {
        gRp = W64U_RP_OFF;
        /* (the direct path with every frame asked for: the next frame is armed by this very present. A flip
           buffer's kept target is good only while each frame into that buffer has had its job; w11-180: armed by
           the next present, every other frame was captured and no target was ever drawn over as it was) */
        gRpNext = gFrames + gEvery - (gDirect && gEvery == 1 ? 1 : 0);
        return;
    }
    /* the miniport ended the loop (or never answered): no more captures */
    gRp = W64U_RP_SENT;
    gRpTold = 1;
    gRetain = 0;
    ShadowsOff();
}

static void Present(void *hDev)
{
    int Captured;

    gFrames++;
    if (gCapDev == NULL || gCapDev != hDev) {
        return;
    }
    Captured = gRp == W64U_RP_CAPTURING && gCaptDev == hDev;
    if (Captured) {
        ULONG64 t = Now();
        CaptureEnd(hDev);
        if (gCapt != NULL) {
            gCaptUs += Now() - t;
            gCapt->CaptureUs = (ULONG)gCaptUs;
        }
    }
    gEpoch++;                           /* (before the lock is let go below: writes from then on: the next frame's) */
    if (Captured) {
        if (gDirect && gRp == W64U_RP_ARMED && gO.BuiltWait != NULL) {
            /* the direct path: the compile thread builds the job now (after the frame's shaders), this present
               waits for it and sends it below; the lock is not held meanwhile (the builder takes it) */
            gObsHeld = 0;
            w64u_unlock();
            gO.BuiltWait(100);
            w64u_lock();
            gObsHeld = 1;
        }
    }
    if (gLoop && (gRp == W64U_RP_READY || gRp == W64U_RP_FAILED)) {
        LoopSend(hDev);
    }
    if (gEvDraws[gCur] > 0) {
        gFramesWithDraws++;
        gCapValid = 1;
        gCapNumber = gFrames - 1;
        gCur ^= 1;
        /* the replay: armed once, by the first captured frame late enough; the frame after it is captured whole,
           and its job built on the compile thread */
        if (gRp == W64U_RP_OFF && gO.Build != NULL && gO.UptimeMs != NULL && gO.Alloc != NULL &&
            gO.UptimeMs() >= gO.ReplayAfterMs && (!gLoop || gFrames >= gRpNext)) {
            gCapt = Worker() == 0 ? (W64U_CAPTURE *)gO.Alloc(sizeof(W64U_CAPTURE)) : NULL;
            if (gCapt != NULL) {
                gCaptDev = hDev;
                gCaptUs = 0;
                gRp = W64U_RP_CAPTURING;
                gEpoch++;               /* (what another thread wrote since the present is not in the capture) */
            } else {
                gRpWhy = 9;
                gRp = W64U_RP_FAILED;
                gRetain = 0;
                ShadowsOff();
            }
        }
    }
    gEvN[gCur] = 0;
    gEvDraws[gCur] = 0;
    gEvCut[gCur] = 0;
}

static void SetCbs(CBS *Cb, const ULONG64 *a)
{
    ULONG Start = (ULONG)a[1], N = (ULONG)a[2], i;
    void *const *h = (void *const *)(uintptr_t)a[3];
    const ULONG *First = (const ULONG *)(uintptr_t)a[4], *Num = (const ULONG *)(uintptr_t)a[5];

    for (i = 0; i < N && Start + i < 14; i++) {
        Cb[Start + i].Id = h != NULL ? IdOf(h[i], NULL) : 0;
        Cb[Start + i].First = First != NULL ? First[i] : 0;
        Cb[Start + i].Num = Num != NULL ? Num[i] : 4096;
    }
}

static void SetIds(ULONG *Ids, ULONG Max, const ULONG64 *a)
{
    ULONG Start = (ULONG)a[1], N = (ULONG)a[2], i;
    void *const *h = (void *const *)(uintptr_t)a[3];

    for (i = 0; i < N && Start + i < Max; i++) {
        Ids[Start + i] = h != NULL ? IdOf(h[i], NULL) : 0;
    }
}

static void SetSamplers(ULONG *Ids, USHORT *Cls, const ULONG64 *a)
{
    ULONG Start = (ULONG)a[1], N = (ULONG)a[2], i;
    void *const *h = (void *const *)(uintptr_t)a[3];
    OBJ *o;

    for (i = 0; i < N && Start + i < 16; i++) {
        Ids[Start + i] = h != NULL ? IdOf(h[i], &o) : 0;
        Cls[Start + i] = h != NULL && o != NULL ? o->Cls : NO_CLASS;
    }
}

static void SetShader(BOUND *b, const void *h)
{
    *b = Bind(h);
    if (b->Id != 0 && b->Cls != NO_CLASS) {
        gSh[b->Cls].Binds++;
    }
}

/* -------------------------------------------------------------------------------------------------------------- */
/* call chains                                                                                                     */

static void Chain(ULONG Slot, const ULONG64 *Args)
{
    ULONG64 Pc[W64UMD_CALLER_FRAMES], Fp, Next;
    ULONG n = 0, i;
    CHAIN *c;

    memset(Pc, 0, sizeof(Pc));
    Pc[n++] = Args[-1];
    Fp = Args[-2];
    while (n < W64UMD_CALLER_FRAMES && gO.FrameOk != NULL && gO.FrameOk(Fp)) {
        Pc[n++] = ((const ULONG64 *)(uintptr_t)Fp)[1];
        Next = ((const ULONG64 *)(uintptr_t)Fp)[0];
        if (Next <= Fp) {
            break;
        }
        Fp = Next;
    }
    for (i = 0; i < gNChain; i++) {
        c = &gChain[i];
        if (c->Slot == Slot && c->Depth == n && memcmp(c->Pc, Pc, sizeof(Pc)) == 0) {
            c->Count++;
            return;
        }
    }
    if (gNChain == MAX_CALLERS) {
        gClassOverflow++;
        return;
    }
    c = &gChain[gNChain++];
    memset(c, 0, sizeof(*c));
    c->Slot = (USHORT)Slot;
    c->Depth = (UCHAR)n;
    c->Count = 1;
    memcpy(c->Pc, Pc, sizeof(Pc));
}

static void Resolve(CHAIN *c)
{
    char Name[32];
    ULONG64 Base;
    ULONG Size, i, m;

    for (i = 0; i < c->Depth; i++) {
        c->F[i].Module = 0;
        c->F[i].Rva = (ULONG)c->Pc[i];
        memset(Name, 0, sizeof(Name));
        if (gO.ModuleOf == NULL || !gO.ModuleOf(c->Pc[i], Name, &Base, &Size)) {
            continue;
        }
        for (m = 0; m < gNModule && gModule[m].Base != Base; m++) {
        }
        if (m == gNModule) {
            if (gNModule == MAX_MODULES) {
                continue;
            }
            memset(&gModule[m], 0, sizeof(gModule[m]));
            gModule[m].Base = Base;
            gModule[m].Size = Size;
            memcpy(gModule[m].Name, Name, sizeof(gModule[m].Name));
            gModule[m].Name[sizeof(gModule[m].Name) - 1] = 0;
            gNModule++;
        }
        c->F[i].Module = (USHORT)(m + 1);
        c->F[i].Rva = (ULONG)(c->Pc[i] - Base);
    }
    c->Resolved = 1;
}

/* -------------------------------------------------------------------------------------------------------------- */
/* the observer entry                                                                                              */

#define A(i)   ((void *)(uintptr_t)Args[i])
#define U(i)   ((ULONG)Args[i])

static void ObserveDevice(ULONG s, const ULONG64 *Args)
{
    void *hDev = A(0);
    DEV *d;
    STATE *st;
    ULONG i, n;

    if (gO.KmNote != NULL) {
        gO.KmNote(NULL);                /* (a CreateResource of this thread is over) */
    }
    switch (s) {
    /* creation */
    case W64D_CREATE_RESOURCE:
        Chain(s, Args);
        CreateResource((const W64D_CREATERESOURCE *)A(1), A(2));
        return;
    case W64D_OPEN_RESOURCE:
        OpenResource(hDev, (const W64D_OPENRESOURCE *)A(1), A(2));
        return;
    case W64D_CREATE_SRV:
        if (A(1) != NULL) {
            const W64D_CREATEVIEW *v = (const W64D_CREATEVIEW *)A(1);
            CreateView(K_SRV, v->hDrvResource, v->Format, v->ResourceDimension, 0, A(2));
        }
        return;
    case W64D_CREATE_RTV:
        if (A(1) != NULL) {
            const W64D_CREATEVIEW *v = (const W64D_CREATEVIEW *)A(1);
            CreateView(K_RTV, v->hDrvResource, v->Format, v->ResourceDimension, 0, A(2));
        }
        return;
    case W64D_CREATE_UAV:
        if (A(1) != NULL) {
            const W64D_CREATEVIEW *v = (const W64D_CREATEVIEW *)A(1);
            CreateView(K_UAV, v->hDrvResource, v->Format, v->ResourceDimension, 0, A(2));
        }
        return;
    case W64D_CREATE_DSV:
        if (A(1) != NULL) {
            const W64D_CREATEDSV *v = (const W64D_CREATEDSV *)A(1);
            CreateView(K_DSV, v->hDrvResource, v->Format, v->ResourceDimension, v->Flags, A(2));
        }
        return;
    case W64D_CREATE_LAYOUT:
        CreateLayout((const W64D_CREATELAYOUT *)A(1), A(2));
        return;
    case W64D_CREATE_BLEND:
        StateObject(K_BLEND, A(1), A(2));
        return;
    case W64D_CREATE_DEPTH:
        StateObject(K_DEPTH, A(1), A(2));
        return;
    case W64D_CREATE_RASTER:
        StateObject(K_RASTER, A(1), A(2));
        return;
    case W64D_CREATE_SAMPLER:
        StateObject(K_SAMPLER, A(1), A(2));
        return;
    case W64D_CREATE_VS:
    case W64D_CREATE_PS:
    case W64D_CREATE_GS:
        Chain(s, Args);
        CreateShader((const ULONG *)A(1), (const W64D_SIGNATURES *)A(4), A(2));
        return;
    case W64D_CREATE_HS:
    case W64D_CREATE_DS:
    case W64D_CREATE_CS:
        CreateShader((const ULONG *)A(1), NULL, A(2));
        return;
    case W64D_CREATE_GS_SO:
        CreateShader(A(1) != NULL ? *(const ULONG *const *)A(1) : NULL, NULL, A(2));
        return;
    case W64D_DESTROY_RESOURCE: case W64D_DESTROY_SRV: case W64D_DESTROY_RTV: case W64D_DESTROY_DSV:
    case W64D_DESTROY_UAV: case W64D_DESTROY_LAYOUT: case W64D_DESTROY_BLEND: case W64D_DESTROY_DEPTH:
    case W64D_DESTROY_RASTER: case W64D_DESTROY_SAMPLER: case W64D_DESTROY_SHADER:
        Destroy(A(1));
        return;
    /* questions */
    case W64D_CHECK_FORMAT:
        Chain(s, Args);
        gCheckFormat[U(1) & 0xFF]++;
        return;
    case W64D_CHECK_MSQL: {
        W64UMD_CHECKMS *m = &gCheckMs[U(1) & 0xFF];
        Chain(s, Args);
        m->Format = (USHORT)(U(1) & 0xFF);
        m->Count++;
        m->FlagsSeen |= (USHORT)U(3);
        m->SampleCounts |= U(2) >= 1 && U(2) <= 31 ? 1u << (U(2) - 1) : 0x80000000u;
        return;
    }
    case W64D_CHECK_COUNTER_INFO:
        Chain(s, Args);
        return;
    case W64D_DESTROY_DEVICE:
        d = DevOf(hDev, 0);
        if (d != NULL) {
            d->H = NULL;
            gNDev--;
        }
        if (gCapDev == hDev) {
            gCapDev = NULL;
        }
        if (gRp == W64U_RP_CAPTURING && gCaptDev == hDev) {
            CaptureFree();                  /* the captured device went away: no replay */
            gRpWhy = 10;
            gRp = W64U_RP_FAILED;
            gRetain = 0;
            ShadowsOff();
        }
        return;
    default:
        break;
    }

    /* the pipeline: the device's state (made on first use) */
    d = DevOf(hDev, 1);
    if (d == NULL) {
        return;
    }
    st = &d->S;
    switch (s) {
    case W64D_VS_SET_SHADER: SetShader(&st->Vs, A(1)); break;
    case W64D_PS_SET_SHADER: SetShader(&st->Ps, A(1)); break;
    case W64D_GS_SET_SHADER: SetShader(&st->Gs, A(1)); break;
    case W64D_HS_SET_SHADER: SetShader(&st->Hs, A(1)); break;
    case W64D_DS_SET_SHADER: SetShader(&st->Ds, A(1)); break;
    case W64D_CS_SET_SHADER: SetShader(&st->Cs, A(1)); break;
    case W64D_VS_SET_CB: SetCbs(st->Cb[0], Args); break;
    case W64D_PS_SET_CB: SetCbs(st->Cb[1], Args); break;
    case W64D_VS_SET_SRV: SetIds(st->Srv[0], 16, Args); break;
    case W64D_PS_SET_SRV: SetIds(st->Srv[1], 16, Args); break;
    case W64D_VS_SET_SAMPLERS: SetSamplers(st->Smp[0], st->SmpCls[0], Args); break;
    case W64D_PS_SET_SAMPLERS: SetSamplers(st->Smp[1], st->SmpCls[1], Args); break;
    case W64D_IA_SET_LAYOUT: st->Layout = Bind(A(1)); break;
    case W64D_IA_SET_TOPOLOGY: st->Topology = U(1); break;
    case W64D_IA_SET_VB: {
        ULONG Start = U(1);
        void *const *h = (void *const *)A(3);
        const ULONG *Stride = (const ULONG *)A(4), *Offset = (const ULONG *)A(5);
        n = U(2);
        for (i = 0; i < n && Start + i < 16; i++) {
            st->Vb[Start + i].Id = h != NULL ? IdOf(h[i], NULL) : 0;
            st->Vb[Start + i].Stride = Stride != NULL ? Stride[i] : 0;
            st->Vb[Start + i].Offset = Offset != NULL ? Offset[i] : 0;
        }
        break;
    }
    case W64D_IA_SET_IB:
        st->Ib = IdOf(A(1), NULL);
        st->IbFormat = U(2);
        st->IbOffset = U(3);
        break;
    case W64D_SET_RENDER_TARGETS: {
        void *const *h = (void *const *)A(1);
        n = U(2);
        for (i = 0; i < 8; i++) {
            if (i < n && h != NULL) {
                st->Rtv[i] = Bind(h[i]);
            } else {
                memset(&st->Rtv[i], 0, sizeof(st->Rtv[i]));
            }
        }
        st->Rtvs = n > 8 ? 8 : n;
        st->Dsv = Bind(A(4));
        break;
    }
    case W64D_SET_BLEND:
        st->Blend = Bind(A(1));
        if (A(2) != NULL) {
            memcpy(st->BlendFactor, A(2), sizeof(st->BlendFactor));
        }
        st->SampleMask = U(3);
        break;
    case W64D_SET_DEPTH:
        st->Depth = Bind(A(1));
        st->StencilRef = U(2);
        break;
    case W64D_SET_RASTER:
        st->Raster = Bind(A(1));
        break;
    case W64D_SET_VIEWPORTS: {
        const W64D_VIEWPORT *v = (const W64D_VIEWPORT *)A(3);
        n = U(1);
        for (i = 0; i < n && i < 4 && v != NULL; i++) {
            st->Vp[i] = v[i];
        }
        st->Vps = n > 16 ? 16 : n;
        break;
    }
    case W64D_SET_SCISSORS: {
        const W64D_RECT *r = (const W64D_RECT *)A(3);
        n = U(1);
        for (i = 0; i < n && i < 4 && r != NULL; i++) {
            st->Sc[i] = r[i];
        }
        st->Scs = n > 16 ? 16 : n;
        break;
    }
    case W64D_DRAW_INDEXED:
        CountDraw(d, W64UMD_E_DRAW_INDEXED, U(1), U(2), U(3), 1);
        break;
    case W64D_DRAW:
        CountDraw(d, W64UMD_E_DRAW, U(1), U(2), 0, 1);
        break;
    case W64D_DRAW_INDEXED_INSTANCED:
        CountDraw(d, W64UMD_E_DRAW_INDEXED_INSTANCED, U(1), U(3), U(4), U(2));
        break;
    case W64D_DRAW_INSTANCED:
        CountDraw(d, W64UMD_E_DRAW_INSTANCED, U(1), U(3), 0, U(2));
        break;
    case W64D_DRAW_AUTO:
    case W64D_DRAW_INDEXED_INDIRECT:
    case W64D_DRAW_INDIRECT:
        WroteTargets(st, 0);
        break;
    case W64D_GEN_MIPS:
    case W64D_RESOLVE:
    case W64D_CONVERT:
    case W64D_CONVERT_REGION:
        WroteTo(A(1), 0);
        break;
    case W64D_CLEAR_VIEW:                           /* (hDevice, the view's type, hView, ...) */
        WroteTo(A(2), 0);
        break;
    case W64D_CLEAR_RTV:
        WroteTo(A(1), 1);
        Event(hDev, W64UMD_E_CLEAR_RTV, IdOf(A(1), NULL), 0, 0, 0);
        if (gRp == W64U_RP_CAPTURING && gCaptDev == hDev) {
            ULONG64 t = Now();
            CaptureClear(A(1), (const float *)A(2));
            gCaptUs += Now() - t;
        }
        break;
    case W64D_CLEAR_DSV:
        Event(hDev, W64UMD_E_CLEAR_DSV, IdOf(A(1), NULL), U(2), 0, 0);
        break;
    case W64D_COPY:
        WroteTo(A(1), 1);
        Event(hDev, W64UMD_E_COPY, IdOf(A(1), NULL), IdOf(A(2), NULL), 0, 0);
        if (gRp == W64U_RP_CAPTURING && gCaptDev == hDev) {
            CaptureCopyFrom(CaptureWrite(W64UMD_E_COPY, A(1), 0), A(2), 0, 0, 0, NULL);
        }
        if (gShadowOn) {
            ShadowCopy(Args, 0);
        }
        break;
    case W64D_COPY_REGION:
        WroteTo(A(1), 1);
        Event(hDev, W64UMD_E_COPY_REGION, IdOf(A(1), NULL), IdOf(A(6), NULL), U(2), U(7));
        if (gRp == W64U_RP_CAPTURING && gCaptDev == hDev) {
            CaptureCopyFrom(CaptureWrite(W64UMD_E_COPY_REGION, A(1), 0), A(6), U(2) | U(5) | U(7), U(3), U(4),
                            (const W64D_BOX *)(uintptr_t)Args[W64U_STACK_ARGS]);
        }
        if (gShadowOn) {
            ShadowCopy(Args, 1);
        }
        break;
    case 0:                                         /* DefaultConstantBufferUpdateSubresourceUP */
    case W64D_UPDATE_UP:
        WroteTo(A(1), 1);
        Event(hDev, W64UMD_E_UPDATE, IdOf(A(1), NULL), U(2), s, 0);
        if (gRp == W64U_RP_CAPTURING && gCaptDev == hDev) {
            CaptureWrite(W64UMD_E_UPDATE, A(1), 0);
        }
        if (gShadowOn) {
            ShadowUpdate(Args);
        }
        break;
    case W64D_DYN_IA_UNMAP:
    case W64D_DYN_CB_UNMAP:
    case W64D_DYN_RES_UNMAP:
    case W64D_STAGING_UNMAP:
    case W64D_RESOURCE_UNMAP:
        if (gShadowOn) {
            ShadowUnmap(Args);
        }
        break;
    case W64D_DYN_IA_MAP_DISCARD:
    case W64D_DYN_CB_MAP_DISCARD:
    case W64D_DYN_RES_MAP_DISCARD:
    case W64D_DYN_IA_MAP_NOOVERWRITE:
        Event(hDev, W64UMD_E_MAP_DISCARD, IdOf(A(1), NULL), U(2), s, 0);
        break;
    case W64D_DISCARD:
        WroteTo(A(2), 1);
        Event(hDev, W64UMD_E_DISCARD, IdOf(A(2), NULL), U(1), 0, 0);
        if (gRp == W64U_RP_CAPTURING && gCaptDev == hDev) {
            CaptureWrite(W64UMD_E_DISCARD, A(2), A(3) != NULL ? U(4) : 0);
        }
        break;
    default:
        break;
    }
}

void w64u_observe(ULONG Slot, const ULONG64 *Args)
{
    if (!gOn) {
        return;
    }
    w64u_lock();
    gObsHeld = 1;
    if (Slot < W64U_OBS_DXGI) {
        if (Slot < W64D_SLOTS_OBSERVED) {
            ObserveDevice(Slot, Args);
        }
    } else if (Slot == W64U_OBS_DXGI + W64D_DXGI_PRESENT || Slot == W64U_OBS_DXGI + W64D_DXGI_PRESENT1) {
        /* DXGI_DDI_ARG_PRESENT / PRESENT1: hDevice first */
        if (A(0) != NULL) {
            Present(*(void *const *)A(0));
        }
    } else if (Slot == W64U_OBS_DXGI + W64D_DXGI_BLT || Slot == W64U_OBS_DXGI + W64D_DXGI_BLT1) {
        /* DXGI_DDI_ARG_BLT / BLT1: hDevice, hDstResource first */
        if (A(0) != NULL) {
            WroteTo(((void *const *)A(0))[1], 0);
        }
    } else if (Slot == W64U_OBS_DXGI + W64D_DXGI_ROTATE) {
        /* DXGI_DDI_ARG_ROTATE_RESOURCE_IDENTITIES { hDevice, pResources, Resources }: after a flip the swap chain's
           buffers trade their allocations (resource i gets that of i + 1, the last the first's); the kernel handles
           the observer keeps go with them */
        const struct { void *hDevice; void *const *pResources; ULONG Resources; } *r = A(0);

        if (r != NULL && r->pResources != NULL && r->Resources >= 2 && r->Resources <= 16) {
            OBJ *q[16];
            ULONG i, Km0 = 0, Pitch0 = 0;
            UCHAR St0 = 0;

            for (i = 0; i < r->Resources; i++) {
                (void)IdOf(r->pResources[i], &q[i]);
                if (q[i] != NULL && q[i]->Kind != K_RES) {
                    q[i] = NULL;
                }
            }
            if (q[0] != NULL) {
                Km0 = q[0]->Km;
                St0 = q[0]->KmState;
                Pitch0 = q[0]->Pitch;
            }
            for (i = 0; i < r->Resources; i++) {
                OBJ *From = i + 1 < r->Resources ? q[i + 1] : NULL;

                if (q[i] == NULL) {
                    continue;
                }
                q[i]->NoKeep = 1;                       /* (its content is another buffer's after each flip) */
                if (i + 1 == r->Resources) {
                    q[i]->Km = q[0] != NULL ? Km0 : W64U_KM_NONE;
                    q[i]->KmState = q[0] != NULL ? St0 : 2;
                    q[i]->Pitch = Pitch0;
                } else {
                    q[i]->Km = From != NULL ? From->Km : W64U_KM_NONE;
                    q[i]->KmState = From != NULL ? From->KmState : 2;
                    q[i]->Pitch = From != NULL ? From->Pitch : 0;
                }
            }
            gRotates++;
        }
    }
    gObsHeld = 0;
    w64u_unlock();
}

int w64u_state_of(void *hDevice, W64U_STATEVIEW *Out)
{
    DEV *d;
    const STATE *s;

    w64u_lock();
    d = DevOf(hDevice, 0);
    if (d != NULL) {
        s = &d->S;
        memset(Out, 0, sizeof(*Out));
        Out->Vs = s->Vs.Id;
        Out->Ps = s->Ps.Id;
        Out->Layout = s->Layout.Id;
        Out->Blend = s->Blend.Id;
        Out->Depth = s->Depth.Id;
        Out->Raster = s->Raster.Id;
        Out->Topology = s->Topology;
        Out->Rtv0 = s->Rtvs > 0 ? s->Rtv[0].Id : 0;
        Out->Dsv = s->Dsv.Id;
        Out->Rtvs = s->Rtvs;
        Out->Vb0 = s->Vb[0].Id;
        Out->Vb0Stride = s->Vb[0].Stride;
        Out->Vb0Offset = s->Vb[0].Offset;
        Out->Ib = s->Ib;
        Out->IbFormat = s->IbFormat;
        Out->IbOffset = s->IbOffset;
        Out->VsCb0 = s->Cb[0][0].Id;
        Out->PsCb0 = s->Cb[1][0].Id;
        Out->PsSrv0 = s->Srv[1][0];
        Out->PsSmp0 = s->Smp[1][0];
        Out->StencilRef = s->StencilRef;
        Out->SampleMask = s->SampleMask;
    }
    w64u_unlock();
    return d != NULL;
}

/* -------------------------------------------------------------------------------------------------------------- */
/* the report                                                                                                      */

typedef struct WRITER {
    UCHAR  *B;
    ULONG   Size, At, Sections, Flags;
} WRITER;

/* a section of Count records of RecSize bytes from Src (or zeroed, filled by the caller through the result: only
   *Got records fit, perhaps fewer than Count; NULL when none) */
static void *SectionN(WRITER *w, USHORT Type, ULONG RecSize, ULONG Count, const void *Src, ULONG *Got)
{
    W64UMD_SECTION h;
    ULONG Room;
    void *p;

    *Got = 0;
    if (w->At + sizeof(h) > w->Size) {
        w->Flags |= W64UMD_RF_CUT;
        return NULL;
    }
    Room = (w->Size - w->At - (ULONG)sizeof(h)) / RecSize;
    if (Count > Room) {
        Count = Room;
        w->Flags |= W64UMD_RF_CUT;
    }
    if (Count > 0xFFFF) {
        Count = 0xFFFF;
        w->Flags |= W64UMD_RF_CUT;
    }
    h.Type = Type;
    h.Count = (USHORT)Count;
    h.Bytes = Count * RecSize;
    memcpy(w->B + w->At, &h, sizeof(h));
    w->At += sizeof(h);
    p = w->B + w->At;
    if (Src != NULL) {
        memcpy(p, Src, h.Bytes);
    } else {
        memset(p, 0, h.Bytes);
    }
    w->At += h.Bytes;
    w->Sections++;
    *Got = Count;
    return Count != 0 ? p : NULL;
}

static void Section(WRITER *w, USHORT Type, ULONG RecSize, ULONG Count, const void *Src)
{
    ULONG Got;

    (void)SectionN(w, Type, RecSize, Count, Src, &Got);
}

static int IdCmp(ULONG *Ids, ULONG N, ULONG Id)
{
    ULONG lo = 0, hi = N;

    while (lo < hi) {
        ULONG mid = (lo + hi) / 2;
        if (Ids[mid] == Id) {
            return 1;
        }
        if (Ids[mid] < Id) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return 0;
}

static void AddId(ULONG *Ids, ULONG *N, ULONG Id)
{
    ULONG i, k;

    if (Id == 0 || *N == MAX_FRAME_OBJS) {
        return;
    }
    for (i = 0; i < *N && Ids[i] < Id; i++) {
    }
    if (i < *N && Ids[i] == Id) {
        return;
    }
    for (k = *N; k > i; k--) {
        Ids[k] = Ids[k - 1];
    }
    Ids[i] = Id;
    (*N)++;
}

ULONG w64u_report(void *Buffer, ULONG Size)
{
    static W64UMD_OBJECT Objs[MAX_FRAME_OBJS];
    static ULONG Ids[MAX_FRAME_OBJS];
    W64UMD_REPORT r;
    W64UMD_SUMMARY *sum;
    W64UMD_CALLER *cl;
    W64UMD_COUNT *cnt;
    W64UMD_FRAME *fr;
    W64UMD_TEXT *tx;
    WRITER w;
    ULONG i, n, k, Cap, Got, NIds = 0, NObjs = 0;

    if (Buffer == NULL || Size < sizeof(r)) {
        return 0;
    }
    memset(&w, 0, sizeof(w));
    w.B = (UCHAR *)Buffer;
    w.Size = Size;
    w.At = sizeof(r);

    sum = (W64UMD_SUMMARY *)SectionN(&w, W64UMD_S_SUMMARY, sizeof(W64UMD_SUMMARY), 1, NULL, &Got);
    if (sum != NULL) {
        sum->Config = gO.Config;
        sum->Devices = gNDev;
        sum->ObjectsLive = gLive;
        sum->ObjectsPeak = gPeak;
        sum->ObjectsCreated = gCreated;
        sum->ObjectsUntracked = gUntracked;
        sum->ClassOverflow = gClassOverflow;
        sum->UnknownHandles = gUnknown;
        sum->Draws = gDraws;
        sum->DrawsIndexed = gDrawsIndexed;
        sum->Frames = gFrames;
        sum->FramesWithDraws = gFramesWithDraws;
        sum->ShadersCreated = gShCreated;
        sum->ShadersDistinct = gNSh;
        for (i = 0; i < gNSh; i++) {
            switch (gSh[i].Status) {
            case W64UMD_C_OK: sum->CompiledOk++; break;
            case W64UMD_C_PENDING: sum->CompilePending++; break;
            case W64UMD_C_STAGE: case W64UMD_C_DISABLED: sum->CompileSkipped++; break;
            default: sum->CompileFailed++; break;
            }
        }
        sum->CompileThreads = gWorkerStarts;
        sum->CompileUsTotal = gCompileUsTotal;
        sum->CompileUsMax = gCompileUsMax;
        sum->ObserverExceptions = gOffCount;
        sum->ExceptionCode = gOffCode;
        memcpy(sum->MaxBound, gMaxBound, sizeof(sum->MaxBound));
    }
    Section(&w, W64UMD_S_SHADERS, sizeof(W64UMD_SHADER), gNSh, gSh);
    Section(&w, W64UMD_S_RESOURCES, sizeof(W64UMD_RESCLASS), gNRes, gRes);
    Section(&w, W64UMD_S_VIEWS, sizeof(W64UMD_VIEWCLASS), gNView, gView);
    Section(&w, W64UMD_S_BLEND, sizeof(W64UMD_BLEND), gNBlend, gBlend);
    Section(&w, W64UMD_S_DEPTH, sizeof(W64UMD_DEPTH), gNDepth, gDepth);
    Section(&w, W64UMD_S_RASTER, sizeof(W64UMD_RASTER), gNRaster, gRaster);
    Section(&w, W64UMD_S_SAMPLERS, sizeof(W64UMD_SAMPLER), gNSampler, gSampler);
    Section(&w, W64UMD_S_LAYOUTS, sizeof(W64UMD_LAYOUT), gNLayout, gLayout);
    for (i = 0, n = 0; i < 64; i++) {
        n += gTopo[i] != 0;
    }
    cnt = (W64UMD_COUNT *)SectionN(&w, W64UMD_S_TOPOLOGY, sizeof(W64UMD_COUNT), n, NULL, &Got);
    for (i = 0, k = 0; cnt != NULL && i < 64 && k < Got; i++) {
        if (gTopo[i] != 0) {
            cnt[k].Key = (USHORT)i;
            cnt[k++].Count = gTopo[i];
        }
    }
    Section(&w, W64UMD_S_PIPELINES, sizeof(W64UMD_PIPELINE), gNPipe, gPipe);
    Section(&w, W64UMD_S_TARGETS, sizeof(W64UMD_TARGET), gNTarget, gTarget);
    for (i = 0, n = 0; i < 256; i++) {
        n += gCheckFormat[i] != 0;
    }
    cnt = (W64UMD_COUNT *)SectionN(&w, W64UMD_S_CHECK_FORMAT, sizeof(W64UMD_COUNT), n, NULL, &Got);
    for (i = 0, k = 0; cnt != NULL && i < 256 && k < Got; i++) {
        if (gCheckFormat[i] != 0) {
            cnt[k].Key = (USHORT)i;
            cnt[k++].Count = gCheckFormat[i];
        }
    }
    for (i = 0, n = 0; i < 256; i++) {
        n += gCheckMs[i].Count != 0;
    }
    {
        W64UMD_CHECKMS *m = (W64UMD_CHECKMS *)SectionN(&w, W64UMD_S_CHECK_MS, sizeof(W64UMD_CHECKMS), n, NULL,
                                                       &Got);
        for (i = 0, k = 0; m != NULL && i < 256 && k < Got; i++) {
            if (gCheckMs[i].Count != 0) {
                m[k++] = gCheckMs[i];
            }
        }
    }
    for (i = 0; i < gNChain; i++) {
        if (!gChain[i].Resolved) {
            Resolve(&gChain[i]);
        }
    }
    cl = (W64UMD_CALLER *)SectionN(&w, W64UMD_S_CALLERS, sizeof(W64UMD_CALLER), gNChain, NULL, &Got);
    for (i = 0; cl != NULL && i < Got; i++) {
        cl[i].Slot = gChain[i].Slot;
        cl[i].Depth = gChain[i].Depth;
        cl[i].Count = gChain[i].Count;
        memcpy(cl[i].F, gChain[i].F, sizeof(cl[i].F));
    }
    Section(&w, W64UMD_S_MODULES, sizeof(W64UMD_MODULE), gNModule, gModule);

    /* the captured frame, and the objects it names (those still alive) */
    Cap = gCur ^ 1;
    if (gCapValid) {
        for (i = 0; i < gEvN[Cap]; i++) {
            const W64UMD_EVENT *e = &gEv[Cap][i];
            if (e->Kind <= W64UMD_E_DRAW_INSTANCED) {
                ULONG L[] = { e->Vs, e->Ps, e->Layout, e->Blend, e->Depth, e->Raster, e->Rtv0, e->Dsv, e->Vb0,
                              e->Ib, e->VsCb0, e->PsCb0, e->PsSrv[0], e->PsSrv[1], e->PsSmp[0], e->PsSmp[1] };
                for (k = 0; k < sizeof(L) / sizeof(L[0]); k++) {
                    AddId(Ids, &NIds, L[k]);
                }
            } else {
                AddId(Ids, &NIds, e->A);
                if (e->Kind == W64UMD_E_COPY || e->Kind == W64UMD_E_COPY_REGION) {
                    AddId(Ids, &NIds, e->B);
                }
            }
        }
        /* views name their resources */
        for (i = 0; i < MAX_OBJ; i++) {
            const OBJ *o = &gObj[i];
            if (o->H != NULL && o->Kind >= K_SRV && o->Kind <= K_UAV && IdCmp(Ids, NIds, o->Id)) {
                AddId(Ids, &NIds, o->Info);
            }
        }
        for (i = 0; i < MAX_OBJ && NObjs < MAX_FRAME_OBJS; i++) {
            const OBJ *o = &gObj[i];
            W64UMD_OBJECT *x;
            if (o->H == NULL || !IdCmp(Ids, NIds, o->Id)) {
                continue;
            }
            x = &Objs[NObjs++];
            memset(x, 0, sizeof(*x));
            x->Id = o->Id;
            x->Kind = o->Kind;
            x->Dim = o->Dim;
            x->Format = o->Format;
            x->W = o->W;
            x->H = o->Hgt;
            x->Info = o->Kind >= K_SRV && o->Kind <= K_UAV ? o->Info :
                      o->Kind == K_RES ? o->Info : (o->Cls != NO_CLASS ? (ULONG)o->Cls + 1 : 0);
            x->Extra = o->Extra;
        }
    }
    fr = (W64UMD_FRAME *)SectionN(&w, W64UMD_S_FRAME, sizeof(W64UMD_FRAME), gCapValid ? 1 : 0, NULL, &Got);
    if (fr != NULL && gCapValid) {
        fr->Number = gCapNumber;
        fr->Events = gEvN[Cap];
        fr->Draws = gEvDraws[Cap];
        fr->Flags = gEvCut[Cap];
        fr->Objects = NObjs;
        Section(&w, W64UMD_S_EVENTS, sizeof(W64UMD_EVENT), gEvN[Cap], gEv[Cap]);
        Section(&w, W64UMD_S_OBJECTS, sizeof(W64UMD_OBJECT), NObjs, Objs);
    }
    for (i = 0, n = 0; i < gNSh; i++) {
        n += gShMsg[i][0] != 0;
    }
    tx = (W64UMD_TEXT *)SectionN(&w, W64UMD_S_ERRORS, sizeof(W64UMD_TEXT), n, NULL, &Got);
    for (i = 0, k = 0; tx != NULL && i < gNSh && k < Got; i++) {
        if (gShMsg[i][0] != 0) {
            tx[k].Key = (USHORT)i;
            memcpy(tx[k].Text, gShMsg[i], sizeof(tx[k].Text));
            tx[k].Text[sizeof(tx[k].Text) - 1] = 0;
            k++;
        }
    }

    memset(&r, 0, sizeof(r));
    r.Magic = W64UMD_REPORT_MAGIC;
    r.Version = W64UMD_REPORT_VERSION;
    r.Size = w.At;
    r.Build = W64UMD_BUILD;
    r.Flags = w.Flags | (gOffCount != 0 ? W64UMD_RF_OBS_OFF : 0) |
              (gO.Config & W64UMD_CFG_NO_COMPILE ? W64UMD_RF_NO_COMPILE : 0) |
              (gO.Config & W64UMD_CFG_FL10 ? W64UMD_RF_FL10 : 0);
    r.Sections = w.Sections;
    r.TickMs = 0;
    memcpy(w.B, &r, sizeof(r));
    __atomic_store_n(&gDirty, 0, __ATOMIC_RELAXED);
    return w.At;
}

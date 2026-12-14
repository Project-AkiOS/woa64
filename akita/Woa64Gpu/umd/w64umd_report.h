/*
 * w64umd_report.h: the stage-2 report of Woa64GpuUmd.dll, one per process: what its Direct3D devices created, how
 * they drew, the shaders compiled in-process for the Mali, and one captured frame. Built by observe.c, sent to the
 * miniport in W64UMD_CHUNKs (w64umd_esc.h), which keeps the latest complete report of each process and writes it
 * to a file (census.py --file decodes it). The miniport treats it as opaque bytes.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Layout: W64UMD_REPORT, then Sections times { W64UMD_SECTION, Count records of Bytes / Count bytes each }. All
 * little-endian, records packed as declared (sizes asserted below). Object ids (resources, views, states, layouts,
 * shaders) count up from 1 in creation order in the process and are never reused; 0 is "none".
 */
#ifndef W64UMD_REPORT_H
#define W64UMD_REPORT_H

#define W64UMD_REPORT_MAGIC     0x52343657u     /* "W64R" */
#define W64UMD_REPORT_VERSION   1u
#define W64UMD_REPORT_MAX       0x10000u        /* bytes; sections that do not fit are cut (W64UMD_RF_CUT) */

/* W64UMD_REPORT.Flags */
#define W64UMD_RF_CUT           0x01u   /* a section did not fit and was shortened */
#define W64UMD_RF_OBS_OFF       0x02u   /* the observers were switched off after an exception in one of them */
#define W64UMD_RF_NO_COMPILE    0x04u   /* configuration: no in-process compile */
#define W64UMD_RF_FL10          0x08u   /* configuration: feature level 10_0 announced (cap 0x82 masked) */

typedef struct W64UMD_REPORT {
    ULONG   Magic;
    ULONG   Version;
    ULONG   Size;                       /* bytes, this header included */
    ULONG   Build;                      /* W64UMD_BUILD */
    ULONG   Flags;
    ULONG   Sections;
    ULONG64 TickMs;                     /* when it was built (GetTickCount64) */
} W64UMD_REPORT;                        /* 0x20 */

typedef struct W64UMD_SECTION {
    USHORT  Type;                       /* W64UMD_S_* */
    USHORT  Count;
    ULONG   Bytes;                      /* the records after this header */
} W64UMD_SECTION;

enum w64umd_section {
    W64UMD_S_SUMMARY = 1,               /* W64UMD_SUMMARY x 1 */
    W64UMD_S_RESOURCES = 2,             /* W64UMD_RESCLASS: distinct resource descriptions */
    W64UMD_S_VIEWS = 3,                 /* W64UMD_VIEWCLASS */
    W64UMD_S_BLEND = 4,                 /* W64UMD_BLEND: distinct blend states */
    W64UMD_S_DEPTH = 5,                 /* W64UMD_DEPTH */
    W64UMD_S_RASTER = 6,                /* W64UMD_RASTER */
    W64UMD_S_SAMPLERS = 7,              /* W64UMD_SAMPLER */
    W64UMD_S_LAYOUTS = 8,               /* W64UMD_LAYOUT: distinct input layouts */
    W64UMD_S_SHADERS = 9,               /* W64UMD_SHADER: every distinct shader, with its in-process compile */
    W64UMD_S_TOPOLOGY = 10,             /* W64UMD_COUNT: Key = D3D10_DDI_PRIMITIVE_TOPOLOGY, draws */
    W64UMD_S_PIPELINES = 11,            /* W64UMD_PIPELINE: distinct draw-time pipelines */
    W64UMD_S_TARGETS = 12,              /* W64UMD_TARGET: render target / depth formats at draw time */
    W64UMD_S_CHECK_FORMAT = 13,         /* W64UMD_COUNT: Key = DXGI_FORMAT asked by CheckFormatSupport */
    W64UMD_S_CHECK_MS = 14,             /* W64UMD_CHECKMS: CheckMultisampleQualityLevels by format */
    W64UMD_S_CALLERS = 15,              /* W64UMD_CALLER: call chains into chosen DDIs */
    W64UMD_S_MODULES = 16,              /* W64UMD_MODULE: modules the call chains name */
    W64UMD_S_FRAME = 17,                /* W64UMD_FRAME x 1: the captured frame */
    W64UMD_S_EVENTS = 18,               /* W64UMD_EVENT: its draws, clears and copies with the state of each */
    W64UMD_S_OBJECTS = 19,              /* W64UMD_OBJECT: the objects the captured frame names */
    W64UMD_S_ERRORS = 20,               /* W64UMD_TEXT: first messages of failed compiles (Key = shader index) */
};

/* bound-slot maxima (W64UMD_SUMMARY.MaxBound[]): the highest slot + 1 seen bound at a draw */
enum w64umd_bound {
    W64UMD_B_VB, W64UMD_B_VS_CB, W64UMD_B_PS_CB, W64UMD_B_VS_SRV, W64UMD_B_PS_SRV, W64UMD_B_VS_SMP, W64UMD_B_PS_SMP,
    W64UMD_B_RTV, W64UMD_B_VIEWPORTS, W64UMD_B_SCISSORS, W64UMD_B_COUNT = 16
};

/* W64UMD_SHADER.Status: 0 compiled, else why not */
enum w64umd_compile {
    W64UMD_C_OK = 0,
    W64UMD_C_FORMAT = 1,                /* the front end: malformed (W64DXBC_ERROR_FORMAT) */
    W64UMD_C_UNSUPPORTED = 2,           /* the front end: valid, not handled yet (message names it) */
    W64UMD_C_INTERNAL = 3,              /* the compiler gave an error */
    W64UMD_C_FATAL = 4,                 /* the compiler aborted (assert/abort/unreachable): Detail = source line */
    W64UMD_C_EXCEPTION = 5,             /* a hardware exception in the compiler: Detail = its code */
    W64UMD_C_STAGE = 6,                 /* not a vertex or pixel shader: not compiled (yet) */
    W64UMD_C_DISABLED = 7,              /* in-process compile switched off */
    W64UMD_C_NO_MEMORY = 8,
    W64UMD_C_INIT = 9,                  /* the compiler did not initialise */
    W64UMD_C_PENDING = 10,              /* queued, not compiled yet */
    W64UMD_C_DROPPED = 11,              /* not queued: queue full, or the compile thread gave up */
};

typedef struct W64UMD_SUMMARY {
    ULONG   Config;                     /* W64UMD_CFG_* the UMD runs with */
    ULONG   Devices;                    /* devices with state tracked */
    ULONG   ObjectsLive, ObjectsPeak, ObjectsCreated, ObjectsUntracked; /* untracked: the table was full */
    ULONG   ClassOverflow;              /* descriptions not counted: a census table was full */
    ULONG   UnknownHandles;             /* a setter named a handle we have no object for */
    ULONG   Draws, DrawsIndexed;
    ULONG   Frames, FramesWithDraws;    /* presents seen, and those after at least one draw */
    ULONG   ShadersCreated, ShadersDistinct;
    ULONG   CompiledOk, CompileFailed, CompilePending, CompileSkipped;
    ULONG   CompileThreads;             /* compile threads started */
    ULONG   CompileUsTotal, CompileUsMax;
    ULONG   ObserverExceptions, ExceptionCode;
    UCHAR   MaxBound[W64UMD_B_COUNT];
    ULONG   Reserved[5];
} W64UMD_SUMMARY;                       /* 0x80 */

typedef struct W64UMD_RESCLASS {
    UCHAR   Dim;                        /* D3D10DDIRESOURCE_TYPE; 0xFF: opened (shared), description unknown */
    UCHAR   Usage;
    UCHAR   Samples;
    UCHAR   Flags;                      /* 1 mips > 1, 2 array > 1, 4 primary, 8 initial data */
    USHORT  Format;
    USHORT  Pad;
    ULONG   Bind, Misc, Map;            /* (everything up to here tells classes apart) */
    ULONG   Count, Live;
    USHORT  MaxW, MaxH;                 /* texels (buffers: bytes, up to 65535) */
    UCHAR   MipsMax;
    UCHAR   Pad2[3];
} W64UMD_RESCLASS;                      /* 0x24 */

typedef struct W64UMD_VIEWCLASS {
    UCHAR   Kind;                       /* 1 SRV, 2 RTV, 3 DSV, 4 UAV */
    UCHAR   Dim;
    USHORT  Format;
    USHORT  ResFormat;                  /* the resource's (0: unknown, opened) */
    UCHAR   ResDim;
    UCHAR   Flags;                      /* DSV flags */
    ULONG   Count, Live;
} W64UMD_VIEWCLASS;                     /* 0x10 */

typedef struct W64UMD_RTBLEND {
    UCHAR   Enable, LogicEnable, Src, Dst, Op, SrcA, DstA, OpA, Logic, Mask, Pad[2];
} W64UMD_RTBLEND;                       /* 0x0C */

typedef struct W64UMD_BLEND {
    UCHAR   AlphaToCoverage, Independent, OthersDiffer, Pad;   /* OthersDiffer: RT1..7 not all equal to RT0 */
    W64UMD_RTBLEND Rt0;
    ULONG   Count, Uses;                /* created; bound at a draw */
} W64UMD_BLEND;                         /* 0x18 */

typedef struct W64UMD_DEPTH {
    UCHAR   DepthEnable, WriteMask, Func, StencilEnable, FrontEnable, BackEnable, ReadMask, StencilWriteMask;
    UCHAR   Front[4], Back[4];          /* fail, depth fail, pass, func */
    ULONG   Count, Uses;
} W64UMD_DEPTH;                         /* 0x18 */

typedef struct W64UMD_RASTER {
    UCHAR   Fill, Cull, FrontCCW, DepthClip, Scissor, Multisample, AALine, ForcedSamples;
    LONG    DepthBias;
    float   BiasClamp, SlopeBias;
    ULONG   Count, Uses;
} W64UMD_RASTER;                        /* 0x1C */

typedef struct W64UMD_SAMPLER {
    ULONG   Filter;
    UCHAR   U, V, W, Compare;
    ULONG   MaxAnisotropy;
    float   MipBias, MinLod, MaxLod;
    float   Border[4];
    ULONG   Count, Uses;
} W64UMD_SAMPLER;                       /* 0x30 */

#define W64UMD_MAX_ELEMENTS 16
typedef struct W64UMD_ELEMENT {
    UCHAR   Register, Slot, Class, StepRate;
    USHORT  Format, Offset;
} W64UMD_ELEMENT;                       /* 8 */

typedef struct W64UMD_LAYOUT {
    UCHAR   Elements;                   /* given (only the first W64UMD_MAX_ELEMENTS are kept) */
    UCHAR   Pad[3];
    ULONG   Count, Uses;
    W64UMD_ELEMENT E[W64UMD_MAX_ELEMENTS];
} W64UMD_LAYOUT;                        /* 0x8C */

typedef struct W64UMD_SHADER {
    ULONG64 Hash;                       /* FNV-1a 64 of the token stream and the signatures */
    UCHAR   Stage;                      /* D3D program type: 0 pixel, 1 vertex, 2 geometry, 3 hull, 4 domain, 5 compute */
    UCHAR   Status;                     /* W64UMD_C_* */
    UCHAR   Inputs, Outputs;            /* signature entries */
    ULONG   Version;                    /* the version token */
    ULONG   Tokens;                     /* dwords */
    ULONG   Created, Binds, Draws;
    ULONG   CompileUs;                  /* the compile on the compile thread */
    ULONG   OutBytes;                   /* Valhall code */
    USHORT  DxbcInstructions;
    UCHAR   WorkRegs;
    UCHAR   Pad;
    ULONG   Instructions;               /* Valhall instructions (the compiler's statistics) */
    ULONG   TlsBytes;
    ULONG   Detail;                     /* FATAL: source line; EXCEPTION: code; else the message's hash */
    ULONG   QueueUs;                    /* from creation to the compile's start */
} W64UMD_SHADER;                        /* 0x40 */

typedef struct W64UMD_COUNT {
    USHORT  Key;
    USHORT  Pad;
    ULONG   Count;
} W64UMD_COUNT;                         /* 8 */

typedef struct W64UMD_PIPELINE {
    USHORT  Vs, Ps;                     /* shader index + 1 (W64UMD_S_SHADERS order), 0: none */
    UCHAR   Layout, Blend, Depth, Raster; /* class index + 1, 0: none/unknown */
    UCHAR   Topology, Rtvs;
    USHORT  Rt0Format, DsvFormat;
    UCHAR   Rt0Samples, Pad;
    ULONG   Draws;
} W64UMD_PIPELINE;                      /* 0x14 */

typedef struct W64UMD_TARGET {
    USHORT  Format;
    UCHAR   Samples, Kind;              /* Kind: 0 RTV, 1 DSV */
    ULONG   Draws;
    USHORT  MaxW, MaxH;
} W64UMD_TARGET;                        /* 0x0C */

typedef struct W64UMD_CHECKMS {
    USHORT  Format;
    USHORT  FlagsSeen;
    ULONG   Count;
    ULONG   SampleCounts;               /* bit n - 1: SampleCount n asked (n <= 31); bit 31: larger */
} W64UMD_CHECKMS;                       /* 0x0C */

#define W64UMD_CALLER_FRAMES 6
typedef struct W64UMD_FRAMEREF {
    USHORT  Module;                     /* index + 1 in W64UMD_S_MODULES; 0: unknown (Rva is then the low address bits) */
    USHORT  Pad;
    ULONG   Rva;
} W64UMD_FRAMEREF;

typedef struct W64UMD_CALLER {
    USHORT  Slot;                       /* device table entry */
    UCHAR   Depth;
    UCHAR   Pad;
    ULONG   Count;
    W64UMD_FRAMEREF F[W64UMD_CALLER_FRAMES]; /* F[0]: the return address into the runtime */
} W64UMD_CALLER;                        /* 0x38 */

typedef struct W64UMD_MODULE {
    ULONG64 Base;
    ULONG   Size;
    ULONG   Pad;
    char    Name[32];
} W64UMD_MODULE;                        /* 0x30 */

typedef struct W64UMD_FRAME {
    ULONG   Number;                     /* presents before it */
    ULONG   Events, Draws, Flags;       /* Flags: 1 events cut */
    ULONG   Objects;                    /* in W64UMD_S_OBJECTS */
    ULONG   Reserved[3];
} W64UMD_FRAME;                         /* 0x20 */

enum w64umd_event_kind {
    W64UMD_E_DRAW_INDEXED = 1, W64UMD_E_DRAW = 2, W64UMD_E_DRAW_INDEXED_INSTANCED = 3, W64UMD_E_DRAW_INSTANCED = 4,
    W64UMD_E_CLEAR_RTV = 5, W64UMD_E_CLEAR_DSV = 6, W64UMD_E_COPY = 7, W64UMD_E_COPY_REGION = 8,
    W64UMD_E_UPDATE = 9, W64UMD_E_MAP_DISCARD = 10, W64UMD_E_DISCARD = 11,
};

/* one event of the captured frame; for draws the pipeline state at the draw (object ids), else A/B/C say what */
typedef struct W64UMD_EVENT {
    UCHAR   Kind, Topology, Rtvs, Viewports;
    ULONG   A, B, C, D;                 /* draws: count, start, base vertex, instances; others: object ids */
    ULONG   Vs, Ps, Layout, Blend, Depth, Raster;
    ULONG   Rtv0, Dsv;
    ULONG   Vb0, Vb0Offset;
    USHORT  Vb0Stride;
    UCHAR   Vbs, Pad;
    ULONG   Ib, IbOffset;
    USHORT  IbFormat;
    UCHAR   VsCbs, PsCbs;
    ULONG   VsCb0, PsCb0;
    UCHAR   PsSrvs, PsSmps, VsSrvs, VsSmps;
    ULONG   PsSrv[2], PsSmp[2];
    float   Vp0[4];                     /* x, y, width, height */
    LONG    Sc0[4];                     /* left, top, right, bottom */
    ULONG   BlendMask, StencilRef;
    ULONG   StateHash;                  /* FNV-1a over the whole state (every slot), to tell draws apart */
} W64UMD_EVENT;                         /* 0x94 */

typedef struct W64UMD_OBJECT {
    ULONG   Id;
    UCHAR   Kind;                       /* 1 resource, 2 SRV, 3 RTV, 4 DSV, 5 UAV, 6 layout, 7 blend, 8 depth,
                                           9 raster, 10 sampler, 11 shader */
    UCHAR   Dim;
    USHORT  Format;
    USHORT  W, H;
    ULONG   Info;                       /* resource: bind flags; view: its resource's id; state/layout: class
                                           index + 1; shader: shader index + 1 */
    ULONG   Extra;                      /* resource: usage << 24 | samples << 16 | mips << 8 | array (low 8 bits) */
} W64UMD_OBJECT;                        /* 0x14 */

typedef struct W64UMD_TEXT {
    USHORT  Key;
    USHORT  Pad;
    char    Text[60];
} W64UMD_TEXT;                          /* 0x40 */

#endif

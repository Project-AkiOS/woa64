/*
 * w64umd.h: Woa64GpuUmd's portable core: the census (census.c, thunks.S), the stage-2 observers and report
 * (observe.c) and the in-process shader compile (shader.c), kept free of Windows APIs so that the host tests run them
 * as they are (aarch64 Linux under qemu; shader.c natively). umd.c is the Windows half: the exports, the rasterizer
 * it forwards to, the escapes, the compile thread and the containment of anything that fails on our side.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef W64UMD_H
#define W64UMD_H

#include <stddef.h>
#include <stdint.h>
#ifdef _WIN32
#include <windows.h>
#else
typedef uint8_t  UCHAR;
typedef uint16_t USHORT;
typedef uint32_t ULONG;
typedef int32_t  LONG;
typedef uint64_t ULONG64;
#endif

#include "w64umd_esc.h"
#include "w64umd_report.h"
#include "w64umd_thunks.h"
#include "w64ddi.h"

struct W64U_CAPTURE;                /* w64cap.h */

#define W64UMD_BUILD        2u      /* W64UMD_CENSUS.Build: bump when what the census means changes */
#define W64U_SEND_MS        4000u   /* the first device call this long after the last census sends one */
#define W64U_MAX_DEVICES    64u
#define W64U_DXGI_WRAP      18u     /* DXGI1_3_DDI_BASE_FUNCTIONS: what the rasterizer fills, whatever the version */

/* the platform: time, a lock, and the escapes */
typedef struct W64U_DEVREC {
    void   *hDrv;                   /* the driver's device handle (D3D10DDI_HDEVICE.pDrvPrivate), NULL: free */
    void   *Ctx[3];                 /* the platform's: runtime adapter, runtime device, kernel callbacks */
} W64U_DEVREC;

typedef struct W64U_PLATFORM {
    ULONG64 (*Ticks)(void);         /* milliseconds */
    void    (*Lock)(void);
    void    (*Unlock)(void);
    void    (*Send)(const W64U_DEVREC *Dev, W64UMD_CENSUS *Census);
    /* stage 2, optional (NULL: counting only, as stage 1) */
    void    (*Observe)(ULONG Slot, const ULONG64 *Args);   /* runs w64u_observe, containing any fault */
    void    (*SendReport)(const W64U_DEVREC *Dev);              /* builds the report (w64u_report), sends it */
    /* stage 3, optional: whether a call wants its observer after it too (w64u_wants_after), and that observer
       (w64u_observe_after, contained); Ret: the call's x0 */
    int     (*WantsAfter)(ULONG Slot);
    void    (*After)(ULONG Slot, const ULONG64 *Args, ULONG64 Ret);
} W64U_PLATFORM;

void   w64u_init(const W64U_PLATFORM *Platform);

/* Replace each non-NULL entry of Table[0..Slots) by its thunk. Returns the variant, or -1 when the table was left
   alone (too many slots, no variant left). DestroySlot: the entry that ends a device (a census is sent from it). */
int    w64u_wrap_device(ULONG Interface, void **Table, ULONG Slots, ULONG DestroySlot);
int    w64u_wrap_dxgi(void **Table, ULONG Slots);
void   w64u_flag(ULONG Flags);

void   w64u_count(ULONG Slot);
void   w64u_note_open(ULONG Interface, ULONG Version);
void   w64u_note_versions(const ULONG64 *Versions, ULONG Count);
void   w64u_note_cap(ULONG Type, ULONG DataSize, int Ok, ULONG Value);
void   w64u_note_create(ULONG Interface, ULONG Version, ULONG Flags, LONG Hr);

int    w64u_device_add(void *hDrv, void *Ctx0, void *Ctx1, void *Ctx2);
void   w64u_send(void *hDrv, ULONG Flags);

/* thunks.S */
extern char   w64u_thunks[];
extern char   w64u_thunks_end[];
void  *w64u_enter(ULONG Index, const ULONG64 *Args);
void   w64u_after(ULONG Index, const ULONG64 *Args, ULONG64 Ret);
/* the device's record (under the census lock); 0: unknown device */
int    w64u_device_rec(void *hDrv, W64U_DEVREC *Out);

/* for the host test */
ULONG64 w64u_calls(ULONG Slot);
void   w64u_snapshot(W64UMD_CENSUS *C, ULONG Flags);

/* ---------------------------------------------------------------------------------------------------------------- */
/* stage 2: observers (observe.c)                                                                                    */

/* Observer slots: device table entry s is W64U_OBS_DEVICE + s, DXGI entry s is W64U_OBS_DXGI + s. Args: the saved
   x0..x8 of the call; Args[-2] / Args[-1] are the caller's frame pointer and return address (thunks.S frame). */
#define W64U_OBS_DEVICE     0x000u
#define W64U_OBS_DXGI       0x100u

#define W64U_SIG_MAX        32      /* signature entries kept per stage */

/* a shader waiting for the compile thread */
typedef struct W64U_JOB {
    ULONG   Shader;                 /* index in the report's shader table */
    ULONG   Stage;                  /* program type */
    ULONG   Tokens;                 /* dwords of Code */
    ULONG   Inputs, Outputs;
    ULONG64 Queued;                 /* Micros() */
    W64D_SIGENTRY In[W64U_SIG_MAX], Out[W64U_SIG_MAX];
    struct W64U_JOB *Next;
    ULONG   Code[1];                /* Tokens dwords */
} W64U_JOB;

/* what a compile gave */
typedef struct W64U_CRESULT {
    ULONG   Status;                 /* W64UMD_C_* */
    ULONG   Detail;
    ULONG   OutBytes;
    ULONG   Instructions;
    ULONG   DxbcInstructions;
    ULONG   WorkRegs;
    ULONG   TlsBytes;
    ULONG   Us;                     /* set by the caller of Compile */
    char    Message[60];
} W64U_CRESULT;

#define W64U_KM_NONE    0xFFFFFFFFu

typedef struct W64U_OBS_PLATFORM {
    ULONG   Config;                 /* W64UMD_CFG_* */
    ULONG64 (*Micros)(void);
    void   *(*Alloc)(size_t Size);  /* zeroed */
    void    (*Free)(void *p);
    /* the compile thread: StartWorker runs w64u_worker() on a new thread (0: started); Wake/Wait an auto-reset
       event. Compile runs one job contained: returns 0 to go on, 1 when the thread must end (its stack is spent) */
    int     (*StartWorker)(void);
    void    (*Wake)(void);
    void    (*Wait)(void);
    int     (*Compile)(const W64U_JOB *Job, W64U_CRESULT *Out);
    /* call chains: the module holding Address (name, base, size; 0: none), and whether a frame pointer can be read */
    int     (*ModuleOf)(ULONG64 Address, char Name[32], ULONG64 *Base, ULONG *Size);
    int     (*FrameOk)(ULONG64 Fp);
    /* stage 3 step A, optional (NULL: no replay): the time since boot (ms), and the job's build on the compile
       thread, contained (w64u_replay_a0's contract; *Why 7: it raised an exception) */
    ULONG64 (*UptimeMs)(void);
    ULONG   (*Build)(const struct W64U_CAPTURE *Cap, void *Out, ULONG Size, ULONG *Why);
    ULONG64 ReplayAfterMs;          /* the first captured frame this long after boot arms the replay */
    /* step A1, optional: the captured frame is complete; called under the lock from its present, before the present
       goes on to the rasterizer (the miniport keeps the image the next flip shows, and copies the surfaces of other
       processes the frame read: Km[0..Surfaces), step A2) */
    void    (*Mark)(void *hDevice, ULONG Frame, const ULONG *Km, ULONG Surfaces, ULONG Target);
    /* step A2, optional: what the miniport knows of an allocation the process opened (OpenResource, under the
       lock); 0: described (Format: DXGI_FORMAT, 32-bit pixels only; Pitch: bytes a row) */
    int     (*Describe)(void *hDevice, ULONG Km, ULONG *Width, ULONG *Height, ULONG *Format, ULONG *Pitch);
    /* optional: from now the kernel handle of the one allocation the rasterizer makes on this thread goes to *Km
       (0 before; W64U_KM_NONE: it made several); NULL: no more. Called before the rasterizer's CreateResource, and
       with NULL from the thread's next call */
    void    (*KmNote)(ULONG *Km);
    /* optional (the direct path): the compile thread built the armed frame's job (or failed to); the present waits
       for that, at most Ms */
    void    (*BuiltSet)(void);
    void    (*BuiltWait)(ULONG Ms);
    /* step B0, optional (Config W64UMD_CFG_REPLAY_LOOP): a job (or Bytes 0 and Why) to the miniport, from a present
       under the lock; returns its W64UMD_JOB_* answer */
    LONG    (*SendJob)(void *hDevice, const void *Job, ULONG Bytes, ULONG Why, ULONG Frame, ULONG CaptureUs,
                       ULONG BuildUs, ULONG SendUs);
} W64U_OBS_PLATFORM;

void   w64u_observe_init(const W64U_OBS_PLATFORM *Platform);
/* the observer entry (Platform.Observe calls it); Slot as above */
void   w64u_observe(ULONG Slot, const ULONG64 *Args);
/* step A1: whether a device call needs w64u_observe_after too (the Maps, while the shadows are kept), and that
   observer (Ret: the call's x0) */
int    w64u_wants_after(ULONG Slot);
void   w64u_observe_after(ULONG Slot, const ULONG64 *Args, ULONG64 Ret);
/* an exception escaped an observer (Code): no more observing (the report says so); releases the lock if the
   observer held it */
void   w64u_observe_fault(ULONG Code);
/* the census lock (the platform's), which every observer and the report run under */
void   w64u_lock(void);
void   w64u_unlock(void);
/* the compile thread's body: takes jobs until Compile says stop */
void   w64u_worker(void);
/* builds the report into Buffer (at most Size bytes); returns its size. Under the platform's lock. */
ULONG  w64u_report(void *Buffer, ULONG Size);
/* a compile result came in since the last report (a census goes out at the next call) */
int    w64u_report_dirty(void);

/* for the host tests */
typedef struct W64U_STATEVIEW {
    ULONG Vs, Ps, Layout, Blend, Depth, Raster, Topology, Rtv0, Dsv, Rtvs;
    ULONG Vb0, Vb0Stride, Vb0Offset, Ib, IbFormat, IbOffset, VsCb0, PsCb0, PsSrv0, PsSmp0;
    ULONG StencilRef, SampleMask;
} W64U_STATEVIEW;
int    w64u_state_of(void *hDevice, W64U_STATEVIEW *Out);   /* the device's current state; 0: unknown device */
ULONG  w64u_object_id(const void *Handle);                    /* 0: no live object */
ULONG  w64u_objects_live(void);

/* shader.c: the in-process compile of one job (w64gpucc); the platform wraps it (Compile) */
int    w64u_compile(const W64U_JOB *Job, W64U_CRESULT *Out);
/* the DXBC container the compile builds from the runtime's token stream and signatures (also for the tests);
   returns its size, 0 when Size is too small; Buffer NULL: the size it needs */
size_t w64u_container(const W64U_JOB *Job, void *Buffer, size_t Size);
/* shader.c: the compiler set up (once, on the compile thread); 0: ready */
int    w64u_cc_ready(void);

/* ---------------------------------------------------------------------------------------------------------------- */
/* stage 3 step A: a replay job for the miniport (replay.c builds it, w64rj.h)                                       */

/* A0: a clear and one triangle of the compiler's test shaders into a 256 x 256 BGRA8 target. Builds the job into
   Out (at most Size bytes) on the compile thread; returns its bytes, 0 when it could not (*Why: 1 compiler, 2 test
   shaders, 3 shaders not as expected, 4 memory, 5 too large, 6 failed its own check) */
ULONG  w64u_replay_a0(void *Out, ULONG Size, ULONG *Why);

/* A1: the captured frame (w64cap.h) redrawn twice into full-size targets (the miniport compares them with the image
   the frame presented). *Why as A0's, and 10: no draw of the frame could be replayed, 11: step B, no room for
   the preload draw */
struct W64U_CAPTURE;
ULONG  w64u_replay_a1(const struct W64U_CAPTURE *Cap, void *Out, ULONG Size, ULONG *Why);
/* the replay builds' kept shader pairs (replay.c): found, compiled anew, entries replaced, compiled for one build
   only (every entry that build's) */
typedef struct W64U_PAIR_STATS {
    ULONG   Hits, Misses, Replaced, Uncached;
} W64U_PAIR_STATS;
void   w64u_replay_pair_stats(W64U_PAIR_STATS *Out);
/* step B: the preload draw's shaders (replay.c; Pixel 0 the vertex shader), NULL: no memory */
const W64U_JOB *w64u_preload_shader(ULONG Pixel);
struct W64U_CAPTURE;
const struct W64U_CAPTURE *w64u_stepb_capture(const struct W64U_CAPTURE *In, ULONG *Preload);

/* observe.c: the replay's state. The first Present of the captured device at least Platform.ReplayAfterMs after the
   start arms it; the compile thread then builds the job (Platform.Build), and the next census send carries it
   (Platform.SendReplay, once). */
#define W64U_RP_OFF         0u      /* not armed yet (or switched off) */
#define W64U_RP_ARMED       1u      /* the compile thread builds it */
#define W64U_RP_READY       2u      /* built: goes out with the next census */
#define W64U_RP_SENT        3u
#define W64U_RP_FAILED      4u
#define W64U_RP_CAPTURING   5u      /* A1: the frame after the arming one is being recorded */
/* B0 (W64UMD_CFG_REPLAY_LOOP): after each job is sent from a present, back to OFF until N more frames passed; a
   miniport answer other than ACCEPTED or BUSY ends it (SENT, shadows off) */
#define W64U_REPLAY_BUF     0x400000u   /* bytes the job may take (W64RJ_MOST) */
ULONG  w64u_replay_state(void);
/* under the census lock, at a census send: the job to send (READY: *Bytes of it), or NULL; *Why: the build's failure
   once FAILED (0: nothing to tell). The caller sends what it got and calls w64u_replay_sent */
const void *w64u_replay_job(ULONG *Bytes, ULONG *Why);
void   w64u_replay_sent(void);

#endif

/*
 * census.c: counts the Direct3D DDI calls of this process on their way to the system's software rasterizer.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * After the rasterizer has filled the runtime's device and DXGI function tables, every non-NULL entry is replaced by
 * a thunk (thunks.S) that knows its table variant and entry: w64u_enter counts the call and hands back the
 * rasterizer's own function, which the thunk then branches to with the caller's registers and stack as they were.
 * Handles, callbacks and private memory stay the rasterizer's; nothing is interposed but the call itself. A table
 * that cannot be wrapped (unknown size, no variant left) is left as filled: those calls go straight through.
 *
 * Counting is lock-free (atomic adds); building and sending a census happens under the platform's lock. A census
 * goes out after CreateDevice, from DestroyDevice, and from the first device call (or DXGI present) at least
 * W64U_SEND_MS after the previous one: every 4 s while the process draws, at its next call after it was idle (one
 * second after the last one when a shader compile finished since). Stage 2: with the platform's Observe, each call
 * is shown to the observers (observe.c) before it goes on, and the report follows each census (SendReport).
 */
#include "w64umd.h"

#define NSLOTS 512u                     /* 10-bit slot numbers, W64UMD_SLOT_* */

typedef struct W64U_VARIANT {
    ULONG   Used;
    ULONG   Interface;
    ULONG   Slots;
    ULONG   DestroySlot;                /* ~0: none */
    void   *Orig[W64U_DEV_SLOTS];
} W64U_VARIANT;

static W64U_PLATFORM    gP;
static W64U_VARIANT          gDev[W64U_DEV_VARIANTS];
static W64U_VARIANT          gDxgi[W64U_DXGI_VARIANTS];
static ULONG64          gCount[NSLOTS];
static ULONG64          gTotal;
static ULONG            gSeqN;
static USHORT           gSeq[W64UMD_MAX_SEQ];
static ULONG64          gLastSend;     /* Ticks() of the last census */
static W64U_DEVREC      gDevices[W64U_MAX_DEVICES];
static W64UMD_CENSUS    gInfo;          /* the descriptive fields; counters are filled in at each snapshot */
static W64UMD_CENSUS    gOut;
static ULONG            gFirstInterface;

static void Nothing(void) {}

void w64u_lock(void)
{
    gP.Lock();
}

void w64u_unlock(void)
{
    gP.Unlock();
}

void w64u_init(const W64U_PLATFORM *Platform)
{
    gP = *Platform;
    if (gP.Lock == NULL || gP.Unlock == NULL) {
        gP.Lock = gP.Unlock = Nothing;
    }
    gInfo.Code = W64UMD_ESC_CODE;
    gInfo.Version = W64UMD_ESC_VERSION;
    gInfo.Size = sizeof(W64UMD_CENSUS);
    gInfo.Build = W64UMD_BUILD;
}

void w64u_flag(ULONG Flags)
{
    __atomic_fetch_or(&gInfo.Flags, Flags, __ATOMIC_RELAXED);
}

void w64u_count(ULONG Slot)
{
    ULONG n;

    if (Slot >= NSLOTS) {
        return;
    }
    __atomic_fetch_add(&gCount[Slot], 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&gTotal, 1, __ATOMIC_RELAXED);
    n = __atomic_fetch_add(&gSeqN, 1, __ATOMIC_RELAXED);
    if (n < W64UMD_MAX_SEQ) {
        gSeq[n] = (USHORT)Slot;
    }
}

ULONG64 w64u_calls(ULONG Slot)
{
    return Slot < NSLOTS ? __atomic_load_n(&gCount[Slot], __ATOMIC_RELAXED) : 0;
}

/* -------------------------------------------------------------------------------------------------------------- */
/* wrapping                                                                                                        */

static int Wrap(W64U_VARIANT *V, ULONG NV, ULONG Max, ULONG Base, ULONG Interface, void **Table, ULONG Slots,
                ULONG DestroySlot)
{
    ULONG v, s, Null = 0;
    int Found = -1;

    if (Table == NULL || Slots == 0 || Slots > Max) {
        w64u_flag(W64UMD_F_UNWRAPPED);
        return -1;
    }
    /* a table that already holds our thunks (filled again only in part): wrapping it again would make a thunk its
       own target. Leave it as it is */
    for (s = 0; s < Slots; s++) {
        if ((char *)Table[s] >= w64u_thunks && (char *)Table[s] < w64u_thunks_end) {
            return -2;
        }
    }
    gP.Lock();
    /* the same rasterizer functions as a variant we already have: its thunks */
    for (v = 0; v < NV && Found < 0; v++) {
        if (!V[v].Used || V[v].Interface != Interface || V[v].Slots != Slots) {
            continue;
        }
        for (s = 0; s < Slots && V[v].Orig[s] == Table[s]; s++) {
        }
        if (s == Slots) {
            Found = (int)v;
        }
    }
    for (v = 0; v < NV && Found < 0; v++) {
        if (!V[v].Used) {
            V[v].Interface = Interface;
            V[v].Slots = Slots;
            V[v].DestroySlot = DestroySlot;
            for (s = 0; s < Slots; s++) {
                V[v].Orig[s] = Table[s];
            }
            __atomic_store_n(&V[v].Used, 1, __ATOMIC_RELEASE);
            Found = (int)v;
        }
    }
    if (Found < 0) {
        gP.Unlock();
        w64u_flag(W64UMD_F_UNWRAPPED);
        return -1;
    }
    for (s = 0; s < Slots; s++) {
        if (Table[s] == NULL) {
            Null++;
        } else {
            Table[s] = w64u_thunks + (Base + (ULONG)Found * Max + s) * W64U_THUNK_BYTES;
        }
    }
    if (Base == 0) {
        gInfo.DevTableSlots = Slots;
        gInfo.NullDevSlots = Null;
    } else {
        gInfo.DxgiTableSlots = Slots;
        gInfo.NullDxgiSlots = Null;
    }
    gP.Unlock();
    return Found;
}

int w64u_wrap_device(ULONG Interface, void **Table, ULONG Slots, ULONG DestroySlot)
{
    if (gFirstInterface == 0) {
        gFirstInterface = Interface;
    } else if (gFirstInterface != Interface) {
        w64u_flag(W64UMD_F_MIXED);
    }
    return Wrap(gDev, W64U_DEV_VARIANTS, W64U_DEV_SLOTS, 0, Interface, Table, Slots, DestroySlot);
}

int w64u_wrap_dxgi(void **Table, ULONG Slots)
{
    return Wrap(gDxgi, W64U_DXGI_VARIANTS, W64U_DXGI_SLOTS, W64U_DEV_THUNKS, 0, Table, Slots, ~0u);
}

/* -------------------------------------------------------------------------------------------------------------- */
/* devices and the census                                                                                          */

int w64u_device_add(void *hDrv, void *Ctx0, void *Ctx1, void *Ctx2)
{
    ULONG i;
    int Ok = 0;

    gP.Lock();
    for (i = 0; i < W64U_MAX_DEVICES && !Ok; i++) {
        if (gDevices[i].hDrv == NULL || gDevices[i].hDrv == hDrv) {
            gDevices[i].hDrv = hDrv;
            gDevices[i].Ctx[0] = Ctx0;
            gDevices[i].Ctx[1] = Ctx1;
            gDevices[i].Ctx[2] = Ctx2;
            Ok = 1;
        }
    }
    gInfo.Devices++;
    gP.Unlock();
    return Ok;
}

static W64U_DEVREC *FindDevice(void *hDrv)
{
    ULONG i;

    for (i = 0; hDrv != NULL && i < W64U_MAX_DEVICES; i++) {
        if (gDevices[i].hDrv == hDrv) {
            return &gDevices[i];
        }
    }
    return NULL;
}

/* under the lock (or single-threaded, in the host test) */
void w64u_snapshot(W64UMD_CENSUS *C, ULONG Flags)
{
    ULONG s, n = 0, Seq;

    *C = gInfo;
    C->Flags |= Flags;
    C->TotalCalls = __atomic_load_n(&gTotal, __ATOMIC_RELAXED);
    Seq = __atomic_load_n(&gSeqN, __ATOMIC_RELAXED);
    C->NumSeq = Seq < W64UMD_MAX_SEQ ? Seq : W64UMD_MAX_SEQ;
    for (s = 0; s < C->NumSeq; s++) {
        C->Seq[s] = gSeq[s];
    }
    for (s = 0; s < NSLOTS; s++) {
        ULONG64 c = __atomic_load_n(&gCount[s], __ATOMIC_RELAXED);
        if (c == 0) {
            continue;
        }
        if (n == W64UMD_MAX_ENTRIES) {
            C->Flags |= W64UMD_F_TRUNCATED;
            break;
        }
        C->Entries[n++] = W64UMD_ENTRY(s, c);
    }
    C->NumEntries = n;
}

void w64u_send(void *hDrv, ULONG Flags)
{
    W64U_DEVREC *D, Copy;

    gP.Lock();
    D = FindDevice(hDrv);
    if (D != NULL) {
        Copy = *D;
        if (Flags & W64UMD_F_FINAL) {
            D->hDrv = NULL;
            gInfo.DevicesDestroyed++;
        }
        gInfo.Sends++;
        if (gP.Ticks != NULL) {
            __atomic_store_n(&gLastSend, gP.Ticks(), __ATOMIC_RELAXED);
        }
        w64u_snapshot(&gOut, Flags);
        if (gP.Send != NULL) {
            gP.Send(&Copy, &gOut);
        }
        if (gP.SendReport != NULL) {
            gP.SendReport(&Copy);
        }
    }
    gP.Unlock();
}

/* -------------------------------------------------------------------------------------------------------------- */
/* what the adapter wrappers record                                                                                */

void w64u_note_open(ULONG Interface, ULONG Version)
{
    gP.Lock();
    if (gInfo.OpenInterface == 0) {
        gInfo.OpenInterface = Interface;
        gInfo.OpenVersion = Version;
    }
    gP.Unlock();
}

void w64u_note_versions(const ULONG64 *Versions, ULONG Count)
{
    ULONG i;

    gP.Lock();
    if (gInfo.NumVersions == 0) {
        gInfo.NumVersions = Count;
        for (i = 0; i < Count && i < W64UMD_MAX_VERSIONS; i++) {
            gInfo.Versions[i] = Versions[i];
        }
    }
    gP.Unlock();
}

void w64u_note_cap(ULONG Type, ULONG DataSize, int Ok, ULONG Value)
{
    ULONG i;

    gP.Lock();
    for (i = 0; i < gInfo.NumCaps && gInfo.Caps[i].Type != (UCHAR)Type; i++) {
    }
    if (i == gInfo.NumCaps && i < W64UMD_MAX_CAPS) {
        gInfo.Caps[i].Type = (UCHAR)Type;
        gInfo.Caps[i].Ok = Ok ? 1 : 0;
        gInfo.Caps[i].DataSize = (USHORT)DataSize;
        gInfo.Caps[i].Value = Value;
        gInfo.NumCaps++;
    }
    gP.Unlock();
}

void w64u_note_create(ULONG Interface, ULONG Version, ULONG Flags, LONG Hr)
{
    gP.Lock();
    gInfo.DevInterface = Interface;
    gInfo.DevVersion = Version;
    gInfo.DevFlags = Flags;
    gInfo.DevHr = Hr;
    gP.Unlock();
}

/* -------------------------------------------------------------------------------------------------------------- */
/* the thunks' C half                                                                                              */

void *w64u_enter(ULONG Index, const ULONG64 *Args)
{
    const W64U_VARIANT *V;
    ULONG s, Slot;
    void *Device;
    ULONG64 Now, Last;

    if (Index < W64U_DEV_THUNKS) {
        V = &gDev[Index / W64U_DEV_SLOTS];
        s = Index % W64U_DEV_SLOTS;
        Slot = W64UMD_SLOT_DEVICE + s;
        Device = (void *)(uintptr_t)Args[0];                /* every device DDI: hDevice first */
    } else {
        V = &gDxgi[(Index - W64U_DEV_THUNKS) / W64U_DXGI_SLOTS];
        s = (Index - W64U_DEV_THUNKS) % W64U_DXGI_SLOTS;
        Slot = W64UMD_SLOT_DXGI + s;
        /* pfnPresent (0) and pfnPresent1 (16): their argument structure starts with hDevice; the others need not */
        Device = (s == 0 || s == 16) ? *(void *const *)(uintptr_t)Args[0] : NULL;
    }
    w64u_count(Slot);
    if (gP.Observe != NULL) {
        gP.Observe((Index < W64U_DEV_THUNKS ? W64U_OBS_DEVICE : W64U_OBS_DXGI) + s, Args);
    }
    if (Index < W64U_DEV_THUNKS && s == V->DestroySlot) {
        w64u_send(Device, W64UMD_F_FINAL);
    } else if (Device != NULL && gP.Ticks != NULL) {
        /* at most one census per period, from whichever thread claims it */
        Now = gP.Ticks();
        Last = __atomic_load_n(&gLastSend, __ATOMIC_RELAXED);
        if ((Now - Last >= W64U_SEND_MS ||
             (gP.SendReport != NULL && Now - Last >= W64U_SEND_MS / 4 && w64u_report_dirty())) &&
            __atomic_compare_exchange_n(&gLastSend, &Last, Now, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            w64u_send(Device, 0);
        }
    }
    /* a device call whose observer wants to see its result too (only slots with register arguments ask) */
    if (Index < W64U_DEV_THUNKS && gP.After != NULL && gP.WantsAfter != NULL &&
        gP.WantsAfter(W64U_OBS_DEVICE + s)) {
        return (void *)((uintptr_t)V->Orig[s] | 1);
    }
    return V->Orig[s];
}

/* after a call w64u_enter asked to see the end of (thunks.S) */
void w64u_after(ULONG Index, const ULONG64 *Args, ULONG64 Ret)
{
    if (Index < W64U_DEV_THUNKS && gP.After != NULL) {
        gP.After(W64U_OBS_DEVICE + Index % W64U_DEV_SLOTS, Args, Ret);
    }
}

int w64u_device_rec(void *hDrv, W64U_DEVREC *Out)
{
    W64U_DEVREC *D = FindDevice(hDrv);

    if (D == NULL) {
        return 0;
    }
    *Out = *D;
    return 1;
}

/*
 * w64umd.h: Woa64GpuUmd's census core (census.c, thunks.S), kept free of Windows APIs so that the host test runs it
 * as it is (aarch64 Linux under qemu). umd.c is the Windows half: the exports and the rasterizer it forwards to.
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
#include "w64umd_thunks.h"

#define W64UMD_BUILD        1u      /* W64UMD_CENSUS.Build: bump when what the census means changes */
#define W64U_SEND_MS        4000u   /* the first device call this long after the last census sends one */
#define W64U_MAX_DEVICES    64u
#define W64U_DXGI_WRAP      18u     /* DXGI1_3_DDI_BASE_FUNCTIONS: what the rasterizer fills, whatever the version */

/* the platform: time, a lock, and the escape */
typedef struct W64U_DEVREC {
    void   *hDrv;                   /* the driver's device handle (D3D10DDI_HDEVICE.pDrvPrivate), NULL: free */
    void   *Ctx[3];                 /* the platform's: runtime adapter, runtime device, kernel callbacks */
} W64U_DEVREC;

typedef struct W64U_PLATFORM {
    ULONG64 (*Ticks)(void);         /* milliseconds */
    void    (*Lock)(void);
    void    (*Unlock)(void);
    void    (*Send)(const W64U_DEVREC *Dev, W64UMD_CENSUS *Census);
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

/* for the host test */
ULONG64 w64u_calls(ULONG Slot);
void   w64u_snapshot(W64UMD_CENSUS *C, ULONG Flags);

#endif

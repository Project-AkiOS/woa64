/*
 * umd.c: Woa64GpuUmd.dll, the Direct3D 10/11 user-mode driver of akita's display adapter (Woa64Display in full WDDM
 * mode), first stage: a pass-through to the system's software rasterizer (d3d10warp.dll) that counts the DDI calls.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * The runtime (d3d11.dll, through dxgi's LoadUMD) loads us for KMTUMDVERSION_DX11 and calls OpenAdapter10_2. We load
 * the rasterizer from System32, let it open the adapter with the runtime's own arguments (its callbacks, so it keeps
 * speaking its private protocol to the miniport), and put our wrappers in front of its five adapter functions.
 * CreateDevice goes to the rasterizer the same way; then census.c wraps the device and DXGI tables it filled.
 * Handles stay the rasterizer's: the runtime's device memory (CalcPrivateDeviceSize) is its device.
 *
 * The census reaches the miniport by the escape the rasterizer itself uses (pfnEscapeCb with the runtime's adapter
 * and device handles), private data W64UMD_CENSUS (w64umd_esc.h).
 *
 * Exports: OpenAdapter10_2 only, as the rasterizer (it has no OpenAdapter10; D3D9's OpenAdapter is not ours: the
 * INF keeps the rasterizer in the D3D9 and D3D10 entries of UserModeDriverName).
 */
#include <windows.h>
#include <d3d10umddi.h>

#include "w64umd.h"

/* table sizes the rasterizer fills (it copies these many bytes, see the census notes); 0: not wrapped */
#define IFACE_WDDM1_3       0x000B0010u
#define IFACE_WDDM2_0       0x000B0020u
#define IFACE_WDDM2_1       0x000B0022u
#define IFACE_WDDM2_2       0x000B0023u
#define IFACE_LEVEL9        0x00090003u     /* the rasterizer's level-9 table: the 2.2 table plus 10 entries */
#define LEVEL9_TABLE_BYTES  0x5C0u
#define DESTROY_SLOT        (offsetof(D3DWDDM2_2DDI_DEVICEFUNCS, pfnDestroyDevice) / sizeof(void *))

_Static_assert(sizeof(D3DWDDM1_3DDI_DEVICEFUNCS) == 0x520, "WDDM 1.3 device table");
_Static_assert(sizeof(D3DWDDM2_0DDI_DEVICEFUNCS) == 0x540, "WDDM 2.0 device table");
_Static_assert(sizeof(D3DWDDM2_1DDI_DEVICEFUNCS) == 0x550, "WDDM 2.1 device table");
_Static_assert(sizeof(D3DWDDM2_2DDI_DEVICEFUNCS) == 0x570, "WDDM 2.2 device table");
_Static_assert(offsetof(D3DWDDM1_3DDI_DEVICEFUNCS, pfnDestroyDevice) == 0x318, "DestroyDevice (1.3)");
_Static_assert(offsetof(D3DWDDM2_0DDI_DEVICEFUNCS, pfnDestroyDevice) == 0x318, "DestroyDevice (2.0)");
_Static_assert(offsetof(D3DWDDM2_1DDI_DEVICEFUNCS, pfnDestroyDevice) == 0x318, "DestroyDevice (2.1)");
_Static_assert(offsetof(D3DWDDM2_2DDI_DEVICEFUNCS, pfnDestroyDevice) == 0x318, "DestroyDevice (2.2)");
_Static_assert(sizeof(DXGI1_3_DDI_BASE_FUNCTIONS) == W64U_DXGI_WRAP * sizeof(void *), "DXGI 1.3 table");
_Static_assert(LEVEL9_TABLE_BYTES / sizeof(void *) <= W64U_DEV_SLOTS, "thunk slots");
/* the offsets the rasterizer itself uses (its OpenAdapterInternal, UMAdapter::GetCaps, UMDevice::Create) */
_Static_assert(offsetof(D3D10DDIARG_OPENADAPTER, Interface) == 0x10, "OPENADAPTER");
_Static_assert(offsetof(D3D10DDIARG_OPENADAPTER, pAdapterCallbacks) == 0x18, "OPENADAPTER");
_Static_assert(offsetof(D3D10DDIARG_OPENADAPTER, pAdapterFuncs_2) == 0x20, "OPENADAPTER");
_Static_assert(offsetof(D3D10DDIARG_CREATEDEVICE, pKTCallbacks) == 0x10, "CREATEDEVICE");
_Static_assert(offsetof(D3D10DDIARG_CREATEDEVICE, pDeviceFuncs) == 0x18, "CREATEDEVICE");
_Static_assert(offsetof(D3D10DDIARG_CREATEDEVICE, hDrvDevice) == 0x20, "CREATEDEVICE");
_Static_assert(offsetof(D3D10DDIARG_CREATEDEVICE, DXGIBaseDDI) == 0x28, "CREATEDEVICE");
_Static_assert(offsetof(D3D10DDIARG_CREATEDEVICE, Flags) == 0x48, "CREATEDEVICE");
_Static_assert(offsetof(D3D10_2DDIARG_GETCAPS, pData) == 0x10, "GETCAPS");
_Static_assert(offsetof(D3D10_2DDIARG_GETCAPS, DataSize) == 0x18, "GETCAPS");
_Static_assert(offsetof(D3DDDI_DEVICECALLBACKS, pfnEscapeCb) == 0x48, "escape callback");
_Static_assert(sizeof(W64UMD_CENSUS) == 0x480, "census layout");
_Static_assert(DESTROY_SLOT == 99, "DestroyDevice slot");

static SRWLOCK                  gLock = SRWLOCK_INIT;
static SRWLOCK                  gLoadLock = SRWLOCK_INIT;
static HMODULE                  gWarp;
static PFND3D10DDI_OPENADAPTER  gWarpOpen;
static D3D10_2DDI_ADAPTERFUNCS  gWarpFuncs;     /* the rasterizer's (the same for every adapter it opens) */

/* runtime adapter handle of each adapter the rasterizer opened for us (escapes name it) */
#define MAX_ADAPTERS 16
static struct { void *hDrv; HANDLE hRT; } gAdapters[MAX_ADAPTERS];

static ULONG64 Ticks(void) { return GetTickCount64(); }
static void Lock(void) { AcquireSRWLockExclusive(&gLock); }
static void Unlock(void) { ReleaseSRWLockExclusive(&gLock); }

static void Send(const W64U_DEVREC *Dev, W64UMD_CENSUS *Census)
{
    const D3DDDI_DEVICECALLBACKS *Cb = (const D3DDDI_DEVICECALLBACKS *)Dev->Ctx[2];
    D3DDDICB_ESCAPE Esc;

    if (Cb == NULL || Cb->pfnEscapeCb == NULL) {
        return;
    }
    ZeroMemory(&Esc, sizeof(Esc));
    Esc.hDevice = (HANDLE)Dev->Ctx[1];
    Esc.pPrivateDriverData = Census;
    Esc.PrivateDriverDataSize = sizeof(*Census);
    (void)Cb->pfnEscapeCb((HANDLE)Dev->Ctx[0], &Esc);      /* a miniport without the census refuses it: fine */
}

static const W64U_PLATFORM gPlatform = { Ticks, Lock, Unlock, Send };

static ULONG DeviceTableSlots(ULONG Interface, ULONG Version)
{
    switch (Interface) {
    case IFACE_WDDM1_3: return sizeof(D3DWDDM1_3DDI_DEVICEFUNCS) / sizeof(void *);
    case IFACE_WDDM2_0: return ((Version >> 16) < 9 ? 0x538u : (ULONG)sizeof(D3DWDDM2_0DDI_DEVICEFUNCS)) / sizeof(void *);
    case IFACE_WDDM2_1: return sizeof(D3DWDDM2_1DDI_DEVICEFUNCS) / sizeof(void *);
    case IFACE_WDDM2_2: return sizeof(D3DWDDM2_2DDI_DEVICEFUNCS) / sizeof(void *);
    case IFACE_LEVEL9:  return LEVEL9_TABLE_BYTES / sizeof(void *);
    default:            return 0;
    }
}

static HANDLE RuntimeAdapter(void *hDrv)
{
    HANDLE h = NULL;
    ULONG i;

    AcquireSRWLockShared(&gLoadLock);
    for (i = 0; i < MAX_ADAPTERS; i++) {
        if (gAdapters[i].hDrv == hDrv) {
            h = gAdapters[i].hRT;
            break;
        }
    }
    ReleaseSRWLockShared(&gLoadLock);
    return h;
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* adapter functions                                                                                                */

static SIZE_T APIENTRY CalcPrivateDeviceSize(D3D10DDI_HADAPTER hAdapter, const D3D10DDIARG_CALCPRIVATEDEVICESIZE *a)
{
    w64u_count(W64UMD_SLOT_ADAPTER + 0);
    return gWarpFuncs.pfnCalcPrivateDeviceSize(hAdapter, a);
}

static HRESULT APIENTRY CreateDevice(D3D10DDI_HADAPTER hAdapter, D3D10DDIARG_CREATEDEVICE *a)
{
    HRESULT hr;
    ULONG Slots;

    w64u_count(W64UMD_SLOT_ADAPTER + 1);
    hr = gWarpFuncs.pfnCreateDevice(hAdapter, a);
    w64u_note_create(a->Interface, a->Version, a->Flags, hr);
    if (FAILED(hr)) {
        return hr;
    }
    Slots = DeviceTableSlots(a->Interface, a->Version);
    if (Slots == 0) {
        w64u_flag(W64UMD_F_UNWRAPPED);
    } else if (a->pDeviceFuncs != NULL) {
        (void)w64u_wrap_device(a->Interface, (void **)a->pDeviceFuncs, Slots, (ULONG)DESTROY_SLOT);
    }
    if (a->DXGIBaseDDI.pDXGIDDIBaseFunctions2 != NULL) {
        (void)w64u_wrap_dxgi((void **)a->DXGIBaseDDI.pDXGIDDIBaseFunctions2, W64U_DXGI_WRAP);
    }
    if (w64u_device_add(a->hDrvDevice.pDrvPrivate, RuntimeAdapter(hAdapter.pDrvPrivate), a->hRTDevice.handle,
                        (void *)a->pKTCallbacks)) {
        w64u_send(a->hDrvDevice.pDrvPrivate, 0);
    }
    return hr;
}

static HRESULT APIENTRY CloseAdapter(D3D10DDI_HADAPTER hAdapter)
{
    ULONG i;

    w64u_count(W64UMD_SLOT_ADAPTER + 2);
    AcquireSRWLockExclusive(&gLoadLock);
    for (i = 0; i < MAX_ADAPTERS; i++) {
        if (gAdapters[i].hDrv == hAdapter.pDrvPrivate) {
            gAdapters[i].hDrv = NULL;
        }
    }
    ReleaseSRWLockExclusive(&gLoadLock);
    return gWarpFuncs.pfnCloseAdapter(hAdapter);
}

static HRESULT APIENTRY GetSupportedVersions(D3D10DDI_HADAPTER hAdapter, UINT32 *puEntries, UINT64 *pVersions)
{
    HRESULT hr;

    w64u_count(W64UMD_SLOT_ADAPTER + 3);
    hr = gWarpFuncs.pfnGetSupportedVersions(hAdapter, puEntries, pVersions);
    if (SUCCEEDED(hr) && pVersions != NULL && puEntries != NULL) {
        w64u_note_versions(pVersions, *puEntries);
    }
    return hr;
}

static HRESULT APIENTRY GetCaps(D3D10DDI_HADAPTER hAdapter, const D3D10_2DDIARG_GETCAPS *a)
{
    HRESULT hr;
    ULONG Value = 0;

    w64u_count(W64UMD_SLOT_ADAPTER + 4);
    hr = gWarpFuncs.pfnGetCaps(hAdapter, a);
    if (SUCCEEDED(hr) && a->pData != NULL && a->DataSize >= sizeof(ULONG)) {
        CopyMemory(&Value, a->pData, sizeof(Value));
    }
    w64u_note_cap((ULONG)a->Type, a->DataSize, SUCCEEDED(hr), Value);
    return hr;
}

/* ---------------------------------------------------------------------------------------------------------------- */

static BOOL LoadRasterizer(void)
{
    HMODULE Self;
    BOOL Ok;

    AcquireSRWLockExclusive(&gLoadLock);
    if (gWarpOpen == NULL) {
        /* our thunks stay in the runtime's tables for the life of the process: never unloaded */
        (void)GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                                 (LPCWSTR)(void *)&LoadRasterizer, &Self);
        w64u_init(&gPlatform);
        gWarp = LoadLibraryExW(L"d3d10warp.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (gWarp != NULL) {
            gWarpOpen = (PFND3D10DDI_OPENADAPTER)(void *)GetProcAddress(gWarp, "OpenAdapter10_2");
        }
    }
    Ok = gWarpOpen != NULL;
    ReleaseSRWLockExclusive(&gLoadLock);
    return Ok;
}

__declspec(dllexport) HRESULT APIENTRY OpenAdapter10_2(D3D10DDIARG_OPENADAPTER *a)
{
    D3D10_2DDI_ADAPTERFUNCS *F;
    HRESULT hr;
    ULONG i;

    if (a == NULL || !LoadRasterizer()) {
        return E_FAIL;              /* the runtime goes on with the next UserModeDriverName entry it may use */
    }
    w64u_count(W64UMD_SLOT_OPENADAPTER);
    w64u_note_open(a->Interface, a->Version);
    hr = gWarpOpen(a);
    F = a->pAdapterFuncs_2;
    if (FAILED(hr) || F == NULL) {
        return hr;
    }
    AcquireSRWLockExclusive(&gLoadLock);
    if (gWarpFuncs.pfnCreateDevice == NULL) {
        gWarpFuncs = *F;
    }
    for (i = 0; i < MAX_ADAPTERS; i++) {
        if (gAdapters[i].hDrv == NULL) {
            gAdapters[i].hDrv = a->hAdapter.pDrvPrivate;
            gAdapters[i].hRT = a->hRTAdapter.handle;
            break;
        }
    }
    ReleaseSRWLockExclusive(&gLoadLock);
    /* only functions the rasterizer gave are put in front of (a NULL stays NULL); one it gave differently from the
       first adapter is left alone */
    if (F->pfnCalcPrivateDeviceSize == gWarpFuncs.pfnCalcPrivateDeviceSize && F->pfnCalcPrivateDeviceSize != NULL) {
        F->pfnCalcPrivateDeviceSize = CalcPrivateDeviceSize;
    }
    if (F->pfnCreateDevice == gWarpFuncs.pfnCreateDevice && F->pfnCreateDevice != NULL) {
        F->pfnCreateDevice = CreateDevice;
    }
    if (F->pfnCloseAdapter == gWarpFuncs.pfnCloseAdapter && F->pfnCloseAdapter != NULL) {
        F->pfnCloseAdapter = CloseAdapter;
    }
    if (F->pfnGetSupportedVersions == gWarpFuncs.pfnGetSupportedVersions && F->pfnGetSupportedVersions != NULL) {
        F->pfnGetSupportedVersions = GetSupportedVersions;
    }
    if (F->pfnGetCaps == gWarpFuncs.pfnGetCaps && F->pfnGetCaps != NULL) {
        F->pfnGetCaps = GetCaps;
    }
    return hr;
}

BOOL WINAPI DllMain(HINSTANCE Instance, DWORD Reason, LPVOID Reserved)
{
    (void)Reserved;
    if (Reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(Instance);
    }
    return TRUE;
}

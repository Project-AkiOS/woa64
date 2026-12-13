/*
 * kshim/wdf.h: the few KMDF declarations Woa64Gpu.c uses. Device and file objects are KSHIM_OBJ (a context pointer);
 * a request is KSHIM_REQUEST, which the tests fill in and inspect after the driver completed it.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#pragma once
#include "ntifs.h"

typedef struct _KSHIM_OBJ { void *Context; struct _KSHIM_OBJ *Parent; } KSHIM_OBJ;
typedef struct _KSHIM_REQUEST {
    ULONG Code;
    void *InBuf, *OutBuf;           /* METHOD_BUFFERED: may be the same buffer */
    size_t InLength, OutLength;
    KPROCESSOR_MODE Mode;
    KSHIM_OBJ *File;
    BOOLEAN Completed, Enqueued;
    NTSTATUS Status;
    ULONG_PTR Information;
} KSHIM_REQUEST;

typedef KSHIM_OBJ *WDFDEVICE, *WDFFILEOBJECT, *WDFQUEUE, *WDFINTERRUPT, *WDFOBJECT, *WDFDRIVER, *WDFKEY, *WDFCMRESLIST;
typedef KSHIM_REQUEST *WDFREQUEST;
typedef void *PWDFDEVICE_INIT;
typedef int WDF_POWER_DEVICE_STATE;

#define WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(T, Name) \
    static inline T *Name(void *Object) { return (T *)((KSHIM_OBJ *)Object)->Context; }

typedef NTSTATUS EVT_WDF_DRIVER_DEVICE_ADD(WDFDRIVER, PWDFDEVICE_INIT);
typedef NTSTATUS EVT_WDF_DEVICE_PREPARE_HARDWARE(WDFDEVICE, WDFCMRESLIST, WDFCMRESLIST);
typedef NTSTATUS EVT_WDF_DEVICE_RELEASE_HARDWARE(WDFDEVICE, WDFCMRESLIST);
typedef NTSTATUS EVT_WDF_DEVICE_D0_ENTRY(WDFDEVICE, WDF_POWER_DEVICE_STATE);
typedef NTSTATUS EVT_WDF_DEVICE_D0_EXIT(WDFDEVICE, WDF_POWER_DEVICE_STATE);
typedef VOID EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL(WDFQUEUE, WDFREQUEST, size_t, size_t, ULONG);

NTSTATUS WdfRequestRetrieveInputBuffer(WDFREQUEST R, size_t Min, PVOID *Buf, size_t *Len);
NTSTATUS WdfRequestRetrieveOutputBuffer(WDFREQUEST R, size_t Min, PVOID *Buf, size_t *Len);
VOID WdfRequestCompleteWithInformation(WDFREQUEST R, NTSTATUS Status, ULONG_PTR Info);
VOID WdfRequestComplete(WDFREQUEST R, NTSTATUS Status);
KPROCESSOR_MODE WdfRequestGetRequestorMode(WDFREQUEST R);
WDFFILEOBJECT WdfRequestGetFileObject(WDFREQUEST R);
WDFDEVICE WdfIoQueueGetDevice(WDFQUEUE Q);
WDFDEVICE WdfFileObjectGetDevice(WDFFILEOBJECT F);
WDFDEVICE WdfInterruptGetDevice(WDFINTERRUPT I);
BOOLEAN WdfInterruptQueueDpcForIsr(WDFINTERRUPT I);
NTSTATUS WdfDeviceEnqueueRequest(WDFDEVICE D, WDFREQUEST R);

enum { WdfRequestTypeDeviceControl = 14 };
typedef struct _WDF_REQUEST_PARAMETERS {
    int Type;
    struct { struct { ULONG IoControlCode; } DeviceIoControl; } Parameters;
} WDF_REQUEST_PARAMETERS;
#define WDF_REQUEST_PARAMETERS_INIT(p) memset((p), 0, sizeof(*(p)))
VOID WdfRequestGetParameters(WDFREQUEST R, WDF_REQUEST_PARAMETERS *P);

/* device creation and registration: present so the file compiles; the host tests do not call them */
#define WDF_NO_EVENT_CALLBACK NULL
#define WDF_NO_OBJECT_ATTRIBUTES NULL
enum { WdfFalse = 0, WdfIoQueueDispatchParallel = 2 };
typedef struct { PVOID EvtDevicePrepareHardware, EvtDeviceReleaseHardware, EvtDeviceD0Entry, EvtDeviceD0Exit; }
    WDF_PNPPOWER_EVENT_CALLBACKS;
typedef struct { int Unused; } WDF_OBJECT_ATTRIBUTES;
typedef struct { PVOID EvtIoDeviceControl; int PowerManaged; } WDF_IO_QUEUE_CONFIG;
typedef struct { PVOID EvtInterruptEnable, EvtInterruptDisable; } WDF_INTERRUPT_CONFIG;
typedef struct { PVOID Cleanup; } WDF_FILEOBJECT_CONFIG;
typedef struct { PVOID DeviceAdd; } WDF_DRIVER_CONFIG;
#define WDF_PNPPOWER_EVENT_CALLBACKS_INIT(p) memset((p), 0, sizeof(*(p)))
#define WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(a, T) memset((a), 0, sizeof(*(a)))
#define WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(q, d) memset((q), 0, sizeof(*(q)))
#define WDF_INTERRUPT_CONFIG_INIT(c, i, d) memset((c), 0, sizeof(*(c)))
#define WDF_FILEOBJECT_CONFIG_INIT(c, a, b, cl) ((c)->Cleanup = (PVOID)(cl))
#define WDF_DRIVER_CONFIG_INIT(c, a) ((c)->DeviceAdd = (PVOID)(a))
VOID WdfDeviceInitSetPnpPowerEventCallbacks(PWDFDEVICE_INIT I, WDF_PNPPOWER_EVENT_CALLBACKS *P);
VOID WdfDeviceInitSetFileObjectConfig(PWDFDEVICE_INIT I, WDF_FILEOBJECT_CONFIG *C, WDF_OBJECT_ATTRIBUTES *A);
VOID WdfDeviceInitSetIoInCallerContextCallback(PWDFDEVICE_INIT I, PVOID Callback);
NTSTATUS WdfDeviceCreate(PWDFDEVICE_INIT *I, WDF_OBJECT_ATTRIBUTES *A, WDFDEVICE *D);
NTSTATUS WdfInterruptCreate(WDFDEVICE D, WDF_INTERRUPT_CONFIG *C, WDF_OBJECT_ATTRIBUTES *A, WDFINTERRUPT *I);
NTSTATUS WdfDeviceCreateSymbolicLink(WDFDEVICE D, const UNICODE_STRING *Link);
NTSTATUS WdfIoQueueCreate(WDFDEVICE D, WDF_IO_QUEUE_CONFIG *C, WDF_OBJECT_ATTRIBUTES *A, WDFQUEUE *Q);
NTSTATUS WdfDriverCreate(PDRIVER_OBJECT O, PUNICODE_STRING Path, WDF_OBJECT_ATTRIBUTES *A, WDF_DRIVER_CONFIG *C,
                         WDFDRIVER *D);
NTSTATUS WdfDriverOpenParametersRegistryKey(WDFDRIVER D, ULONG Access, WDF_OBJECT_ATTRIBUTES *A, WDFKEY *K);
NTSTATUS WdfRegistryQueryULong(WDFKEY K, const UNICODE_STRING *Name, ULONG *Value);
VOID WdfRegistryClose(WDFKEY K);

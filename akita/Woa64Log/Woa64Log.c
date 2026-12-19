/** @file
  Woa64Log: text from Windows into the bring-up EL2 monitor's log.

  A test image has no debugger, no network and often nobody watching the screen. What is written to \\.\Woa64Log
  (cmd: "type file > \\.\Woa64Log") goes to the monitor's log 16 bytes at a time, as trace lines with the tag
  "WLOG"; the log is read after the next restart. The driver also follows the file Woa64Log.txt in the system
  root: what is appended to it (cmd: "echo text >> %SystemRoot%\Woa64Log.txt") is sent within two seconds; the
  command prompt cannot redirect to the device itself.

  A second device, \\.\Woa64Serial, is the monitor's serial port to the computer the phone is plugged into (the
  firmware keeps its USB serial port up under Windows): what is written goes to the computer, a read returns what
  the computer sent and has not been read yet (nothing, at once, if there is none). Woa64Sh.exe runs commands over it.

  Only for test images: without the monitor the call is undefined, so the driver does nothing unless the
  service's Parameters\MonitorTrace value is 1.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <ntddk.h>

#define TAG4(a, b, c, d)  ((ULONG)(a) | ((ULONG)(b) << 8) | ((ULONG)(c) << 16) | ((ULONG)(d) << 24))
#define LOG_MAX_WRITE     0x10000

extern VOID Woa64LogHvcTrace (ULONG Tag, ULONG64 A, ULONG64 B);
extern VOID Woa64LogHvcSerial (ULONG64 *X);

DRIVER_INITIALIZE  DriverEntry;
DRIVER_UNLOAD      Woa64LogUnload;
DRIVER_DISPATCH    Woa64LogCreateClose;
DRIVER_DISPATCH    Woa64LogWrite;
DRIVER_DISPATCH    Woa64LogRead;

KSTART_ROUTINE     Woa64LogFollow;

static BOOLEAN         gTrace;
static KEVENT          gStop;
static PVOID           gThread;
static UNICODE_STRING  gLinkName = RTL_CONSTANT_STRING (L"\\DosDevices\\Woa64Log");
static UNICODE_STRING  gSerialLink = RTL_CONSTANT_STRING (L"\\DosDevices\\Woa64Serial");
static PDEVICE_OBJECT  gSerial;
static FAST_MUTEX      gSerialLock;

static NTSTATUS
Complete (
  PIRP       Irp,
  NTSTATUS   Status,
  ULONG_PTR  Information
  )
{
  Irp->IoStatus.Status      = Status;
  Irp->IoStatus.Information = Information;
  IoCompleteRequest (Irp, IO_NO_INCREMENT);
  return Status;
}

static VOID
Send (
  PUCHAR  Data,
  ULONG   Length
  )
{
  ULONG  At;

  for (At = 0; gTrace && (At < Length); At += 16) {
    ULONG64  Part[2] = { 0, 0 };

    RtlCopyMemory (Part, Data + At, min (16, Length - At));
    Woa64LogHvcTrace (TAG4 ('W', 'L', 'O', 'G'), Part[0], Part[1]);
  }
}

// to the computer: 48 bytes a call; when the monitor's buffer is full (the computer is not reading) a few short
// waits, then the rest is given up. Returns the bytes sent.
static ULONG
SerialSend (
  PUCHAR  Data,
  ULONG   Length
  )
{
  ULONG          At = 0, Idle = 0;
  LARGE_INTEGER  Wait;

  Wait.QuadPart = -10 * 10000LL;                // 10 ms
  ExAcquireFastMutex (&gSerialLock);
  while (gTrace && (At < Length) && (Idle < 200)) {
    ULONG64  X[8] = { 1, 0, 0, 0, 0, 0, 0, 0 };
    ULONG    Part = min (48, Length - At);

    X[1] = Part;
    RtlCopyMemory (&X[2], Data + At, Part);
    Woa64LogHvcSerial (X);
    if ((X[0] == 0) || (X[0] > Part)) {
      Idle++;
      ExReleaseFastMutex (&gSerialLock);
      KeDelayExecutionThread (KernelMode, FALSE, &Wait);
      ExAcquireFastMutex (&gSerialLock);
      continue;
    }

    Idle = 0;
    At  += (ULONG)X[0];
  }

  ExReleaseFastMutex (&gSerialLock);
  return At;
}

// from the computer: what is there now, up to Length
static ULONG
SerialReceive (
  PUCHAR  Data,
  ULONG   Length
  )
{
  ULONG  At = 0;

  ExAcquireFastMutex (&gSerialLock);
  while (gTrace && (Length - At >= 48)) {
    ULONG64  X[8] = { 2, 0, 0, 0, 0, 0, 0, 0 };

    Woa64LogHvcSerial (X);
    if ((X[0] == 0) || (X[0] > 48)) {
      break;
    }

    RtlCopyMemory (Data + At, &X[1], (ULONG)X[0]);
    At += (ULONG)X[0];
  }

  ExReleaseFastMutex (&gSerialLock);
  return At;
}

// every two seconds: what was appended to \SystemRoot\Woa64Log.txt since the last look
_Use_decl_annotations_
VOID
Woa64LogFollow (
  PVOID  Context
  )
{
  static UCHAR       Buffer[4096];
  UNICODE_STRING     Name = RTL_CONSTANT_STRING (L"\\SystemRoot\\Woa64Log.txt");
  LARGE_INTEGER      Offset, Wait;
  OBJECT_ATTRIBUTES  Attributes;

  UNREFERENCED_PARAMETER (Context);
  Offset.QuadPart = 0;
  Wait.QuadPart   = -2 * 10000000LL;
  InitializeObjectAttributes (&Attributes, &Name, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
  while (KeWaitForSingleObject (&gStop, Executive, KernelMode, FALSE, &Wait) == STATUS_TIMEOUT) {
    IO_STATUS_BLOCK  Io;
    HANDLE           File;

    if (!NT_SUCCESS (ZwCreateFile (&File, GENERIC_READ | SYNCHRONIZE, &Attributes, &Io, NULL, FILE_ATTRIBUTE_NORMAL,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_OPEN,
                                   FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0))) {
      continue;
    }

    while (NT_SUCCESS (ZwReadFile (File, NULL, NULL, NULL, &Io, Buffer, sizeof (Buffer), &Offset, NULL)) &&
           (Io.Information != 0)) {
      Send (Buffer, (ULONG)Io.Information);
      Offset.QuadPart += (LONGLONG)Io.Information;
    }

    ZwClose (File);
  }

  PsTerminateSystemThread (STATUS_SUCCESS);
}

_Use_decl_annotations_
NTSTATUS
Woa64LogCreateClose (
  PDEVICE_OBJECT  DeviceObject,
  PIRP            Irp
  )
{
  UNREFERENCED_PARAMETER (DeviceObject);
  return Complete (Irp, STATUS_SUCCESS, 0);
}

_Use_decl_annotations_
NTSTATUS
Woa64LogWrite (
  PDEVICE_OBJECT  DeviceObject,
  PIRP            Irp
  )
{
  PIO_STACK_LOCATION  Stack  = IoGetCurrentIrpStackLocation (Irp);
  ULONG               Length = Stack->Parameters.Write.Length;
  PUCHAR              Data   = (PUCHAR)Irp->AssociatedIrp.SystemBuffer;

  if ((Data == NULL) || (Length > LOG_MAX_WRITE)) {
    return Complete (Irp, (Length == 0) ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER, 0);
  }

  if (DeviceObject == gSerial) {
    return Complete (Irp, STATUS_SUCCESS, SerialSend (Data, Length));
  }

  Send (Data, Length);
  return Complete (Irp, STATUS_SUCCESS, Length);
}

_Use_decl_annotations_
NTSTATUS
Woa64LogRead (
  PDEVICE_OBJECT  DeviceObject,
  PIRP            Irp
  )
{
  PIO_STACK_LOCATION  Stack  = IoGetCurrentIrpStackLocation (Irp);
  ULONG               Length = Stack->Parameters.Read.Length;
  PUCHAR              Data   = (PUCHAR)Irp->AssociatedIrp.SystemBuffer;

  if (DeviceObject != gSerial) {
    return Complete (Irp, STATUS_INVALID_DEVICE_REQUEST, 0);
  }

  if ((Data == NULL) || (Length < 48)) {
    return Complete (Irp, STATUS_BUFFER_TOO_SMALL, 0);
  }

  return Complete (Irp, STATUS_SUCCESS, SerialReceive (Data, Length));
}

_Use_decl_annotations_
VOID
Woa64LogUnload (
  PDRIVER_OBJECT  DriverObject
  )
{
  if (gThread != NULL) {
    KeSetEvent (&gStop, IO_NO_INCREMENT, FALSE);
    KeWaitForSingleObject (gThread, Executive, KernelMode, FALSE, NULL);
    ObDereferenceObject (gThread);
  }

  IoDeleteSymbolicLink (&gLinkName);
  IoDeleteSymbolicLink (&gSerialLink);
  while (DriverObject->DeviceObject != NULL) {
    IoDeleteDevice (DriverObject->DeviceObject);
  }
}

static BOOLEAN
ReadMonitorTrace (
  PUNICODE_STRING  RegistryPath
  )
{
  RTL_QUERY_REGISTRY_TABLE  Table[2];
  ULONG                     Value = 0, Zero = 0;
  WCHAR                     Path[160];
  UNICODE_STRING            Full;

  Full.Buffer        = Path;
  Full.Length        = 0;
  Full.MaximumLength = sizeof (Path) - sizeof (WCHAR);
  if (!NT_SUCCESS (RtlAppendUnicodeStringToString (&Full, RegistryPath)) ||
      !NT_SUCCESS (RtlAppendUnicodeToString (&Full, L"\\Parameters"))) {
    return FALSE;
  }

  Path[Full.Length / sizeof (WCHAR)] = L'\0';
  RtlZeroMemory (Table, sizeof (Table));
  Table[0].Flags         = RTL_QUERY_REGISTRY_DIRECT | RTL_QUERY_REGISTRY_TYPECHECK;
  Table[0].Name          = L"MonitorTrace";
  Table[0].EntryContext  = &Value;
  Table[0].DefaultType   = (REG_DWORD << RTL_QUERY_REGISTRY_TYPECHECK_SHIFT) | REG_DWORD;
  Table[0].DefaultData   = &Zero;
  Table[0].DefaultLength = sizeof (Zero);
  if (!NT_SUCCESS (RtlQueryRegistryValues (RTL_REGISTRY_ABSOLUTE, Path, Table, NULL, NULL))) {
    return FALSE;
  }

  return Value == 1;
}

_Use_decl_annotations_
NTSTATUS
DriverEntry (
  PDRIVER_OBJECT   DriverObject,
  PUNICODE_STRING  RegistryPath
  )
{
  UNICODE_STRING  DeviceName = RTL_CONSTANT_STRING (L"\\Device\\Woa64Log");
  UNICODE_STRING  SerialName = RTL_CONSTANT_STRING (L"\\Device\\Woa64Serial");
  PDEVICE_OBJECT  Device;
  NTSTATUS        Status;

  gTrace = ReadMonitorTrace (RegistryPath);
  Status = IoCreateDevice (DriverObject, 0, &DeviceName, FILE_DEVICE_UNKNOWN, FILE_DEVICE_SECURE_OPEN, FALSE, &Device);
  if (!NT_SUCCESS (Status)) {
    return Status;
  }

  Device->Flags |= DO_BUFFERED_IO;
  Status = IoCreateSymbolicLink (&gLinkName, &DeviceName);
  if (!NT_SUCCESS (Status)) {
    IoDeleteDevice (Device);
    return Status;
  }

  ExInitializeFastMutex (&gSerialLock);
  if (NT_SUCCESS (IoCreateDevice (DriverObject, 0, &SerialName, FILE_DEVICE_UNKNOWN, FILE_DEVICE_SECURE_OPEN, FALSE, &gSerial))) {
    gSerial->Flags |= DO_BUFFERED_IO;
    IoCreateSymbolicLink (&gSerialLink, &SerialName);
    gSerial->Flags &= ~DO_DEVICE_INITIALIZING;
  }

  DriverObject->MajorFunction[IRP_MJ_READ]   = Woa64LogRead;
  DriverObject->MajorFunction[IRP_MJ_CREATE] = Woa64LogCreateClose;
  DriverObject->MajorFunction[IRP_MJ_CLOSE]   = Woa64LogCreateClose;
  DriverObject->MajorFunction[IRP_MJ_CLEANUP] = Woa64LogCreateClose;
  DriverObject->MajorFunction[IRP_MJ_WRITE]  = Woa64LogWrite;
  DriverObject->DriverUnload                 = Woa64LogUnload;
  Device->Flags &= ~DO_DEVICE_INITIALIZING;
  KeInitializeEvent (&gStop, NotificationEvent, FALSE);
  if (gTrace) {
    HANDLE  Thread;

    Woa64LogHvcTrace (TAG4 ('W', 'L', 'G', '0'), 0, 0);
    if (NT_SUCCESS (PsCreateSystemThread (&Thread, THREAD_ALL_ACCESS, NULL, NULL, NULL, Woa64LogFollow, NULL))) {
      ObReferenceObjectByHandle (Thread, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, &gThread, NULL);
      ZwClose (Thread);
    }
  }

  return STATUS_SUCCESS;
}

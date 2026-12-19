/** @file
  Woa64Sh: commands from the computer the phone is plugged into, on a test image.

  A service (LocalSystem). It reads lines from \\.\Woa64Serial (Woa64Log.sys: the firmware's USB serial port, kept up
  under Windows), runs each as "cmd.exe /d /c <line>" with the output going back down the port, and ends each
  command with the byte 0x02, the exit code in decimal and a line feed. When it starts it sends 0x02 "ready".
  One command at a time; a command that wants input gets none (its input is the null device).

  No C runtime: Win32 calls only, static buffers.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <windows.h>

#define NAME  L"Woa64Sh"

static HANDLE                 gPort = INVALID_HANDLE_VALUE;
static SERVICE_STATUS_HANDLE  gHandle;
static SERVICE_STATUS         gStatus;
static char                   gLine[4096], gCommand[4200], gChunk[1024], gIn[256];
static STARTUPINFOA           gStart;
static PROCESS_INFORMATION    gProcess;
static SECURITY_ATTRIBUTES    gInherit;

static void
Out (
  const char  *Data,
  DWORD       Length
  )
{
  DWORD  Done, Idle = 0;

  while ((Length != 0) && (Idle < 100)) {
    if (!WriteFile (gPort, Data, Length, &Done, NULL)) {
      return;
    }

    if (Done == 0) {
      Idle++;
      Sleep (20);
    } else {
      Idle = 0;
    }

    Data   += Done;
    Length -= Done;
  }
}

static void
Number (
  DWORD  Value
  )
{
  char   Text[16];
  DWORD  At = sizeof (Text);

  Text[--At] = '\n';
  do {
    Text[--At] = (char)('0' + Value % 10);
    Value     /= 10;
  } while (Value != 0);

  Text[--At] = 0x02;
  Out (Text + At, sizeof (Text) - At);
}

static void
Run (
  void
  )
{
  HANDLE  Read, Write, Null;
  DWORD   Got, Code = 0xFFFFFFFF;

  gInherit.nLength        = sizeof (gInherit);
  gInherit.bInheritHandle = TRUE;
  if (!CreatePipe (&Read, &Write, &gInherit, 0)) {
    Number (GetLastError ());
    return;
  }

  SetHandleInformation (Read, HANDLE_FLAG_INHERIT, 0);
  Null = CreateFileA ("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &gInherit, OPEN_EXISTING, 0, NULL);
  lstrcpyA (gCommand, "cmd.exe /d /c ");
  lstrcatA (gCommand, gLine);
  gStart.cb         = sizeof (gStart);
  gStart.dwFlags    = STARTF_USESTDHANDLES;
  gStart.hStdInput  = Null;
  gStart.hStdOutput = Write;
  gStart.hStdError  = Write;
  if (CreateProcessA (NULL, gCommand, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &gStart, &gProcess)) {
    CloseHandle (Write);
    while (ReadFile (Read, gChunk, sizeof (gChunk), &Got, NULL) && (Got != 0)) {
      Out (gChunk, Got);
    }

    WaitForSingleObject (gProcess.hProcess, INFINITE);
    GetExitCodeProcess (gProcess.hProcess, &Code);
    CloseHandle (gProcess.hProcess);
    CloseHandle (gProcess.hThread);
  } else {
    Code = GetLastError ();
    CloseHandle (Write);
  }

  CloseHandle (Read);
  if (Null != INVALID_HANDLE_VALUE) {
    CloseHandle (Null);
  }

  Number (Code);
}

static DWORD WINAPI
Work (
  LPVOID  Context
  )
{
  DWORD  Length = 0, Got, Index;

  (void)Context;
  while (gStatus.dwCurrentState == SERVICE_RUNNING) {
    if (gPort == INVALID_HANDLE_VALUE) {
      gPort = CreateFileW (L"\\\\.\\Woa64Serial", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
      if (gPort == INVALID_HANDLE_VALUE) {
        Sleep (2000);
        continue;
      }

      Out ("\x02ready\n", 7);
    }

    if (!ReadFile (gPort, gIn, sizeof (gIn), &Got, NULL)) {
      CloseHandle (gPort);
      gPort = INVALID_HANDLE_VALUE;
      continue;
    }

    if (Got == 0) {
      Sleep (50);
      continue;
    }

    for (Index = 0; Index < Got; Index++) {
      if ((gIn[Index] == '\n') || (gIn[Index] == '\r')) {
        if (Length != 0) {
          gLine[Length] = 0;
          Length        = 0;
          Run ();
        }
      } else if (Length < sizeof (gLine) - 1) {
        gLine[Length++] = gIn[Index];
      }
    }
  }

  return 0;
}

static void
Report (
  DWORD  State
  )
{
  gStatus.dwServiceType      = SERVICE_WIN32_OWN_PROCESS;
  gStatus.dwCurrentState     = State;
  gStatus.dwControlsAccepted = (State == SERVICE_RUNNING) ? SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN : 0;
  SetServiceStatus (gHandle, &gStatus);
}

static DWORD WINAPI
Control (
  DWORD   Code,
  DWORD   Type,
  LPVOID  Data,
  LPVOID  Context
  )
{
  (void)Type;
  (void)Data;
  (void)Context;
  if ((Code == SERVICE_CONTROL_STOP) || (Code == SERVICE_CONTROL_SHUTDOWN)) {
    Report (SERVICE_STOPPED);
  }

  return NO_ERROR;
}

static void WINAPI
ServiceMain (
  DWORD   Count,
  LPWSTR  *Arguments
  )
{
  (void)Count;
  (void)Arguments;
  gHandle = RegisterServiceCtrlHandlerExW (NAME, Control, NULL);
  if (gHandle == NULL) {
    return;
  }

  Report (SERVICE_RUNNING);
  Work (NULL);
}

void
Entry (
  void
  )
{
  static SERVICE_TABLE_ENTRYW  Table[2];

  Table[0].lpServiceName = NAME;
  Table[0].lpServiceProc = ServiceMain;
  ExitProcess (StartServiceCtrlDispatcherW (Table) ? 0 : GetLastError ());
}

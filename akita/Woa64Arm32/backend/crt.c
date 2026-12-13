/* Minimal runtime for the freestanding backend DLL. SPDX-License-Identifier: BSD-2-Clause-Patent */
typedef int BOOL;
typedef unsigned long DWORD;

__declspec(dllimport) long LdrDisableThreadCalloutsForDll(void *);

int _fltused = 0;   /* the MSVC ABI expects this symbol when floating point is used */

BOOL DllMain(void *hinst, DWORD reason, void *reserved)
{
    (void)reserved;
    if (reason == 1 /* DLL_PROCESS_ATTACH */) LdrDisableThreadCalloutsForDll(hinst);
    return 1;
}

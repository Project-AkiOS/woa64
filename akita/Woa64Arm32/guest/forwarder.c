/*
 * The code of a generated ARM32 forwarder DLL (gen-forwarder.py): its entry point and the one function behind every
 * export the 64-bit forwarder implements itself. Thumb-2, no CRT, imports ntdll only. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
__declspec(dllimport) void __stdcall RtlSetLastWin32Error(unsigned long Error);

int __stdcall DllMain(void *Instance, unsigned long Reason, void *Reserved)
{
    (void)Instance; (void)Reason; (void)Reserved;
    return 1;
}

/* AAPCS: the caller owns its arguments, so one function serves every signature. Returns 0 (FALSE / NULL). */
unsigned long a32_unimplemented(void)
{
    RtlSetLastWin32Error(120);          /* ERROR_CALL_NOT_IMPLEMENTED */
    return 0;
}

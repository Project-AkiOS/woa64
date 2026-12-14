/*
 * thunks.S: the entries Woa64GpuUmd.dll puts into the runtime's function tables (AArch64; COFF for the DLL, ELF for
 * the host test under qemu-aarch64).
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Thunk i loads its number into w16 and branches to w64u_common, which saves every argument register (x0-x8,
 * q0-q7), calls w64u_enter(i, &saved x0) for the counters, restores them all, pops its frame and branches to the
 * function w64u_enter returned. The callee sees exactly the registers, stack and return address the caller set up:
 * arguments on the stack, floating-point and vector arguments, an indirect result (x8) and the return all pass
 * through untouched. x16/x17 are the intra-procedure-call scratch registers; x18 (the TEB on Windows) is not touched.
 */
#include "w64umd_thunks.h"

#ifdef _WIN32
#define SEH(x) x
#define FUNC_TYPE(name)
#else
#define SEH(x)
#define FUNC_TYPE(name) .type name, %function
#endif

#define FRAME 0xE0

        .text
        .p2align 4
        .globl  w64u_common
        FUNC_TYPE(w64u_common)
w64u_common:
        SEH(.seh_proc w64u_common)
        stp     x29, x30, [sp, #-FRAME]!
        SEH(.seh_save_fplr_x FRAME)
        mov     x29, sp
        SEH(.seh_set_fp)
        SEH(.seh_endprologue)
        stp     x0, x1, [sp, #0x10]
        stp     x2, x3, [sp, #0x20]
        stp     x4, x5, [sp, #0x30]
        stp     x6, x7, [sp, #0x40]
        str     x8, [sp, #0x50]
        stp     q0, q1, [sp, #0x60]
        stp     q2, q3, [sp, #0x80]
        stp     q4, q5, [sp, #0xA0]
        stp     q6, q7, [sp, #0xC0]
        mov     w0, w16
        add     x1, sp, #0x10
        bl      w64u_enter
        mov     x16, x0
        ldp     q6, q7, [sp, #0xC0]
        ldp     q4, q5, [sp, #0xA0]
        ldp     q2, q3, [sp, #0x80]
        ldp     q0, q1, [sp, #0x60]
        ldr     x8, [sp, #0x50]
        ldp     x6, x7, [sp, #0x40]
        ldp     x4, x5, [sp, #0x30]
        ldp     x2, x3, [sp, #0x20]
        ldp     x0, x1, [sp, #0x10]
        SEH(.seh_startepilogue)
        ldp     x29, x30, [sp], #FRAME
        SEH(.seh_save_fplr_x FRAME)
        SEH(.seh_endepilogue)
        br      x16
        SEH(.seh_endproc)

/* the thunks: leaf code without a frame (no unwind data needed: LR is still the caller's) */
        .p2align 3
        .globl  w64u_thunks
w64u_thunks:
        .set    w64u_i, 0
        .rept   W64U_THUNKS
        movz    w16, #w64u_i
        b       w64u_common
        .set    w64u_i, w64u_i + 1
        .endr
        .globl  w64u_thunks_end
w64u_thunks_end:

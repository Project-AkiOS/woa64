/*
 * w64umd_thunks.h: the size of the thunk array (thunks.S), shared by the assembler and C. Macros only.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Thunk i is W64U_THUNK_BYTES bytes at w64u_thunks + i * W64U_THUNK_BYTES. Device table variant v, entry s:
 * i = v * W64U_DEV_SLOTS + s; DXGI table variant v, entry s: i = W64U_DEV_THUNKS + v * W64U_DXGI_SLOTS + s.
 * A variant is one distinct set of the rasterizer's function pointers (it fills every device of one Interface with
 * the same table, so a process normally needs one of each).
 */
#ifndef W64UMD_THUNKS_H
#define W64UMD_THUNKS_H

#define W64U_DEV_VARIANTS   4
#define W64U_DEV_SLOTS      192         /* >= the largest table the rasterizer fills: 0x5C0 bytes = 184 entries */
#define W64U_DXGI_VARIANTS  4
#define W64U_DXGI_SLOTS     32
#define W64U_DEV_THUNKS     (W64U_DEV_VARIANTS * W64U_DEV_SLOTS)
#define W64U_THUNKS         (W64U_DEV_THUNKS + W64U_DXGI_VARIANTS * W64U_DXGI_SLOTS)
#define W64U_THUNK_BYTES    8           /* mov w16, #i; b w64u_common */

/* w64u_common's frame: x29/x30, x0-x8 (Args, at +0x10), q0-q7, the thunk's index and the call's result. The
   caller's stack arguments start at Args[W64U_STACK_ARGS] (the frame's end); w64u_enter returning its function with
   bit 0 set asks for w64u_after once the function returned (register arguments only: the callee is called) */
#define W64U_FRAME          0xF0
#define W64U_STACK_ARGS     ((W64U_FRAME - 0x10) / 8)

#endif

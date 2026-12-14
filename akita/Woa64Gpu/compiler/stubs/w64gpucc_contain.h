/*
 * Force-included (-include, after w64_msvc_compat.h) in the contained build of the compiler, `W64GPUCC_CONTAIN=1
 * bash build.sh lib OUT`: the library linked into Woa64GpuUmd.dll, which compiles shaders inside other processes
 * (dwm.exe). There, nothing in the compiler may end the process. Every way Mesa's code can do so becomes a call of
 * w64gpucc_fatal(), which the embedder provides and which must not return (the UMD raises an exception that its
 * compile thread catches, and reports the shader as failed):
 *
 *  - abort() and exit(), called directly (bi_validate/va_validate, pan_cut.c, dag.c, nir_serialize.c, c11 threads);
 *  - UNREACHABLE() and assume(): Mesa's release builds turn them into __builtin_unreachable(), undefined behaviour
 *    when reached (the code after it is whatever follows); here they are checked calls.
 *
 * assert() stays off, as in Mesa's release builds (the library is otherwise the release build of build.sh OUT).
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef W64GPUCC_CONTAIN_H
#define W64GPUCC_CONTAIN_H

/* the C library's declarations first, so that the macros below only change calls */
#include <assert.h>
#include <stdlib.h>
#ifdef _WIN32
#include <process.h>            /* declares exit() again */
#endif
#include "util/macros.h"

#ifdef __cplusplus
extern "C" {
#endif

enum w64gpucc_fatal_kind {
   W64GPUCC_FATAL_ABORT = 1,
   W64GPUCC_FATAL_EXIT = 2,
   W64GPUCC_FATAL_UNREACHABLE = 3,
};

/* provided by the embedder; must not return */
#if defined(_MSC_VER)
__declspec(noreturn)
#else
__attribute__((noreturn))
#endif
void w64gpucc_fatal(const char *file, int line, int kind);

#ifdef __cplusplus
}
#endif

#define abort() w64gpucc_fatal(__FILE__, __LINE__, W64GPUCC_FATAL_ABORT)
#define exit(code) ((void)(code), w64gpucc_fatal(__FILE__, __LINE__, W64GPUCC_FATAL_EXIT))

#undef UNREACHABLE
#define UNREACHABLE(str)                                       \
   do {                                                        \
      (void)"" str; /* str must be a string literal */         \
      w64gpucc_fatal(__FILE__, __LINE__, W64GPUCC_FATAL_UNREACHABLE); \
   } while (0)

#undef assume
#define assume(expr) ((expr) ? (void)0 : w64gpucc_fatal(__FILE__, __LINE__, W64GPUCC_FATAL_UNREACHABLE))

#endif

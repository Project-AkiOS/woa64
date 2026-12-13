/*
 * Force-included (-include) in the Windows build only. Mesa's src/util/u_atomic.h (MSVC path) uses the lower-case
 * _interlocked*64 / _interlockedadd intrinsics that newer MSVC (intrin0.inl.h, intrin.h of VS 2019 and later)
 * declares for every architecture. VS 2017's headers and clang do not provide them for ARM64, so they are defined
 * here on top of the upper-case intrinsics, which clang implements. Also PATH_MAX and alloca, which the UCRT headers do not define.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef W64_MSVC_COMPAT_H
#define W64_MSVC_COMPAT_H

#if defined(_MSC_VER) && defined(__clang__) && defined(_M_ARM64)
#include <intrin.h>

static __inline __int64 _interlockedexchange64(__int64 volatile *t, __int64 v) { return _InterlockedExchange64(t, v); }
static __inline __int64 _interlockedincrement64(__int64 volatile *t) { return _InterlockedIncrement64(t); }
static __inline __int64 _interlockeddecrement64(__int64 volatile *t) { return _InterlockedDecrement64(t); }
static __inline __int64 _interlockedexchangeadd64(__int64 volatile *t, __int64 v) { return _InterlockedExchangeAdd64(t, v); }
static __inline __int64 _interlockedadd64(__int64 volatile *t, __int64 v) { return _InterlockedExchangeAdd64(t, v) + v; }
static __inline long _interlockedadd(long volatile *t, long v) { return _InterlockedExchangeAdd(t, v) + v; }
#endif

#ifdef _WIN32
/* POSIX PATH_MAX, as Mesa's own util/memstream.h defines it for Windows (bifrost_compile.c's shader dump uses it). */
#ifndef PATH_MAX
#define PATH_MAX 260 /* _MAX_PATH */
#endif

/* alloca, which glibc's stdlib.h declares and bi_spill_ssa.c uses without util/c99_alloca.h. */
#include <malloc.h>
#ifndef alloca
#define alloca _alloca
#endif
#endif

#endif

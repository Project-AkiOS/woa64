#!/bin/bash
# Woa64GpuCompiler: the shader compiler of our Direct3D driver for akita's Mali-G715 (arch 11, Valhall): a vendored
# subset of Mesa's panfrost compiler (mesa/, README.md) under a thin interface of our own (w64gpucc.h). Run in WSL
# (clang/lld/llvm-lib 19; MSVC 2017 + Windows SDK 10.0.16299 under /mnt/c for the Windows build). Nothing is generated
# at build time and no Python is needed.
#   bash build.sh test   native (Linux host) build with clang, then runs the self-test and the DXBC front end test
#                        (unit tests, then the blob sets: W64DXBC_BLOBS, every VS/PS must compile, default
#                        /mnt/c/AkiWP/re/gpu/dxbc/blobs; W64DXBC_EXTRA, report only, default .../blobs-d2d;
#                        a missing directory is skipped; W64DXBC_VERBOSE=1 prints the line of every blob)
#   bash build.sh OUT    aarch64-pc-windows-msvc: OUT/w64gpucc.lib (static) and OUT/w64gpucc_test.exe (static CRT,
#                        OneCore.lib + ntdll.lib, no kernel32.lib), which runs the same self-test and exits 0/1
#   bash build.sh lib OUT  OUT/w64gpucc.lib only; with W64GPUCC_CONTAIN=1 the contained build that Woa64GpuUmd.dll
#                        links (stubs/w64gpucc_contain.h: abort, exit, UNREACHABLE and assume call the embedder's
#                        w64gpucc_fatal instead of ending the process)
#   bash build.sh hostlib OUT  OUT/libw64gpucc.a, native release build (as the Windows library: no asserts, no Mesa
#                        debug checks; W64GPUCC_CONTAIN=1 contained the same way), for Woa64GpuUmd's host tests
# W64GPUCC_MESA overrides the Mesa tree (default mesa/; maintainers point it at a fresh one to check a re-vendor).
set -e
ROOT=$(cd "$(dirname "$0")" && pwd)
M=${W64GPUCC_MESA:-$ROOT/mesa}
G=$M/generated
JOBS=${JOBS:-$(nproc)}

# Include order as in Mesa's meson build: bifrost/ first, so its compiler.h wins over util/compiler.h for the
# generated bi_*.h, which include "compiler.h" but do not live next to it.
INC=(-I"$ROOT" -I"$M/src/panfrost/compiler/bifrost" -I"$G/src/panfrost/compiler/bifrost"
     -I"$M/src/panfrost/compiler/bifrost/valhall" -I"$G/src/panfrost/compiler/bifrost/valhall"
     -I"$M/include" -I"$M/src" -I"$G/src" -I"$M/src/compiler" -I"$G/src/compiler" -I"$M/src/compiler/nir"
     -I"$G/src/compiler/nir" -I"$M/src/util" -I"$G/src/util" -I"$M/src/util/format" -I"$G/src/util/format"
     -I"$M/src/panfrost" -I"$M/src/panfrost/compiler" -I"$M/src/panfrost/model")

# Mesa's own warning set (meson.build _trial_c, clang flavour) and its feature macros for clang.
WARN=(-Wall -Werror=implicit-function-declaration -Werror=missing-prototypes -Werror=return-type -Werror=empty-body
      -Werror=incompatible-pointer-types -Werror=int-conversion -Wimplicit-fallthrough -Wmisleading-indentation
      -Wno-missing-field-initializers -Wno-unknown-pragmas -Wno-microsoft-enum-value -Wno-unused-function
      -Werror=format -Wformat-security -Wno-initializer-overrides -Wno-pointer-arith)
DEFS=(-DPACKAGE_VERSION=\"26.2.8\" -DHAVE___BUILTIN_BSWAP32 -DHAVE___BUILTIN_BSWAP64 -DHAVE___BUILTIN_CLZ
      -DHAVE___BUILTIN_CLZLL -DHAVE___BUILTIN_CTZ -DHAVE___BUILTIN_EXPECT -DHAVE___BUILTIN_FFS -DHAVE___BUILTIN_FFSLL
      -DHAVE___BUILTIN_POPCOUNT -DHAVE___BUILTIN_POPCOUNTLL -DHAVE___BUILTIN_UNREACHABLE
      -DHAVE___BUILTIN_TYPES_COMPATIBLE_P -DHAVE___BUILTIN_ADD_OVERFLOW -DHAVE_FUNC_ATTRIBUTE_CONST
      -DHAVE_FUNC_ATTRIBUTE_FLATTEN -DHAVE_FUNC_ATTRIBUTE_MALLOC -DHAVE_FUNC_ATTRIBUTE_PURE
      -DHAVE_FUNC_ATTRIBUTE_UNUSED -DHAVE_FUNC_ATTRIBUTE_WARN_UNUSED_RESULT -DHAVE_FUNC_ATTRIBUTE_FORMAT
      -DHAVE_FUNC_ATTRIBUTE_PACKED -DHAVE_FUNC_ATTRIBUTE_RETURNS_NONNULL -DHAVE_FUNC_ATTRIBUTE_NORETURN
      -DHAVE_FUNC_ATTRIBUTE_COLD -DHAVE_STRUCT_TIMESPEC
      -DBLAKE3_NO_SSE2 -DBLAKE3_NO_SSE41 -DBLAKE3_NO_AVX2 -DBLAKE3_NO_AVX512 -DBLAKE3_USE_NEON=0)
COMMON=(-std=c11 -O2 -fno-math-errno -fno-trapping-math -fno-common -ffunction-sections -fdata-sections
        "${WARN[@]}" "${DEFS[@]}" "${INC[@]}")

# sources.txt: "<all|posix|win32> <path under mesa/>"; ours are listed here.
OURS=(w64gpucc.c w64dxbc.c stubs/pan_cut.c stubs/u_qsort.c)
mesa_sources() { # $1 = posix|win32
    while read -r tag path; do
        case "$tag" in all|"$1") echo "$M/$path" ;; esac
    done < <(grep -v '^#' "$ROOT/sources.txt" | grep .)
}

compile_all() { # $1 = object dir, $2 = object suffix, rest = compiler and flags; sets OBJS
    local od=$1 sfx=$2 f o p; shift 2
    local srcs=("${MESA_SRCS[@]}")
    for f in "${OURS[@]}"; do srcs+=("$ROOT/$f"); done
    mkdir -p "$od"
    OBJS=()
    for f in "${srcs[@]}"; do
        o="$od/$(echo "${f#"$ROOT"/}" | tr '/' '_')"; o="${o%.c}.$sfx"
        OBJS+=("$o")
        while (( $(jobs -rp | wc -l) >= JOBS )); do wait -n || exit 1; done
        "$@" -c "$f" -o "$o" &
    done
    for p in $(jobs -p); do wait "$p" || exit 1; done
}

if [ "$1" = hostlib ]; then
    OUT=${2:?usage: build.sh hostlib OUT}
    mkdir -p "$OUT"
    OUT=$(cd "$OUT" && pwd)
    T=$(mktemp -d)
    trap 'rm -rf "$T"' EXIT
    mapfile -t MESA_SRCS < <(mesa_sources posix)
    HOST=(-g -DNDEBUG -DMESA_DEBUG=0 -D_GNU_SOURCE -DHAVE_PTHREAD -DHAVE_ENDIAN_H -DHAVE_LINUX_FUTEX_H
          -DUSE_GCC_ATOMIC_BUILTINS -DHAVE_GNU_QSORT_R -DHAVE_SYSCONF -DHAVE_PROGRAM_INVOCATION_NAME
          -DHAVE_FUNC_ATTRIBUTE_VISIBILITY -Wno-unused-variable -Wno-unused-but-set-variable)
    if [ -n "$W64GPUCC_CONTAIN" ]; then
        HOST+=(-include "$ROOT/stubs/w64gpucc_contain.h")
    fi
    compile_all "$T/obj" o ${CC:-clang} "${COMMON[@]}" "${HOST[@]}"
    rm -f "$OUT/libw64gpucc.a"
    llvm-ar rcs "$OUT/libw64gpucc.a" "${OBJS[@]}"
    ls -la "$OUT/libw64gpucc.a"
    exit 0
fi

if [ "$1" = test ]; then
    T=$(mktemp -d)
    trap 'rm -rf "$T"' EXIT
    mapfile -t MESA_SRCS < <(mesa_sources posix)
    # Asserts and Mesa's debug checks (nir_validate) on in the host test.
    HOST=(-g -D_GNU_SOURCE -DMESA_DEBUG=1 -DHAVE_PTHREAD -DHAVE_ENDIAN_H -DHAVE_LINUX_FUTEX_H
          -DUSE_GCC_ATOMIC_BUILTINS -DHAVE_GNU_QSORT_R -DHAVE_SYSCONF -DHAVE_PROGRAM_INVOCATION_NAME
          -DHAVE_FUNC_ATTRIBUTE_VISIBILITY -fvisibility=hidden)
    compile_all "$T/obj" o ${CC:-clang} "${COMMON[@]}" "${HOST[@]}"
    ${CC:-clang} -c "$ROOT/w64gpucc_test.c" -o "$T/test.o" "${COMMON[@]}" "${HOST[@]}"
    ${CC:-clang} -fuse-ld=lld -Wl,--gc-sections -o "$T/w64gpucc_test" "$T/test.o" "${OBJS[@]}" -lm -lpthread
    "$T/w64gpucc_test"
    ${CC:-clang} -c "$ROOT/w64dxbc_test.c" -o "$T/dxbc_test.o" "${COMMON[@]}" "${HOST[@]}"
    ${CC:-clang} -fuse-ld=lld -Wl,--gc-sections -o "$T/w64dxbc_test" "$T/dxbc_test.o" "${OBJS[@]}" -lm -lpthread
    "$T/w64dxbc_test" -r "${W64DXBC_BLOBS:-/mnt/c/AkiWP/re/gpu/dxbc/blobs}" \
        -o "${W64DXBC_EXTRA:-/mnt/c/AkiWP/re/gpu/dxbc/blobs-d2d}" > "$T/dxbc.log" || { cat "$T/dxbc.log"; exit 1; }
    if [ -n "$W64DXBC_VERBOSE" ]; then cat "$T/dxbc.log"
    else grep -E "^(unit tests|summary|robustness: [0-9]|PASS|FAIL)|^  FAIL|^ +[0-9]+ x " "$T/dxbc.log"; fi
    exit 0
fi

LIBONLY=
if [ "$1" = lib ]; then
    LIBONLY=1
    shift
fi
OUT=${1:?usage: build.sh OUT | lib OUT | test}
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)
B=$(mktemp -d)
trap 'rm -rf "$B"' EXIT

VC="/mnt/c/Program Files (x86)/Microsoft Visual Studio/2017/Community/VC/Tools/MSVC/14.16.27023"
KITS="/mnt/c/Program Files (x86)/Windows Kits/10"
SDK=10.0.16299.0
# -idirafter puts the MSVC/SDK headers after clang's own (stdint.h, intrin.h, arm_neon.h), as clang-cl does with INCLUDE.
WIN=(--target=aarch64-pc-windows-msvc -fms-compatibility-version=19.16 -DNDEBUG -DMESA_DEBUG=0
     -idirafter "$VC/include" -idirafter "$KITS/Include/$SDK/ucrt" -idirafter "$KITS/Include/$SDK/um" -idirafter "$KITS/Include/$SDK/shared"
     -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00 -DWIN32_LEAN_AND_MEAN -DNOMINMAX -D_USE_MATH_DEFINES -D_UCRT_NOISY_NAN
     -D_CRT_NONSTDC_NO_DEPRECATE -D_CRT_SECURE_NO_WARNINGS -D_CRT_SECURE_NO_DEPRECATE -DHAVE_QSORT_S
     -Wno-unused-variable -Wno-unused-but-set-variable -include "$ROOT/stubs/w64_msvc_compat.h"
     -Wno-invalid-noreturn) # c11/impl/threads_win32.c: _Noreturn thrd_exit ends in _endthreadex, not marked noreturn
if [ -n "$W64GPUCC_CONTAIN" ]; then
    WIN+=(-include "$ROOT/stubs/w64gpucc_contain.h")
fi
mapfile -t MESA_SRCS < <(mesa_sources win32)
compile_all "$B/obj" obj ${CC:-clang} "${COMMON[@]}" "${WIN[@]}"
rm -f "$OUT/w64gpucc.lib"
llvm-lib /out:"$OUT/w64gpucc.lib" "${OBJS[@]}"
if [ -n "$LIBONLY" ]; then
    ls -la "$OUT/w64gpucc.lib"
    exit 0
fi
${CC:-clang} -c "$ROOT/w64gpucc_test.c" -o "$B/w64gpucc_test.obj" "${COMMON[@]}" "${WIN[@]}"
# Static CRT (libcmt, libvcruntime, libucrt: the OneCore flavour of the VC libraries), imports through OneCore.lib's
# API sets and ntdll.lib only. kernel32.lib and the other desktop umbrella libraries the CRT objects ask for by
# default are refused, so an import that only kernel32.dll could satisfy fails the link instead of slipping in.
lld-link /nologo /machine:arm64 /subsystem:windows /entry:mainCRTStartup /opt:ref /opt:icf /dynamicbase \
    /out:"$OUT/w64gpucc_test.exe" "$B/w64gpucc_test.obj" "$OUT/w64gpucc.lib" \
    /libpath:"$VC/lib/onecore/arm64" /libpath:"$KITS/Lib/$SDK/ucrt/arm64" /libpath:"$KITS/Lib/$SDK/um/arm64" \
    libcmt.lib libvcruntime.lib libucrt.lib oldnames.lib OneCore.lib ntdll.lib \
    /nodefaultlib:kernel32.lib /nodefaultlib:user32.lib /nodefaultlib:advapi32.lib /nodefaultlib:msvcrt.lib \
    /nodefaultlib:vcruntime.lib /nodefaultlib:ucrt.lib
ls -la "$OUT/w64gpucc.lib" "$OUT/w64gpucc_test.exe"

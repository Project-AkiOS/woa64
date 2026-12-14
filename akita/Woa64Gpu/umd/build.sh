#!/bin/bash
# Woa64GpuUmd: the Direct3D 10/11 user-mode driver of akita's display adapter (stage 1: a counting pass-through to
# the system's software rasterizer). Run in WSL (clang/lld/llvm-rc 19; MSVC 2017 + Windows SDK 10.0.16299 under
# /mnt/c; qemu-aarch64 and the aarch64 Linux cross gcc for the test).
#   bash build.sh OUT    OUT/Woa64GpuUmd.dll (ARM64, static C runtime, OneCore.lib, exports OpenAdapter10_2 only)
#   bash build.sh test   the host test: census.c + thunks.S as they are, built for aarch64 Linux and run under
#                        qemu-aarch64 against a fake rasterizer (every slot forwards registers, stack and result),
#                        the SDK header's tables against the sizes the DLL assumes (census.py --check), then the
#                        DLL built and its exports and imports checked
# `ak --target woa64 drivers Woa64GpuUmd` calls `build.sh OUT` and kit-signs the result.
# A test boot's census (the miniport's UM* traces in the monitor log): python3 census.py LOG.
set -e
ROOT=$(cd "$(dirname "$0")" && pwd)
OUT=${1:?usage: build.sh OUT | test}

VC="/mnt/c/Program Files (x86)/Microsoft Visual Studio/2017/Community/VC/Tools/MSVC/14.16.27023"
KITS="/mnt/c/Program Files (x86)/Windows Kits/10"
SDK=10.0.16299.0

dll() { # $1 = output directory
    local B
    B=$(mktemp -d)
    # (-idirafter: the MSVC/SDK headers after clang's own; km/ for d3dkmthk.h, which d3d10umddi.h includes)
    local CFLAGS=(--target=aarch64-pc-windows-msvc -fms-compatibility-version=19.16 -std=c11 -O2 -Wall -Werror
        -DNDEBUG -idirafter "$VC/include" -idirafter "$KITS/Include/$SDK/ucrt" -idirafter "$KITS/Include/$SDK/um"
        -idirafter "$KITS/Include/$SDK/shared" -idirafter "$KITS/Include/$SDK/km" -D_WIN32_WINNT=0x0A00
        -DWINVER=0x0A00 -Wno-unknown-pragmas -Wno-microsoft-enum-value -Wno-pragma-pack
        -Wno-microsoft-anon-tag -I"$ROOT")
    clang "${CFLAGS[@]}" -c "$ROOT/umd.c" -o "$B/umd.obj"
    clang "${CFLAGS[@]}" -c "$ROOT/census.c" -o "$B/census.obj"
    clang --target=aarch64-pc-windows-msvc -I"$ROOT" -c "$ROOT/thunks.S" -o "$B/thunks.obj"
    llvm-rc /nologo /FO "$B/umd.res" "$ROOT/Woa64GpuUmd.rc"
    # no /guard:cf: the runtime calls our thunks through its CFG check, and a module without CFG data is all valid
    lld-link /nologo /dll /noimplib /machine:arm64 /subsystem:windows /opt:ref /opt:icf /dynamicbase /nxcompat \
        /out:"$1/Woa64GpuUmd.dll" "$B/umd.obj" "$B/census.obj" "$B/thunks.obj" "$B/umd.res" \
        /libpath:"$VC/lib/onecore/arm64" /libpath:"$KITS/Lib/$SDK/ucrt/arm64" /libpath:"$KITS/Lib/$SDK/um/arm64" \
        libcmt.lib libvcruntime.lib libucrt.lib OneCore.lib \
        /nodefaultlib:kernel32.lib /nodefaultlib:user32.lib /nodefaultlib:advapi32.lib /nodefaultlib:msvcrt.lib \
        /nodefaultlib:vcruntime.lib /nodefaultlib:ucrt.lib
    rm -rf "$B"
}

if [ "$OUT" = test ]; then
    B=$(mktemp -d)
    trap 'rm -rf "$B"' EXIT
    # the fake rasterizer's functions: FAKE(0) .. FAKE(191) and their table
    { echo "#define NFAKES 192"
      for i in $(seq 0 191); do echo "FAKE($i)"; done
      echo "static void *const gFakes[NFAKES] = {"
      for i in $(seq 0 191); do echo "    (void *)fake_$i,"; done
      echo "};"; } > "$B/fakes.h"
    aarch64-linux-gnu-gcc -std=gnu11 -O2 -Wall -Werror -I"$ROOT" -I"$B" -o "$B/umd_test" "$ROOT/tests/umd_test.c" \
        "$ROOT/census.c" "$ROOT/thunks.S" -static -lpthread
    qemu-aarch64 "$B/umd_test"
    python3 "$ROOT/census.py" --check
    dll "$B"
    EXP=$(llvm-readobj --coff-exports "$B/Woa64GpuUmd.dll" | grep 'Name:' | awk '{print $2}' | tr '\n' ' ')
    [ "$EXP" = "OpenAdapter10_2 " ] || { echo "FAIL exports: $EXP"; exit 1; }
    IMP=$(llvm-readobj --coff-imports "$B/Woa64GpuUmd.dll" | grep 'Name:' | grep -v '^ *Name: [A-Za-z0-9_]*$' |
          awk '{print $2}' | sort -u | tr '\n' ' ')
    echo "Woa64GpuUmd.dll: exports $EXP; imports $IMP"
    case "$IMP" in *d3d10warp*|*kernel32.dll*) echo "FAIL imports"; exit 1 ;; esac
    echo "umd test passed"
    exit 0
fi

mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)
dll "$OUT"
ls -la "$OUT/Woa64GpuUmd.dll"

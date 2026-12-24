#!/bin/bash
# Woa64GpuUmd: the Direct3D 10/11 user-mode driver of akita's display adapter (stage 2: a pass-through to the
# system's software rasterizer that counts and observes the DDI calls and compiles every shader for the Mali on the
# side). Run in WSL (clang/lld/llvm-rc 19; MSVC 2017 + Windows SDK 10.0.16299 under /mnt/c; qemu-aarch64 and the
# aarch64 Linux cross gcc for the test). The shader compiler is ../compiler, linked in as its contained build.
#   bash build.sh OUT    OUT/Woa64GpuUmd.dll (ARM64, static C runtime, OneCore.lib, exports OpenAdapter10_2 only)
#   bash build.sh test   the host tests: census.c + thunks.S as they are, built for aarch64 Linux and run under
#                        qemu-aarch64 against a fake rasterizer (every slot forwards registers, stack and result);
#                        the observers (observe.c) through the same thunks (tests/observe_test.c), their report
#                        decoded by census.py; the in-DLL compile path (shader.c, contained compiler) natively over
#                        dwmcore's shaders (tests/shader_test.c, W64UMD_BLOBS, default /mnt/c/AkiWP/re/gpu/dxbc/blobs;
#                        then W64UMD_EXTRA, report only, default .../blobs-d2d; a missing directory is skipped);
#                        the replay job natively (tests/replay_test.c: A0 against Woa64GpuTest's proven draw words,
#                        genxml round trips, the job checker, the picture model); step A1's job natively
#                        (tests/replay_a1_test.c: blend/sampler/format translations, a synthetic frame and the
#                        captured dwm frame W64UMD_FRAME, default /mnt/c/AkiWP/re/r152-umd1.bin, walked draw by draw);
#                        the SDK header's tables against the sizes the DLL assumes (census.py --check), then the
#                        DLL built and its exports and imports checked
# `ak --target woa64 drivers Woa64GpuUmd` calls `build.sh OUT` and kit-signs the result.
# A test boot's census (the miniport's UM* traces in the monitor log): python3 census.py LOG; the miniport's file
# (Woa64Umd-<n>.bin in the Data partition's root): python3 census.py --file Woa64Umd-2.bin.
set -e
ROOT=$(cd "$(dirname "$0")" && pwd)
CC_ROOT=$(cd "$ROOT/../compiler" && pwd)
OUT=${1:?usage: build.sh OUT | test}

VC="/mnt/c/Program Files (x86)/Microsoft Visual Studio/2017/Community/VC/Tools/MSVC/14.16.27023"
KITS="/mnt/c/Program Files (x86)/Windows Kits/10"
SDK=10.0.16299.0
# Mesa's genxml pack headers (vendored with the compiler, MIT) for replay.c
CM="$CC_ROOT/mesa"
GENXML=(-I"$CM/src" -I"$CM/src/panfrost" -I"$CM/generated/src" -I"$CM/generated/src/panfrost" -I"$CM/include")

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
    clang "${CFLAGS[@]}" -c "$ROOT/observe.c" -o "$B/observe.obj"
    clang "${CFLAGS[@]}" -I"$CC_ROOT" -c "$ROOT/shader.c" -o "$B/shader.obj"
    clang "${CFLAGS[@]}" -I"$CC_ROOT" "${GENXML[@]}" -c "$ROOT/replay.c" -o "$B/replay.obj"
    clang --target=aarch64-pc-windows-msvc -I"$ROOT" -c "$ROOT/thunks.S" -o "$B/thunks.obj"
    llvm-rc /nologo /FO "$B/umd.res" "$ROOT/Woa64GpuUmd.rc"
    # the compiler, contained: its abort/exit/unreachable call our w64gpucc_fatal (umd.c)
    W64GPUCC_CONTAIN=1 bash "$CC_ROOT/build.sh" lib "$B/cc" > "$B/cc.log" 2>&1 || { cat "$B/cc.log"; exit 1; }
    # no /guard:cf: the runtime calls our thunks through its CFG check, and a module without CFG data is all valid
    lld-link /nologo /dll /noimplib /machine:arm64 /subsystem:windows /opt:ref /opt:icf /dynamicbase /nxcompat \
        /out:"$1/Woa64GpuUmd.dll" "$B/umd.obj" "$B/census.obj" "$B/observe.obj" "$B/shader.obj" "$B/replay.obj" \
        "$B/thunks.obj" \
        "$B/umd.res" "$B/cc/w64gpucc.lib" \
        /libpath:"$VC/lib/onecore/arm64" /libpath:"$KITS/Lib/$SDK/ucrt/arm64" /libpath:"$KITS/Lib/$SDK/um/arm64" \
        libcmt.lib libvcruntime.lib libucrt.lib oldnames.lib OneCore.lib ntdll.lib \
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
        "$ROOT/census.c" "$ROOT/observe.c" "$ROOT/thunks.S" -static -lpthread
    qemu-aarch64 "$B/umd_test"
    aarch64-linux-gnu-gcc -std=gnu11 -O2 -fno-omit-frame-pointer -Wall -Werror -I"$ROOT" -o "$B/observe_test" \
        "$ROOT/tests/observe_test.c" "$ROOT/observe.c" "$ROOT/census.c" "$ROOT/thunks.S" -static -lpthread
    qemu-aarch64 "$B/observe_test" "$B/report.bin"
    qemu-aarch64 "$B/observe_test" loop
    qemu-aarch64 "$B/observe_test" kept
    python3 "$ROOT/census.py" --report "$B/report.bin" > "$B/report.txt" || { cat "$B/report.txt"; exit 1; }
    grep -E "^(draws|shaders:|captured)|shader 1 |pipeline 1:" "$B/report.txt"
    grep -q "^captured frame after 5 presents: 1 events, 1 draws" "$B/report.txt" || { echo "FAIL report decode"; exit 1; }
    # the miniport's file around it (W64UMD_FILE: header, one process, an empty census, the report), decoded
    python3 - "$B/report.bin" "$B/file.bin" <<'PY'
import struct, sys, zlib
r = open(sys.argv[1], 'rb').read()
body = struct.pack('<QQ6I', int.from_bytes(b'dwm.exe', 'little'), 1234, 3, 2, 0, 0x480, len(r), 0) + bytes(0x480) + r
open(sys.argv[2], 'wb').write(struct.pack('<8I', 0x46343657, 1, 0x20 + len(body), zlib.crc32(body), 1, 150, 1, 0) + body)
PY
    python3 "$ROOT/census.py" --file "$B/file.bin" > "$B/file.txt" || { cat "$B/file.txt"; exit 1; }
    grep -q "crc ok" "$B/file.txt" && grep -q "^dwm.exe (pid 1234): 3 censuses, 2 reports" "$B/file.txt" &&
        grep -q "^  captured frame" "$B/file.txt" || { cat "$B/file.txt"; echo "FAIL file decode"; exit 1; }
    # the in-DLL compile path, natively, with the contained compiler
    W64GPUCC_CONTAIN=1 bash "$CC_ROOT/build.sh" hostlib "$B/cchost" > "$B/cchost.log" 2>&1 || { cat "$B/cchost.log"; exit 1; }
    clang -std=gnu11 -O2 -g -Wall -Werror -I"$ROOT" -I"$CC_ROOT" -o "$B/shader_test" "$ROOT/tests/shader_test.c" \
        "$ROOT/shader.c" -fuse-ld=lld "$B/cchost/libw64gpucc.a" -lm -lpthread
    "$B/shader_test" "${W64UMD_BLOBS:-/mnt/c/AkiWP/re/gpu/dxbc/blobs}"
    # the replay job (stage 3 step A): built as the DLL builds it, checked, loaded, against TestDraw's words
    clang -std=gnu11 -O1 -g -Wall -Werror -DHAVE_ENDIAN_H -fsanitize=address,undefined -I"$ROOT" -I"$CC_ROOT" \
        "${GENXML[@]}" -o "$B/replay_test" "$ROOT/tests/replay_test.c" "$ROOT/replay.c" "$ROOT/shader.c" \
        -fuse-ld=lld "$B/cchost/libw64gpucc.a" -lm -lpthread
    ASAN_OPTIONS=detect_leaks=0 "$B/replay_test"
    # step A1: the translations against D3D's rules, a synthetic frame and a captured dwm frame (W64UMD_FRAME, default
    # the r152 census file; its state only) built into jobs and walked draw by draw against what they were given
    clang -std=gnu11 -O1 -g -Wall -Werror -DHAVE_ENDIAN_H -fsanitize=address,undefined -I"$ROOT" -I"$CC_ROOT" \
        "${GENXML[@]}" -o "$B/replay_a1_test" "$ROOT/tests/replay_a1_test.c" "$ROOT/replay.c" "$ROOT/shader.c" \
        -fuse-ld=lld "$B/cchost/libw64gpucc.a" -lm -lpthread
    ASAN_OPTIONS=detect_leaks=0 "$B/replay_a1_test" "${W64UMD_FRAME:-/mnt/c/AkiWP/re/r152-umd1.bin}" \
        "${W64UMD_BLOBS:-/mnt/c/AkiWP/re/gpu/dxbc/blobs}"
    "$B/shader_test" "${W64UMD_EXTRA:-/mnt/c/AkiWP/re/gpu/dxbc/blobs-d2d}" --report-only
    python3 "$ROOT/census.py" --check
    dll "$B"
    EXP=$(llvm-readobj --coff-exports "$B/Woa64GpuUmd.dll" | grep 'Name:' | awk '{print $2}' | tr '\n' ' ')
    [ "$EXP" = "OpenAdapter10_2 " ] || { echo "FAIL exports: $EXP"; exit 1; }
    IMP=$(llvm-readobj --coff-imports "$B/Woa64GpuUmd.dll" | grep 'Name:' | grep -v '^ *Name: [A-Za-z0-9_]*$' |
          awk '{print $2}' | sort -u | tr '\n' ' ')
    echo "Woa64GpuUmd.dll: exports $EXP; imports $IMP"
    case "$IMP" in *d3d10warp*|*kernel32.dll*) echo "FAIL imports"; exit 1 ;; esac
    ls -la "$B/Woa64GpuUmd.dll"
    echo "umd test passed"
    exit 0
fi

mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)
dll "$OUT"
ls -la "$OUT/Woa64GpuUmd.dll"

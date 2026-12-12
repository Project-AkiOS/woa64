#!/bin/bash
# Woa64GpuTest: the user-mode test client of \\.\Woa64Gpu (a service program for test images). It links the shader
# compiler: ../Woa64GpuCompiler is built first (its build.sh, into a temporary directory). Run in WSL (clang/lld 19;
# MSVC 2017 + Windows SDK 10.0.16299 under /mnt/c).
#   bash build.sh OUT    OUT/Woa64GpuTest.exe (ARM64, static C runtime, OneCore.lib + ntdll.lib, no kernel32.lib)
# `ak --target woa64 drivers Woa64GpuTest` calls this and kit-signs the result.
set -e
ROOT=$(cd "$(dirname "$0")" && pwd)
CC_DIR="$ROOT/../Woa64GpuCompiler"
OUT=${1:?usage: build.sh OUT}
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)
B=$(mktemp -d)
trap 'rm -rf "$B"' EXIT

bash "$CC_DIR/build.sh" "$B/cc" > "$B/cc.log" 2>&1 || { tail -30 "$B/cc.log"; exit 1; }

VC="/mnt/c/Program Files (x86)/Microsoft Visual Studio/2017/Community/VC/Tools/MSVC/14.16.27023"
KITS="/mnt/c/Program Files (x86)/Windows Kits/10"
SDK=10.0.16299.0
# (-idirafter: the MSVC/SDK headers after clang's own, as in Woa64GpuCompiler's build.sh)
clang --target=aarch64-pc-windows-msvc -fms-compatibility-version=19.16 -std=c11 -O2 -Wall -Werror -DNDEBUG \
    -idirafter "$VC/include" -idirafter "$KITS/Include/$SDK/ucrt" -idirafter "$KITS/Include/$SDK/um" \
    -idirafter "$KITS/Include/$SDK/shared" -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00 -DWIN32_LEAN_AND_MEAN \
    -D_CRT_SECURE_NO_WARNINGS -Wno-unknown-pragmas -Wno-microsoft-enum-value -Wno-pragma-pack \
    -I"$CC_DIR" -I"$ROOT/../Woa64Gpu" -c "$ROOT/Woa64GpuTest.c" -o "$B/Woa64GpuTest.obj"
lld-link /nologo /machine:arm64 /subsystem:windows /entry:mainCRTStartup /opt:ref /opt:icf /dynamicbase \
    /out:"$OUT/Woa64GpuTest.exe" "$B/Woa64GpuTest.obj" "$B/cc/w64gpucc.lib" \
    /libpath:"$VC/lib/onecore/arm64" /libpath:"$KITS/Lib/$SDK/ucrt/arm64" /libpath:"$KITS/Lib/$SDK/um/arm64" \
    libcmt.lib libvcruntime.lib libucrt.lib oldnames.lib OneCore.lib ntdll.lib \
    /nodefaultlib:kernel32.lib /nodefaultlib:user32.lib /nodefaultlib:advapi32.lib /nodefaultlib:msvcrt.lib \
    /nodefaultlib:vcruntime.lib /nodefaultlib:ucrt.lib
ls -la "$OUT/Woa64GpuTest.exe"

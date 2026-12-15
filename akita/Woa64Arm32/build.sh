#!/bin/bash
# Woa64Arm32: ARM32 programs on akita (Tensor G3 has no AArch32): a software CPU backend for WoW64 and the 32-bit
# pieces the image lacks. Run in WSL (clang/lld/llvm-dlltool 19):
#   bash build.sh OUT [FORWARDERS64]   wowarmsw.dll (ARM64), forwarders/*.dll, a32hello.exe and a32bench.exe (ARM32)
#                                      into OUT
#   bash build.sh test [NTDLL32]       host tests of the interpreter (x86-64), optionally against a 32-bit ntdll: the
#                                      plain interpreter (built with ARM32_NO_BLOCKS) and the predecoded block cache
#   bash build.sh test-a64 [NTDLL32]   the same tests as a static aarch64-linux program under qemu-aarch64: the block
#                                      cache, then the ARM64 translator (every block translated on its first entry,
#                                      then on its third)
# ARM32_NO_BLOCKS=1 bash build.sh OUT: a backend without the block cache (the plain interpreter only)
# FORWARDERS64: the image's System32\forwarders (64-bit) to regenerate guest/*.def from; the committed ones are used
# otherwise. `ak --target woa64 drivers Woa64Arm32` calls this and kit-signs the results.
set -e
ROOT=$(cd "$(dirname "$0")" && pwd)
CORE="$ROOT/core/cpu.c $ROOT/core/thumb16.c $ROOT/core/thumb32.c $ROOT/core/a32.c $ROOT/core/vfp.c $ROOT/core/neon.c $ROOT/core/crypto.c
      $ROOT/core/block.c"

if [ "$1" = test ] || [ "$1" = test-a64 ]; then
    T=$(mktemp -d)
    (cd "$ROOT/tests" && python3 -I gen_cases.py)
    # the block engine needs clang (musttail); the compiled workloads of the lockstep test are Thumb-2 C
    TF="-O2 -g -Wall -Wno-unused-function -fno-strict-aliasing -ffp-contract=off -frounding-math -std=gnu11 -I$ROOT/core"
    TESTS="$ROOT/tests/test_main.c $ROOT/tests/test_ntdll.c $ROOT/tests/test_blocks.c"
    if [ "$1" = test-a64 ]; then
        A64="--target=aarch64-linux-gnu -fuse-ld=lld -static"
        clang $A64 $TF -o "$T/arm32test" $CORE $TESTS -lm -lpthread
    else
        ${CC:-clang} $TF -DARM32_NO_BLOCKS -o "$T/arm32test-plain" $CORE $TESTS -lm -lpthread
        ${CC:-clang} $TF -o "$T/arm32test" $CORE $TESTS -lm -lpthread
    fi
    clang --target=armv7a-none-eabi -mthumb -mcpu=cortex-a15 -mfloat-abi=hard -mfpu=neon-vfpv4 -O2 -ffreestanding -fno-builtin \
        -ffunction-sections -c "$ROOT/tests/lockstep_guest.c" -o "$T/guest.o"
    ld.lld -T "$ROOT/tests/guest.ld" -o "$T/guest.elf" "$T/guest.o"
    llvm-objcopy -O binary "$T/guest.elf" "$T/guest.bin"
    NT=${2:+ntdll $2}
    if [ "$1" = test-a64 ]; then
        qemu-aarch64 "$T/arm32test" $NT blocks "$T/guest.bin"
        qemu-aarch64 "$T/arm32test" $NT blocks "$T/guest.bin" jit 1
        qemu-aarch64 "$T/arm32test" $NT blocks "$T/guest.bin" jit 3
    else
        "$T/arm32test-plain" $NT
        "$T/arm32test" $NT blocks "$T/guest.bin"
    fi
    rm -rf "$T"
    exit 0
fi

OUT=${1:?usage: build.sh OUT [FORWARDERS64] | test [NTDLL32]}
# the 64-bit forwarders of the image that SysArm32 has no 32-bit counterpart of (gdi32, shlwapi and user32 are there)
FORWARDERS="advapi32 comctl32 comdlg32 kernel32 ole32 psapi secur32 setupapi shell32 tdh version winmm wtsapi32 xinput1_4"
mkdir -p "$OUT/forwarders"
B=$(mktemp -d)
trap 'rm -rf "$B"' EXIT

# the backend: ARM64, ntdll + wow64 only
llvm-dlltool -m arm64 -d "$ROOT/backend/ntdll.def" -l "$B/ntdll64.lib"
llvm-dlltool -m arm64 -d "$ROOT/backend/wow64.def" -l "$B/wow64.lib"
F64="--target=aarch64-pc-windows-msvc -O2 -ffreestanding -fms-extensions -fno-stack-protector -fno-math-errno -ffp-contract=off -frounding-math
     -fno-builtin -fasynchronous-unwind-tables -Wall -Wno-unused-function -D_ARM64_ -DARM32_MEMBASE_ZERO -I$ROOT/core
     ${ARM32_NO_BLOCKS:+-DARM32_NO_BLOCKS}"
objs=""
for f in $CORE "$ROOT/backend/btcpu.c" "$ROOT/backend/crt.c"; do
    o="$B/$(basename "${f%.c}").obj"; clang $F64 -c "$f" -o "$o"; objs="$objs $o"
done
lld-link /dll /nodefaultlib /machine:arm64 /subsystem:windows /entry:DllMain /def:"$ROOT/backend/wowarmsw.def" \
    /out:"$OUT/wowarmsw.dll" $objs "$B/ntdll64.lib" "$B/wow64.lib" /noimplib

# the guest side: ARM32 (Thumb-2), ntdll only
llvm-dlltool -m arm -d "$ROOT/guest/ntdll32.def" -l "$B/ntdll32.lib"
F32="--target=thumbv7-pc-windows-msvc -O2 -ffreestanding -fms-extensions -fno-stack-protector -fno-builtin -Wall"
if [ -n "$2" ]; then
    for n in $FORWARDERS; do python3 -I "$ROOT/guest/gen-forwarder.py" "$2/$n.dll" "$ROOT/guest/$n.def"; done
fi
clang $F32 -c "$ROOT/guest/forwarder.c" -o "$B/forwarder.obj"
for n in $FORWARDERS; do
    lld-link /dll /nodefaultlib /machine:arm /subsystem:windows /entry:DllMain /def:"$ROOT/guest/$n.def" \
        /out:"$OUT/forwarders/$n.dll" "$B/forwarder.obj" "$B/ntdll32.lib" /noimplib
    python3 -I "$ROOT/guest/fix-forwards.py" "$OUT/forwarders/$n.dll" "$OUT/forwarders/$n.dll"
done
clang $F32 -c "$ROOT/guest/a32hello.c" -o "$B/a32hello.obj"
clang $F32 -c "$ROOT/guest/rtdiv.c" -o "$B/rtdiv.obj"
lld-link /nodefaultlib /machine:arm /subsystem:windows /entry:a32_main /dynamicbase /out:"$OUT/a32hello.exe" \
    "$B/a32hello.obj" "$B/rtdiv.obj" "$B/ntdll32.lib"
# a32bench.exe: speed measurement, pushed by hand (not in the package)
clang $F32 -c "$ROOT/guest/a32bench.c" -o "$B/a32bench.obj"
lld-link /nodefaultlib /machine:arm /subsystem:windows /entry:a32_main /dynamicbase /out:"$OUT/a32bench.exe" \
    "$B/a32bench.obj" "$B/rtdiv.obj" "$B/ntdll32.lib"
ls -la "$OUT" "$OUT/forwarders"

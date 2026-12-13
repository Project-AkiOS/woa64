#!/bin/bash
# Woa64Gpu host tests: Woa64Gpu.c compiled unmodified for the Linux host against kshim/ (a thin fake kernel), with
# AddressSanitizer and UndefinedBehaviorSanitizer, then run. Run in WSL: bash tests/run.sh (from anywhere).
# Prints one line per test and a summary; exits non-zero if a test fails (KNOWN tests document suspected driver bugs
# and do not fail the run). Nothing is written outside a temporary directory, which is removed.
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
FLAGS=(-std=gnu11 -g -O1 -fshort-wchar -fno-omit-frame-pointer -fsanitize=address,undefined
       -fno-sanitize-recover=undefined -I"$HERE/kshim"
       -Wall -Wno-multichar -Wno-unused-function -Wno-unused-variable -Wno-unused-but-set-variable
       -Wno-incompatible-pointer-types-discards-qualifiers -Wno-pointer-to-int-cast -Wno-int-to-pointer-cast)
${CC:-clang} "${FLAGS[@]}" -o "$T/gpu_test" "$HERE/gpu_test.c" "$HERE/kshim/kshim.c"
ASAN_OPTIONS=detect_leaks=1 "$T/gpu_test"

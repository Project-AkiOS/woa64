#!/bin/bash
# Host tests of Woa64Display (WSL: aarch64 cross gcc and qemu-aarch64). SPDX-License-Identifier: BSD-2-Clause-Patent
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
B=$(mktemp -d)
trap "rm -rf $B" EXIT
awk "/^static ULONG64 BlockHash/,/^}/" "$HERE/../Woa64Wddm.c" > "$B/extract.c"
awk "/^static VOID BandCopy/,/^}/" "$HERE/../Woa64Wddm.c" >> "$B/extract.c"
sed -i "s/(SSIZE_T)/(long long)/g" "$B/extract.c"
aarch64-linux-gnu-gcc -O2 -march=armv8-a+crc -Wall -Werror -I"$B" -o "$B/band_test" "$HERE/band_test.c"
qemu-aarch64 -L /usr/aarch64-linux-gnu "$B/band_test" | tail -3

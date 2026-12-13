#!/bin/bash
# Woa64GpuCompiler: re-vendor mesa/ from a Mesa checkout. For maintainers only; build.sh never runs this and the
# build needs neither Mesa nor Python.
#   bash vendor.sh MESA BUILD
# MESA is a Mesa checkout (the tag README.md names, or the one being moved to), BUILD a meson build directory of it
# configured as README.md says (needs meson, ninja, python3 with mako, pyyaml, packaging). The generated files are
# built in BUILD first (they are ninja targets). Then mesa/ is replaced by:
#   mesa/<path>            for every <path> in mesa-files.txt      (upstream sources, headers, docs/license.rst)
#   mesa/generated/<path>  for every <path> in mesa-generated.txt  (BUILD/<path>)
# and patches/*.patch are applied in mesa/ (patch -p1), in order. A file missing upstream stops the script: after a
# version change, fix the lists (README.md, "Re-vendoring") and run it again, then `bash build.sh test`.
set -e
ROOT=$(cd "$(dirname "$0")" && pwd)
MESA=$(cd "${1:?usage: vendor.sh MESA BUILD}" && pwd)
BUILD=$(cd "${2:?usage: vendor.sh MESA BUILD}" && pwd)

mapfile -t UP < <(grep -v '^#' "$ROOT/mesa-files.txt" | grep .)
mapfile -t GEN < <(grep -v '^#' "$ROOT/mesa-generated.txt" | grep .)

ninja -C "$BUILD" "${GEN[@]}"

rm -rf "$ROOT/mesa"
for p in "${UP[@]}"; do
    install -D -m 644 "$MESA/$p" "$ROOT/mesa/$p"
done
for p in "${GEN[@]}"; do
    install -D -m 644 "$BUILD/$p" "$ROOT/mesa/generated/$p"
done
for p in "$ROOT"/patches/*.patch; do
    (cd "$ROOT/mesa" && patch -p1 --no-backup-if-mismatch -s < "$p")
done

echo "vendored ${#UP[@]} upstream and ${#GEN[@]} generated files from:"
git -C "$MESA" describe --tags --always 2>/dev/null || true
git -C "$MESA" rev-parse HEAD 2>/dev/null || true

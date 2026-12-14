#!/bin/bash
# Assembles a PortMaster folder from an aarch64 build:
#   tools/portmaster/package.sh <build-dir> <out-dir> [language]
# The result holds your recompiled binary, which is derived from the game's
# code: keep it for your own devices and never redistribute it.
set -euo pipefail

SRC=$(cd "$(dirname "$0")/../.." && pwd)
BUILD=${1:?usage: package.sh <build-dir> <out-dir> [language]}
OUT=${2:?usage: package.sh <build-dir> <out-dir> [language]}
LANGUAGE=${3:-en}

rm -rf "$OUT/ports"
mkdir -p "$OUT/ports"
cp -r "$SRC/tools/portmaster/port/." "$OUT/ports/"
llvm-strip -o "$OUT/ports/dq8/dq8" "$BUILD/src/runtime/dq8"
printf 'language=%s\n' "$LANGUAGE" > "$OUT/ports/dq8/dq8.conf"
mkdir -p "$OUT/ports/dq8/licenses"
cp "$SRC/LICENSE" "$OUT/ports/dq8/licenses/DQ8-Recompiled-LICENSE.txt"
cp "$SRC/thirdparty/PS2Recomp/LICENSE" "$OUT/ports/dq8/licenses/PS2Recomp-LICENSE.txt"
[ -f "$BUILD/_deps/raylib-src/LICENSE" ] && cp "$BUILD/_deps/raylib-src/LICENSE" "$OUT/ports/dq8/licenses/raylib-LICENSE.txt"
echo "PortMaster folder ready in $OUT/ports"

#!/bin/bash
# Assembles a PortMaster folder from an aarch64 build:
#   tools/portmaster/package.sh <build-dir> <out-dir> [language]
# DQ8_PACKAGE_NAME (optional) names the package in ports/dq8/VERSION, which
# the launchers show on screen and in the benchmark logs.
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
BUILD_ID=$(readelf -n "$BUILD/src/runtime/dq8" 2>/dev/null | sed -n 's/.*Build ID: *//p' | cut -c1-16)
COMMIT=$(git -C "$SRC" rev-parse --short HEAD 2>/dev/null || echo unknown)
printf '%s build %s (%s) %s\n' "${DQ8_PACKAGE_NAME:-dq8}" "${BUILD_ID:-unknown}" "$COMMIT" "$(date +%Y-%m-%d)" \
  > "$OUT/ports/dq8/VERSION"
mkdir -p "$OUT/ports/dq8/licenses"
cp "$SRC/LICENSE" "$OUT/ports/dq8/licenses/DQ8-Recompiled-LICENSE.txt"
cp "$SRC/thirdparty/PS2Recomp/LICENSE" "$OUT/ports/dq8/licenses/PS2Recomp-LICENSE.txt"
[ -f "$BUILD/_deps/raylib-src/LICENSE" ] && cp "$BUILD/_deps/raylib-src/LICENSE" "$OUT/ports/dq8/licenses/raylib-LICENSE.txt"
echo "PortMaster folder ready in $OUT/ports"

#!/bin/bash
# Builds a static SDL3 for the handhelds into the sysroot's /usr/local, for
# the GPU renderer build (dq8-gpu: SDL3 GPU on the device's Vulkan driver).
#   DQ8_SYSROOT=/path/to/sysroot tools/portmaster/build-sdl3.sh [tag]
# Then configure with
#   cmake --preset linux-arm64-portmaster -B build/arm64-gpu \
#     -DSDL2_DIR=$PWD/cmake/sdl3-as-sdl2 -DSDL3_DIR=$DQ8_SYSROOT/usr/local/lib/cmake/SDL3 ...
# Only libc and libm stay dynamic: SDL3 opens libdrm, libgbm, libvulkan,
# EGL and the sound libraries itself at run time, from the device.
set -e
: "${DQ8_SYSROOT:?set DQ8_SYSROOT to the aarch64 sysroot}"
TAG=${1:-release-3.4.22}
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
WORK=${SDL3_WORK:-/tmp/sdl3-build}
mkdir -p "$WORK"
[ -d "$WORK/src" ] || git clone --depth 1 -b "$TAG" https://github.com/libsdl-org/SDL.git "$WORK/src"
cmake -S "$WORK/src" -B "$WORK/arm" -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$ROOT/cmake/toolchains/linux-aarch64-clang.cmake" -DDQ8_SYSROOT="$DQ8_SYSROOT" \
  -DCMAKE_BUILD_TYPE=Release -DSDL_SHARED=OFF -DSDL_STATIC=ON -DSDL_TESTS=OFF -DSDL_EXAMPLES=OFF \
  -DSDL_X11=OFF -DSDL_WAYLAND=OFF -DSDL_UNIX_CONSOLE_BUILD=ON -DSDL_KMSDRM=ON -DSDL_VULKAN=ON -DSDL_OPENGLES=ON \
  -DSDL_PIPEWIRE=OFF -DSDL_PULSEAUDIO=ON -DSDL_ALSA=ON -DSDL_JACK=OFF -DSDL_SNDIO=OFF -DSDL_IBUS=OFF -DSDL_DBUS=OFF \
  -DCMAKE_POSITION_INDEPENDENT_CODE=ON -DCMAKE_INSTALL_PREFIX="$DQ8_SYSROOT/usr/local"
ninja -C "$WORK/arm" install

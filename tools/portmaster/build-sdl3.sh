#!/bin/bash
# Builds a static SDL3 for the handhelds into the sysroot's /usr/local, for
# the GPU renderer build (dq8-gpu: SDL3 GPU on the device's Vulkan driver).
#   DQ8_SYSROOT=/path/to/sysroot tools/portmaster/build-sdl3.sh [tag]
# Then configure with
#   cmake --preset linux-arm64-portmaster -B build/arm64-gpu \
#     -DSDL2_DIR=$PWD/cmake/sdl3-as-sdl2 -DSDL3_DIR=$DQ8_SYSROOT/usr/local/lib/cmake/SDL3 ...
# Only libc and libm stay dynamic: SDL3 opens libdrm, libgbm (if any), libvulkan,
# EGL and the sound libraries itself at run time, from the device.
set -e
: "${DQ8_SYSROOT:?set DQ8_SYSROOT to the aarch64 sysroot}"
TAG=${1:-release-3.4.22}
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
WORK=${SDL3_WORK:-/tmp/sdl3-build}
mkdir -p "$WORK"
[ -d "$WORK/src" ] || git clone --depth 1 -b "$TAG" https://github.com/libsdl-org/SDL.git "$WORK/src"
# The TrimUI's Knulli has no libgbm, so SDL's KMSDRM driver cannot start
# there. This patch lets the offscreen driver put its Vulkan surfaces on the
# screen through VK_KHR_display (SDL_VIDEO_DRIVER=offscreen with
# SDL_OFFSCREEN_VULKAN_DISPLAY=1).
# The same patch also sets the offscreen desktop size from
# SDL_OFFSCREEN_DISPLAY_MODE=WxH (the swapchain follows the window size) and,
# with SDL_VULKAN_WAIT_BEFORE_PRESENT=1, waits for a frame before presenting
# it (the PowerVR's display swapchain showed half-drawn frames).
# Applied to clean copies of the files it touches, so a newer version of the
# patch replaces an older one.
git -C "$WORK/src" checkout -- src/video/offscreen src/gpu/vulkan
patch -d "$WORK/src" -p1 < "$ROOT/tools/portmaster/sdl3-offscreen-vulkan-display.patch"
cmake -S "$WORK/src" -B "$WORK/arm" -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$ROOT/cmake/toolchains/linux-aarch64-clang.cmake" -DDQ8_SYSROOT="$DQ8_SYSROOT" \
  -DCMAKE_BUILD_TYPE=Release -DSDL_SHARED=OFF -DSDL_STATIC=ON -DSDL_TESTS=OFF -DSDL_EXAMPLES=OFF \
  -DSDL_X11=OFF -DSDL_WAYLAND=OFF -DSDL_UNIX_CONSOLE_BUILD=ON -DSDL_KMSDRM=ON -DSDL_VULKAN=ON -DSDL_OPENGLES=ON \
  -DSDL_PIPEWIRE=OFF -DSDL_PULSEAUDIO=ON -DSDL_ALSA=ON -DSDL_JACK=OFF -DSDL_SNDIO=OFF -DSDL_IBUS=OFF -DSDL_DBUS=OFF \
  -DCMAKE_POSITION_INDEPENDENT_CODE=ON -DCMAKE_INSTALL_PREFIX="$DQ8_SYSROOT/usr/local"
ninja -C "$WORK/arm" install

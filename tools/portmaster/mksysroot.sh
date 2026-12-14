#!/bin/bash
# Builds the aarch64 sysroot the PortMaster build cross-compiles against.
#
#   tools/portmaster/mksysroot.sh <sysroot-dir> [ffmpeg-source-dir]
#
# The sysroot is Ubuntu 22.04 (glibc 2.35), the base PortMaster recommends.
# Packages are only extracted, so no aarch64 code runs and no qemu is needed.
# Needs mmdebstrap, clang, lld and llvm-ar on the build machine.
#
# With an FFmpeg source tree (git clone --depth 1 --branch n7.1
# https://github.com/FFmpeg/FFmpeg), it also builds a static FFmpeg with only
# the MPEG-1/2 video decoder into <sysroot>/usr/local, so movies play without
# depending on whichever FFmpeg the handheld's firmware ships.
set -euo pipefail

SR=$(realpath -m "${1:?usage: mksysroot.sh <sysroot-dir> [ffmpeg-source-dir]}")
FFSRC=${2:-}

PACKAGES=libc6-dev,libstdc++-12-dev,libgcc-12-dev,linux-libc-dev,libsdl2-dev,libegl-dev,libgles-dev,libasound2-dev,libpulse-dev,libdrm-dev,libgbm-dev,zlib1g-dev,libudev-dev

if [ ! -d "$SR/usr/include" ]; then
    mmdebstrap --mode=unshare --architectures=arm64 --variant=extract \
        --include="$PACKAGES" jammy "$SR" \
        "deb http://ports.ubuntu.com/ubuntu-ports jammy main universe" \
        "deb http://ports.ubuntu.com/ubuntu-ports jammy-updates main universe"
fi

# Extraction can leave a development symlink (libm.so -> /lib/.../libm.so.6)
# as a small file holding the target path. Turn those back into relative
# links that resolve inside the sysroot.
find "$SR" -type f -size -200c -name '*.so*' -print0 |
while IFS= read -r -d '' f; do
    target=$(head -c 200 "$f")
    case "$target" in
        /*) if [ "$(wc -l < "$f")" -le 1 ] && [ -e "$SR$target" ]; then
                rm "$f"; ln -sr "$SR$target" "$f"
            fi;;
    esac
done

# SDL2's CMake config names /usr outright; point it into the sysroot.
sed -i 's#^set(prefix "/usr")#set(prefix "${CMAKE_SYSROOT}/usr")#' \
    "$SR/usr/lib/aarch64-linux-gnu/cmake/SDL2/sdl2-config.cmake"

if [ -n "$FFSRC" ]; then
    cd "$FFSRC"
    make distclean >/dev/null 2>&1 || true
    CC="clang --target=aarch64-linux-gnu --sysroot=$SR"
    ./configure --prefix=/usr/local --enable-cross-compile --arch=aarch64 --target-os=linux \
        --cc="$CC" --cxx="clang++ --target=aarch64-linux-gnu --sysroot=$SR" \
        --ld="$CC -fuse-ld=lld" --ar=llvm-ar --ranlib=llvm-ranlib --nm=llvm-nm --strip=llvm-strip \
        --pkg-config=false --disable-everything --disable-programs --disable-doc \
        --disable-network --disable-autodetect --enable-static --disable-shared --enable-pic \
        --enable-avcodec --enable-avformat --enable-avutil --enable-swscale --enable-swresample \
        --enable-decoder=mpeg2video,mpeg1video --enable-parser=mpegvideo
    make -j"$(nproc)"
    make install DESTDIR="$SR"
fi
echo "sysroot ready: $SR"

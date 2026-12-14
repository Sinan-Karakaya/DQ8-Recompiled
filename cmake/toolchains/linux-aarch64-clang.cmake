# Cross toolchain for aarch64 Linux handhelds (PortMaster) with the host clang.
#
# DQ8_SYSROOT names an aarch64 root filesystem holding the target's headers
# and libraries: glibc, libstdc++, SDL2 and EGL/GLES development files.
# PortMaster builds against Ubuntu 22.04 (glibc 2.35); tools/portmaster/
# mksysroot.sh extracts one without running any aarch64 code.
# Libraries built for the target, such as the static FFmpeg that script
# builds, go in the sysroot's /usr/local.

set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)

if(NOT DQ8_SYSROOT AND DEFINED ENV{DQ8_SYSROOT})
    set(DQ8_SYSROOT "$ENV{DQ8_SYSROOT}")
endif()
if(NOT DQ8_SYSROOT OR NOT EXISTS "${DQ8_SYSROOT}/usr/include")
    message(FATAL_ERROR "Set DQ8_SYSROOT to an aarch64 sysroot (see tools/portmaster/mksysroot.sh)")
endif()
# try_compile projects see only the variables listed here.
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES DQ8_SYSROOT)

set(CMAKE_SYSROOT "${DQ8_SYSROOT}")
set(CMAKE_C_COMPILER clang)
set(CMAKE_CXX_COMPILER clang++)
set(CMAKE_C_COMPILER_TARGET aarch64-linux-gnu)
set(CMAKE_CXX_COMPILER_TARGET aarch64-linux-gnu)
set(CMAKE_ASM_COMPILER_TARGET aarch64-linux-gnu)
set(CMAKE_AR llvm-ar CACHE FILEPATH "")
set(CMAKE_RANLIB llvm-ranlib CACHE FILEPATH "")
set(CMAKE_EXE_LINKER_FLAGS_INIT "-fuse-ld=lld")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "-fuse-ld=lld")

set(CMAKE_FIND_ROOT_PATH "${DQ8_SYSROOT}")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)

# pkg-config must not report the build machine's libraries.
set(ENV{PKG_CONFIG_LIBDIR}
    "${DQ8_SYSROOT}/usr/local/lib/pkgconfig:${DQ8_SYSROOT}/usr/lib/aarch64-linux-gnu/pkgconfig:${DQ8_SYSROOT}/usr/share/pkgconfig")
set(ENV{PKG_CONFIG_PATH} "")
set(ENV{PKG_CONFIG_SYSROOT_DIR} "${DQ8_SYSROOT}")

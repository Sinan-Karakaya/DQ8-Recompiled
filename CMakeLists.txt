# DQ8Recomp — native PC port of Dragon Quest 8 (PS2) via static recompilation.
# Licensed under GPL-3.0 (see LICENSE). No game code or assets are built into
# this tree; recompiled output is generated locally by setup.py into
# build/generated/ (gitignored) and linked against the runtime here.

cmake_minimum_required(VERSION 3.24)

# Respect explicit compiler choices; otherwise prefer clang for generated code.
if(NOT DEFINED CMAKE_C_COMPILER AND NOT DEFINED ENV{CC})
    find_program(DQ8_DEFAULT_CLANG clang)
    if(DQ8_DEFAULT_CLANG)
        set(CMAKE_C_COMPILER "${DQ8_DEFAULT_CLANG}" CACHE FILEPATH "C compiler")
    endif()
endif()
if(NOT DEFINED CMAKE_CXX_COMPILER AND NOT DEFINED ENV{CXX})
    find_program(DQ8_DEFAULT_CLANGXX clang++)
    if(DQ8_DEFAULT_CLANGXX)
        set(CMAKE_CXX_COMPILER "${DQ8_DEFAULT_CLANGXX}" CACHE FILEPATH "C++ compiler")
    endif()
endif()

# Version: `git describe` when available, otherwise a dev placeholder.
set(DQ8_VERSION "0.0.0-dev")
find_package(Git QUIET)
if(Git_FOUND)
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" -C "${CMAKE_CURRENT_SOURCE_DIR}"
                describe --tags --always --dirty
        OUTPUT_VARIABLE DQ8_GIT_DESCRIBE
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
        RESULT_VARIABLE DQ8_GIT_DESCRIBE_RESULT)
    if(DQ8_GIT_DESCRIBE_RESULT EQUAL 0 AND NOT DQ8_GIT_DESCRIBE STREQUAL "")
        set(DQ8_VERSION "${DQ8_GIT_DESCRIBE}")
    endif()
endif()

project(DQ8Recomp
    VERSION 0.0.0
    DESCRIPTION "Dragon Quest 8 static recompilation"
    LANGUAGES C CXX)

# Regeneration rewrites the corpus; ccache reuses unchanged function bodies.
# Not in a player's build, where the launcher turns this off, nor with cl: one
# found on PATH there left its precompiled header unreadable (C1852).
option(DQ8_COMPILER_CACHE "Compile through ccache or sccache when one is installed" ON)
if(DQ8_COMPILER_CACHE AND NOT MSVC)
    find_program(DQ8_CCACHE ccache)
    if(DQ8_CCACHE)
        message(STATUS "DQ8Recomp: using ccache at ${DQ8_CCACHE}")
        set(CMAKE_C_COMPILER_LAUNCHER "${DQ8_CCACHE}" CACHE STRING "C compiler launcher")
        set(CMAKE_CXX_COMPILER_LAUNCHER "${DQ8_CCACHE}" CACHE STRING "C++ compiler launcher")
    endif()
elseif(DQ8_CCACHE)
    # A build configured before still has it cached as the launcher.
    foreach(DQ8_LANG C CXX)
        if("$CACHE{CMAKE_${DQ8_LANG}_COMPILER_LAUNCHER}" STREQUAL "${DQ8_CCACHE}")
            unset(CMAKE_${DQ8_LANG}_COMPILER_LAUNCHER CACHE)
        endif()
    endforeach()
endif()
if(NOT DQ8_COMPILER_CACHE)
    # The runtime looks for sccache by itself.
    set(PS2X_ENABLE_SCCACHE OFF)
endif()

# After the block above, so that a ccache it takes out of an old build directory
# is not carried along.
include(cmake/Dq8MsvcEnglishOutput.cmake)
dq8_use_english_msvc_output()

# Apple's ar does not accept Ninja's @response files, which the 12k-file corpus
# needs as one archive. Without llvm-ar it is split into archives small enough
# to need none (src/runtime/CMakeLists.txt).
set(DQ8_SPLIT_GENERATED_ARCHIVE OFF)
if(APPLE AND DQ8_LINK_GENERATED)
    find_program(DQ8_LLVM_AR NAMES llvm-ar
        HINTS /opt/homebrew/opt/llvm/bin /usr/local/opt/llvm/bin)
    if(DQ8_LLVM_AR)
        set(CMAKE_AR "${DQ8_LLVM_AR}")
    else()
        set(DQ8_SPLIT_GENERATED_ARCHIVE ON)
        message(STATUS "DQ8Recomp: no llvm-ar; the generated corpus is archived in parts")
    endif()
endif()

message(STATUS "DQ8Recomp version: ${DQ8_VERSION}")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_C_STANDARD 17)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Debug CACHE STRING "Build type" FORCE)
endif()

option(DQ8_HOST_OPTIMIZATIONS
    "MSVC: tune for this machine (AVX2, fast math in the renderer, no stack cookies). The result needs a CPU with AVX2; do not distribute it."
    OFF)
option(DQ8_BUILD_PS2RECOMP
    "Build PS2Recomp tools/runtime; configure may fetch dependencies."
    OFF)

option(DQ8_LINK_GENERATED
    "Link the locally generated game corpus; enables DQ8_BUILD_PS2RECOMP."
    OFF)

set(DQ8_GENERATED_DIR "${CMAKE_CURRENT_SOURCE_DIR}/build/generated/SLUS_212.07"
    CACHE PATH "Directory of recompiled .cpp files produced by ps2_recomp.")
set(DQ8_VU_PROGRAMS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/build/generated/SLUS_212.07-vu1"
    CACHE PATH "VU1 programs setup.py rebuilt from the game's ELF, compiled into the runtime.")

set(DQ8_GENERATED_SIMD_FLAGS "")
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64|i.86)$")
    set(DQ8_GENERATED_SIMD_FLAGS "-msse4.1")
endif()
# Generated memory accesses alias across widths and guest arithmetic wraps.
# Its x86 intrinsics also require SSE4.1, independently of runtime target flags.
set(DQ8_GENERATED_OPTFLAGS "-O2 -g0 ${DQ8_GENERATED_SIMD_FLAGS} -fno-strict-aliasing -fwrapv" CACHE STRING
    "Space-separated corpus flags; retain aliasing, wraparound, and required SIMD flags.")
if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
    # cl knows none of those flags but -O2, and warned about the others for
    # every file. Without /Zc:inline it also keeps, in each of the 12k
    # objects, every inline function and variable of the runtime and STL
    # headers they include, used or not, which lib.exe then has to archive.
    set(DQ8_GENERATED_OPTFLAGS "/O2 /Zc:inline")
    if(DQ8_HOST_OPTIMIZATIONS)
        # No stack cookies in the 12k generated functions, and VEX encodings.
        string(APPEND DQ8_GENERATED_OPTFLAGS " /GS- /arch:AVX2")
    endif()
endif()

if(DQ8_LINK_GENERATED AND NOT DQ8_BUILD_PS2RECOMP)
    message(STATUS "DQ8_LINK_GENERATED=ON: forcing DQ8_BUILD_PS2RECOMP=ON")
    set(DQ8_BUILD_PS2RECOMP ON CACHE BOOL
        "Build the PS2Recomp submodule (forced on by DQ8_LINK_GENERATED)." FORCE)
endif()

# SIMDe supplies the generated x86 intrinsic operations on ARM64 hosts.
add_library(dq8_simde INTERFACE)
include(cmake/Dq8HostSimd.cmake)
target_include_directories(dq8_simde SYSTEM INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/simde")

if(DQ8_BUILD_PS2RECOMP)
    message(STATUS
        "DQ8_BUILD_PS2RECOMP=ON: see https://github.com/Sinan-Karakaya/DQ8-Recompiled/wiki/Building for host dependencies.")
    # The game does not need the standalone studio GUI or upstream test runner.
    set(PS2X_BUILD_STUDIO OFF CACHE BOOL "DQ8Recomp: studio GUI not required" FORCE)
    set(PS2X_BUILD_TEST OFF CACHE BOOL "DQ8Recomp: upstream tests not required" FORCE)
    if(DQ8_LINK_GENERATED)
        # setup.py runs the recompiler separately before this runtime build.
        set(PS2X_BUILD_RECOMP OFF CACHE BOOL
            "DQ8Recomp: use the standalone ps2_recomp binary" FORCE)
        set(PS2X_BUILD_ANALYZER OFF CACHE BOOL
            "DQ8Recomp: use the standalone ps2_analyzer binary" FORCE)
        set(PS2X_BUILD_RUNTIME ON CACHE BOOL
            "DQ8Recomp: need the ps2_runtime target to link dq8" FORCE)
        # The game decrypts MVI streams; FFmpeg decodes them. Without these
        # optional libraries the game still builds, and shows garbage for movies.
        find_package(PkgConfig QUIET)
        set(DQ8_HAVE_FFMPEG OFF)
        if(WIN32)
            # The runtime downloads its own prebuilt FFmpeg on Windows and the
            # launcher's payload carries none, so pkg-config never finds one
            # there. Probing turned movie decode off for every Windows build.
            set(DQ8_HAVE_FFMPEG ON)
        elseif(PKG_CONFIG_FOUND)
            pkg_check_modules(DQ8_FFMPEG_PROBE QUIET
                libavcodec libavformat libavutil libswresample libswscale)
            if(DQ8_FFMPEG_PROBE_FOUND)
                set(DQ8_HAVE_FFMPEG ON)
            endif()
        endif()
        if(WIN32)
            message(STATUS "DQ8Recomp: FFmpeg comes from the runtime's prebuilt download; MPEG video decode enabled")
        elseif(DQ8_HAVE_FFMPEG)
            message(STATUS "DQ8Recomp: FFmpeg found (libavcodec ${DQ8_FFMPEG_PROBE_libavcodec_VERSION}); MPEG video decode enabled")
        else()
            message(STATUS "DQ8Recomp: FFmpeg not found; movies will show garbage. "
                           "Install ffmpeg-devel (or ffmpeg-free-devel) to play them.")
        endif()
        set(PS2X_ENABLE_FFMPEG ${DQ8_HAVE_FFMPEG} CACHE BOOL
            "DQ8Recomp: FFmpeg-backed MPEG decode, enabled when the libs are present" FORCE)
        set(PS2X_ENABLE_DEBUG_UI OFF CACHE BOOL
            "DQ8Recomp: skip imgui/rlImGui, not needed to link ps2_runtime" FORCE)
        # Declared here first so the runtime's own declaration of it, under an
        # older CMake policy, keeps the directory appended below.
        set(PS2X_VU_PROGRAM_PROFILES "" CACHE STRING
            "Local VU1 program profile directories to compile; never distributed")
        if(EXISTS "${DQ8_VU_PROGRAMS_DIR}/entries.txt")
            list(APPEND PS2X_VU_PROGRAM_PROFILES "${DQ8_VU_PROGRAMS_DIR}")
        else()
            message(STATUS "DQ8Recomp: no VU1 programs in ${DQ8_VU_PROGRAMS_DIR}; "
                           "run setup.py recompile, then configure again, to compile them.")
        endif()
    endif()
    if(DQ8_HOST_OPTIMIZATIONS)
        # AVX2 for the runtime and the VU programs, and no unhandled-RPC
        # logging in the hot path. Plain variables, so the cache keeps the
        # defaults and turning the option off undoes this.
        set(PS2X_ENABLE_AVX2 ON)
        set(PS2X_ENABLE_IOP_RPC_TRACE OFF)
    endif()
    add_subdirectory(thirdparty/PS2Recomp)

    if(DQ8_LINK_GENERATED AND TARGET ps2_runtime)
        # Keep --trace-printf available even when the compiler omits _DEBUG.
        target_compile_definitions(ps2_runtime PRIVATE RUNTIME_DECI2CALL)
    endif()
    if(MSVC AND TARGET ps2_runtime)
        # The runtime asks for whole-program optimization: /GL objects hold no
        # machine code, and link.exe compiles all of them at once, the VU1
        # programs' 350 MB among them. Linking the game took hours and 16 GB
        # that way, for code the translated game, most of the executable,
        # never got optimized with anyway.
        set_property(TARGET ps2_runtime PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE OFF)
        get_target_property(DQ8_RUNTIME_OPTIONS ps2_runtime COMPILE_OPTIONS)
        list(REMOVE_ITEM DQ8_RUNTIME_OPTIONS /GL)
        set_property(TARGET ps2_runtime PROPERTY COMPILE_OPTIONS "${DQ8_RUNTIME_OPTIONS}")
    endif()
endif()

add_subdirectory(src)
add_subdirectory(tools/runtime EXCLUDE_FROM_ALL)

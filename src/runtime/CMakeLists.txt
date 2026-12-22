# DQ8_LINK_GENERATED links the translated game corpus and PS2 runtime.

add_executable(dq8
    main.cpp
    disc_extract.cpp
)

# The ELF, the disc image, saves and settings are opened by narrow paths.
include("${CMAKE_SOURCE_DIR}/cmake/Dq8Utf8CodePage.cmake")
dq8_use_utf8_code_page(dq8)
include("${CMAKE_SOURCE_DIR}/cmake/Dq8Icon.cmake")
dq8_add_icon(dq8)

target_compile_definitions(dq8 PRIVATE DQ8_VERSION="${DQ8_VERSION}")

# Overlays require separately translated corpora, so linking is opt-in.
option(DQ8_LINK_OVERLAYS
    "Link the six translated MWo3 overlays; requires DQ8_LINK_GENERATED=ON"
    OFF)

if(DQ8_LINK_GENERATED)
    target_sources(dq8 PRIVATE screen_size.cpp shadows.cpp vu_bounds.cpp perf_monitor.cpp game_config.cpp game_menu.cpp)
    # The menu's font, Dear ImGui's Roboto Medium (Apache 2.0), compiled in.
    # Without the submodule the menu uses raylib's own.
    set(DQ8_MENU_FONT "${CMAKE_SOURCE_DIR}/thirdparty/imgui/misc/fonts/Roboto-Medium.ttf")
    if(EXISTS "${DQ8_MENU_FONT}")
        set(DQ8_MENU_FONT_SOURCE "${CMAKE_CURRENT_BINARY_DIR}/generated/game_menu_font.cpp")
        add_custom_command(
            OUTPUT "${DQ8_MENU_FONT_SOURCE}"
            COMMAND "${CMAKE_COMMAND}" "-DINPUT=${DQ8_MENU_FONT}" "-DOUTPUT=${DQ8_MENU_FONT_SOURCE}"
                    -DSYMBOL=kGameMenuFont -P "${CMAKE_SOURCE_DIR}/cmake/Dq8EmbedBinary.cmake"
            DEPENDS "${DQ8_MENU_FONT}" "${CMAKE_SOURCE_DIR}/cmake/Dq8EmbedBinary.cmake"
            COMMENT "Embedding the menu font"
            VERBATIM)
        target_sources(dq8 PRIVATE "${DQ8_MENU_FONT_SOURCE}")
        set_source_files_properties(game_menu.cpp PROPERTIES COMPILE_DEFINITIONS DQ8_MENU_FONT=1)
    endif()
    if(NOT TARGET ps2_runtime)
        message(FATAL_ERROR
            "DQ8_LINK_GENERATED=ON but the ps2_runtime target does not exist. "
            "Check that thirdparty/PS2Recomp/ps2xRuntime configured successfully "
            "and its platform dependencies are installed.")
    endif()

    file(GLOB DQ8_GENERATED_SOURCES CONFIGURE_DEPENDS
        "${DQ8_GENERATED_DIR}/*.cpp")

    list(LENGTH DQ8_GENERATED_SOURCES DQ8_GENERATED_SOURCE_COUNT)
    if(DQ8_GENERATED_SOURCE_COUNT EQUAL 0)
        message(FATAL_ERROR
            "DQ8_LINK_GENERATED=ON but no .cpp files were found under "
            "${DQ8_GENERATED_DIR}. Regenerate with: "
            "./build/ps2recomp-standalone/ps2xRecomp/ps2_recomp "
            "config/${DQ8_GAME_VERSION}/dq8.toml")
    endif()
    message(STATUS
        "dq8: linking ${DQ8_GENERATED_SOURCE_COUNT} generated translation "
        "units from ${DQ8_GENERATED_DIR}")

    # Isolate corpus optimization flags and rebuilds from the launcher. One
    # archive, or parts of 1,500 files whose ar command needs no response file
    # (top-level CMakeLists.txt); the first part owns the precompiled header.
    separate_arguments(DQ8_GENERATED_OPTFLAGS_LIST UNIX_COMMAND "${DQ8_GENERATED_OPTFLAGS}")
    set(DQ8_GENERATED_PART_SIZE ${DQ8_GENERATED_SOURCE_COUNT})
    if(DQ8_SPLIT_GENERATED_ARCHIVE)
        set(DQ8_GENERATED_PART_SIZE 1500)
    endif()
    set(DQ8_GENERATED_TARGETS)
    set(DQ8_GENERATED_PART_BEGIN 0)
    while(DQ8_GENERATED_PART_BEGIN LESS DQ8_GENERATED_SOURCE_COUNT)
        list(LENGTH DQ8_GENERATED_TARGETS DQ8_GENERATED_PART)
        set(DQ8_GENERATED_TARGET dq8_generated)
        if(DQ8_GENERATED_PART GREATER 0)
            set(DQ8_GENERATED_TARGET dq8_generated_${DQ8_GENERATED_PART})
        endif()
        list(SUBLIST DQ8_GENERATED_SOURCES ${DQ8_GENERATED_PART_BEGIN} ${DQ8_GENERATED_PART_SIZE}
             DQ8_GENERATED_PART_SOURCES)
        add_library(${DQ8_GENERATED_TARGET} STATIC ${DQ8_GENERATED_PART_SOURCES})
        target_link_libraries(${DQ8_GENERATED_TARGET} PRIVATE dq8_host_simd)
        target_include_directories(${DQ8_GENERATED_TARGET} PRIVATE
            "${DQ8_GENERATED_DIR}"
            "${CMAKE_SOURCE_DIR}/thirdparty/PS2Recomp/ps2xRuntime/include"
            "${CMAKE_SOURCE_DIR}/thirdparty/PS2Recomp/ps2xRuntime/include/runtime"
            "${CMAKE_SOURCE_DIR}/thirdparty/PS2Recomp/ps2xIOP/include"
            "${CMAKE_SOURCE_DIR}/thirdparty/PS2Recomp/ps2xRuntime/src/lib/Kernel"
        )
        target_compile_options(${DQ8_GENERATED_TARGET} PRIVATE ${DQ8_GENERATED_OPTFLAGS_LIST})
        if(DQ8_GENERATED_PART EQUAL 0)
            # Every function includes the same runtime and large generated declarations.
            target_precompile_headers(dq8_generated PRIVATE
                <ps2_runtime_macros.h> <ps2_runtime.h>
                <ps2_recompiled_functions.h> <ps2_recompiled_stubs.h>
                <ps2_syscalls.h> <ps2_stubs.h>)
        else()
            target_precompile_headers(${DQ8_GENERATED_TARGET} REUSE_FROM dq8_generated)
        endif()
        list(APPEND DQ8_GENERATED_TARGETS ${DQ8_GENERATED_TARGET})
        math(EXPR DQ8_GENERATED_PART_BEGIN "${DQ8_GENERATED_PART_BEGIN} + ${DQ8_GENERATED_PART_SIZE}")
    endwhile()

    # Prefer lld for the large generated corpus, with clang only: lld cannot
    # read the GCC LTO objects the runtime is archived as, and cl's link.exe
    # does not take the option.
    find_program(DQ8_LLD_PROGRAM ld.lld)
    if(DQ8_LLD_PROGRAM AND NOT APPLE AND NOT MSVC AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        message(STATUS "dq8: using lld (${DQ8_LLD_PROGRAM}) to link the generated corpus")
        target_link_options(dq8 PRIVATE -fuse-ld=lld)
    endif()

    # Linked last, after everything that calls into the runtime.
    set(DQ8_GAME_ARCHIVES ${DQ8_GENERATED_TARGETS} ps2_runtime)
    target_compile_definitions(dq8 PRIVATE DQ8_LINK_GENERATED=1)
    # main.cpp includes ps2_runtime.h, whose SIMD helpers need sse2neon on
    # ARM64. The SDL GPU backend brought this in; builds without SDL3 have none.
    target_link_libraries(dq8 PRIVATE dq8_host_simd)
    # gfx/gsdump/gs_backend_trace.h (header only): DQ8_GS_TRACE records the
    # software GS too, for offline replay with dq8-gs-trace-replay.
    target_include_directories(dq8 PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/..")
    # On Windows the runtime's FFmpeg is DLLs; the launcher starts dq8.exe from
    # this build folder, so they go beside it. Elsewhere this does nothing.
    ps2x_stage_ffmpeg_runtime_dlls(dq8)

    # The hardware GS backend, when SDL3 was found. Selected at runtime with
    # --gs=sdlgpu; without it dq8 still runs on the software rasteriser.
    if(TARGET dq8_gfx_sdlgpu)
        # The in-game menu (F1) draws over the same window.
        target_link_libraries(dq8 PRIVATE dq8_gfx_sdlgpu dq8_ui)
        target_compile_definitions(dq8 PRIVATE DQ8_HAS_SDLGPU=1)
        message(STATUS "dq8: SDL GPU backend available (--gs=sdlgpu)")
    else()
        message(STATUS "dq8: SDL GPU backend not built; --gs=sdlgpu unavailable")
    endif()

    if(DQ8_LINK_OVERLAYS)
        add_subdirectory(overlay)
        list(APPEND DQ8_GAME_ARCHIVES dq8_overlay ${DQ8_OVERLAY_LIBS})
        # main.cpp guards its dq8::overlay::install(runtime) call on this.
        target_compile_definitions(dq8 PRIVATE DQ8_LINK_OVERLAYS=1)
    endif()
    # The corpus and the runtime call into each other, and GNU ld reads each
    # archive once. ld64 and link.exe need no group, and CMake rejects RESCAN
    # for them.
    if(CMAKE_LINK_GROUP_USING_RESCAN_SUPPORTED)
        list(JOIN DQ8_GAME_ARCHIVES "," DQ8_GAME_ARCHIVES)
        target_link_libraries(dq8 PRIVATE "$<LINK_GROUP:RESCAN,${DQ8_GAME_ARCHIVES}>")
    else()
        target_link_libraries(dq8 PRIVATE ${DQ8_GAME_ARCHIVES})
    endif()
    # main.cpp includes ps2_recompiled_functions.h so it can name individual
    # recompiled functions -- --trace-printf redirects the stubbed debug-log
    # wrappers onto one of them.
    target_include_directories(dq8 PRIVATE "${DQ8_GENERATED_DIR}")
else()
    if(DQ8_LINK_OVERLAYS)
        message(FATAL_ERROR
            "DQ8_LINK_OVERLAYS=ON needs DQ8_LINK_GENERATED=ON: the overlay manager "
            "hooks a function (0x00100320) that lives in the main recompiled corpus.")
    endif()
    message(STATUS "dq8: DQ8_LINK_GENERATED=OFF -- building stub executable only")
endif()

if(APPLE AND DQ8_LINK_GENERATED)
    set(DQ8_MACOS_ELF "${CMAKE_SOURCE_DIR}/../Extracted_Usa/SLUS_212.07"
        CACHE FILEPATH "User-supplied ELF for the local macOS launcher")
    set(DQ8_MACOS_ISO "${CMAKE_SOURCE_DIR}/../DQ8_USA.iso"
        CACHE FILEPATH "User-supplied ISO for the local macOS launcher")
    set(DQ8_MACOS_BINARY "$<TARGET_FILE:dq8>")
    set(DQ8_MACOS_APP "${CMAKE_BINARY_DIR}/DQ8Recomp.app")
    configure_file("${CMAKE_SOURCE_DIR}/tools/macos/Info.plist"
        "${DQ8_MACOS_APP}/Contents/Info.plist" COPYONLY)
    configure_file("${CMAKE_SOURCE_DIR}/res/icon/dq8.icns"
        "${DQ8_MACOS_APP}/Contents/Resources/DQ8Recomp.icns" COPYONLY)
    configure_file("${CMAKE_SOURCE_DIR}/tools/macos/launch.sh.in"
        "${CMAKE_CURRENT_BINARY_DIR}/macos-launch.sh" @ONLY)
    file(GENERATE OUTPUT "${DQ8_MACOS_APP}/Contents/MacOS/DQ8Recomp"
        INPUT "${CMAKE_CURRENT_BINARY_DIR}/macos-launch.sh"
        FILE_PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE
                         GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
endif()

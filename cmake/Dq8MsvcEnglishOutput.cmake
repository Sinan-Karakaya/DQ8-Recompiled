# Ninja learns which headers a file includes from cl, by matching byte for byte
# the text in front of each /showIncludes line. A translated one ("Observação:
# incluindo arquivo:") is printed in the console's output code page, while CMake
# reads it in the input code page, so it matched only when configure and every
# build happened to agree. Otherwise no header was recorded, and changed ones
# were ignored. The English text is plain ASCII, the same in every console.
#
# Call after project() and before any target.

include_guard(GLOBAL)

macro(dq8_use_english_msvc_output)
    if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC" AND CMAKE_GENERATOR MATCHES "^Ninja")
        get_filename_component(DQ8_CL_DIR "${CMAKE_CXX_COMPILER}" DIRECTORY)
        file(GLOB DQ8_CL_LANGUAGES RELATIVE "${DQ8_CL_DIR}" "${DQ8_CL_DIR}/*/clui.dll")
        if("1033/clui.dll" IN_LIST DQ8_CL_LANGUAGES)
            # A build directory configured before has the translated one cached.
            set(CMAKE_CL_SHOWINCLUDES_PREFIX "Note: including file: ")
            # With another language installed, cl has to be told which to use.
            # Ninja has no per-rule environment, so each compile goes through
            # "cmake -E env".
            if(NOT DQ8_CL_LANGUAGES STREQUAL "1033/clui.dll")
                foreach(DQ8_LANG C CXX)
                    if(NOT "VSLANG=1033" IN_LIST CMAKE_${DQ8_LANG}_COMPILER_LAUNCHER)
                        list(PREPEND CMAKE_${DQ8_LANG}_COMPILER_LAUNCHER
                            "${CMAKE_COMMAND}" -E env VSLANG=1033)
                    endif()
                endforeach()
                # The runtime would put sccache in place of the launcher above.
                set(PS2X_ENABLE_SCCACHE OFF)
            endif()
        else()
            message(WARNING
                "DQ8Recomp: this compiler has no English messages, so Ninja may miss "
                "changed headers. Add the English language pack in the Visual Studio "
                "Installer, then configure again.")
        endif()
    endif()
endmacro()

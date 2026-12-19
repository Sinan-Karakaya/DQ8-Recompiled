# Pass -DSDL2_DIR=<this folder> -DSDL3_DIR=<SDL3's cmake folder> to build the
# whole program on SDL3 alone: raylib's PLATFORM=SDL asks for SDL2, and
# raylib 5.5's rcore_desktop_sdl.c builds against SDL3's headers, so it gets
# SDL3 here. One SDL in the process is what lets the SDL3 GPU renderer
# (--gs=sdlgpu) sit next to raylib (two SDLs would clash symbol for symbol).
# The handheld build (tools/portmaster/build-sdl3.sh) links SDL3 statically.
find_package(SDL3 CONFIG REQUIRED)
if(NOT TARGET SDL2::SDL2)
  add_library(SDL2::SDL2 INTERFACE IMPORTED)
  get_target_property(_dq8_sdl3_inc SDL3::Headers INTERFACE_INCLUDE_DIRECTORIES)
  set(_dq8_inc)
  foreach(dir IN LISTS _dq8_sdl3_inc)
    list(APPEND _dq8_inc "${dir}" "${dir}/SDL3")
  endforeach()
  set_target_properties(SDL2::SDL2 PROPERTIES INTERFACE_INCLUDE_DIRECTORIES "${_dq8_inc}")
  if(TARGET SDL3::SDL3-static)
    target_link_libraries(SDL2::SDL2 INTERFACE SDL3::SDL3-static)
  else()
    target_link_libraries(SDL2::SDL2 INTERFACE SDL3::SDL3)
  endif()
endif()
set(SDL2_FOUND TRUE)
set(SDL2_VERSION 2.99.0)

cmake_minimum_required(VERSION 3.20)
project(nun5_recomp_android C CXX)

# jni -> app -> android -> ps2-web-recomp
set(PS2_ROOT "${CMAKE_CURRENT_LIST_DIR}/../../..")

set(SDL2_DIR "${CMAKE_CURRENT_LIST_DIR}/../../../android/third_party/SDL2-2.30.11"
    CACHE PATH "SDL2 source tree with the Android project")

# Shared SDL2: SDLActivity loads libSDL2.so, then libmain.so.
set(SDL_SHARED ON CACHE BOOL "" FORCE)
set(SDL_STATIC OFF CACHE BOOL "" FORCE)
set(SDL_TEST OFF CACHE BOOL "" FORCE)
set(SDL2_DISABLE_INSTALL ON CACHE BOOL "" FORCE)

add_subdirectory("${SDL2_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/SDL2")
# NDK r27 emits 4 KB LOAD segments by default; 16 KB devices need this.
if(TARGET SDL2)
    target_link_options(SDL2 PRIVATE
        "-Wl,-z,max-page-size=16384"
        "-Wl,-z,common-page-size=16384")
endif()
add_subdirectory("${PS2_ROOT}" "${CMAKE_CURRENT_BINARY_DIR}/ps2")

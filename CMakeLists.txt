cmake_minimum_required(VERSION 3.20)
project(ps2-web-recomp C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(PS2_GENERATED "" CACHE PATH "Folder with the C++ generated for a game")

# Developer builds expose the debug menu (Select+Start), screenshot/tool
# shortcuts and the DEBUG settings section. Release builds (the default) do
# not compile them in at all.
option(PS2_DEV_BUILD "Build with developer/debug tools" OFF)
option(PS2_A64_RECOMP "Recompile the game to ARM64 on the device/runtime (no game-derived code in the APK)" OFF)

# The recompiled EE code is scalar integer/branch heavy; -march=native lets
# the compiler use the host's BMI/shift instructions and better scheduling.
# Set -DPS2_NO_NATIVE=ON for a portable binary.
set(PS2_MARCH_FLAG "")
if(NOT EMSCRIPTEN AND NOT ANDROID AND NOT PS2_NO_NATIVE)
    include(CheckCXXCompilerFlag)
    check_cxx_compiler_flag("-march=native" PS2_HAS_MARCH_NATIVE)
    if(PS2_HAS_MARCH_NATIVE)
        set(PS2_MARCH_FLAG -march=native)
    endif()
endif()

if(EMSCRIPTEN)
    add_compile_options(-msimd128 -mtail-call -fwasm-exceptions -sWASM_LEGACY_EXCEPTIONS=0 -pthread)
    add_link_options(-msimd128 -mtail-call -fwasm-exceptions -sWASM_LEGACY_EXCEPTIONS=0 -pthread)
endif()

if(NOT EMSCRIPTEN AND NOT ANDROID)
    add_executable(eerecomp
        recomp/main.cpp
        recomp/r5900.cpp
        recomp/elf.cpp
        recomp/analysis.cpp
        recomp/codegen.cpp
        recomp/snr2.cpp)
    target_compile_options(eerecomp PRIVATE -Wall -Wextra)

    add_executable(vujit_dump recomp/vujit_dump.cpp runtime/src/vu_jit.cpp)
    target_include_directories(vujit_dump PRIVATE runtime/include runtime/src)
    add_executable(vurecomp recomp/vurecomp.cpp recomp/vu_extract.cpp)
    target_include_directories(vurecomp PRIVATE runtime/include)
    target_compile_options(vurecomp PRIVATE -Wall -Wextra)
endif()

find_package(ZLIB REQUIRED)

add_library(ps2savecore STATIC runtime/src/ps2save.cpp)
target_include_directories(ps2savecore PUBLIC runtime/include)
target_link_libraries(ps2savecore PUBLIC ZLIB::ZLIB)
target_compile_options(ps2savecore PRIVATE -Wall -Wextra)
set_target_properties(ps2savecore PROPERTIES POSITION_INDEPENDENT_CODE ON)

if(NOT EMSCRIPTEN AND NOT ANDROID)
    add_executable(ps2save-import host/ps2save_import.cpp)
    target_link_libraries(ps2save-import PRIVATE ps2savecore)
    target_compile_options(ps2save-import PRIVATE -Wall -Wextra)
endif()

add_library(ps2runtime STATIC
    runtime/src/memory.cpp
    runtime/src/dispatch.cpp
    runtime/src/system.cpp
    runtime/src/kernel.cpp
    runtime/src/hw.cpp
    runtime/src/cop.cpp
    runtime/src/disc.cpp
    runtime/src/dmac.cpp
    runtime/src/vif.cpp
    runtime/src/vu_micro.cpp
    runtime/src/vu_arena.cpp
    runtime/src/vu_jit_web.cpp
    runtime/src/vu_recomp_a64.cpp
    runtime/src/ipu/ipu.cpp
    runtime/src/gs/gs.cpp
    runtime/src/gs/gsdx_ipc.cpp
    runtime/src/gs/gif.cpp
    runtime/src/gsdump.cpp
    runtime/src/gs/queue.cpp
    runtime/src/gs/raster.cpp
    runtime/src/iop/cpu.cpp
    runtime/src/iop/kernel.cpp
    runtime/src/iop/libs.cpp
    runtime/src/iop/hw.cpp
    runtime/src/iop/spu2.cpp
    runtime/src/iop/sio2.cpp
    runtime/src/iop/io.cpp
    runtime/src/iop/cdvd.cpp
    runtime/src/iop/sif.cpp
    runtime/src/iop/cdvdfsv.cpp
    runtime/src/menu/recomp_menu.cpp
    runtime/src/menu/game_settings.cpp
    runtime/src/menu/menu_overlay.cpp)
target_include_directories(ps2runtime PUBLIC runtime/include)
target_link_libraries(ps2runtime PUBLIC ZLIB::ZLIB)
target_include_directories(ps2runtime PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/menu" "${CMAKE_CURRENT_SOURCE_DIR}/runtime/src/menu" "${CMAKE_CURRENT_SOURCE_DIR}/runtime/src")
target_compile_options(ps2runtime PRIVATE -Wall -Wextra)
if(ANDROID)
    target_compile_options(ps2runtime PRIVATE -O3 -fomit-frame-pointer -fno-semantic-interposition -fvisibility=hidden -fno-stack-protector)
    # Release Android build: the guest-memory diagnostics (watchpoints/pose map)
    # add two loads and a branch to every inlined guest access. They are dev
    # hooks driven by env vars; regular Android play never enables them.
    target_compile_definitions(ps2runtime PUBLIC PS2_NO_MEM_HOOKS=1)
endif()

set(PS2_WGPU_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/wgpu-native" CACHE PATH "wgpu-native release folder")
if(NOT ANDROID AND (EMSCRIPTEN OR EXISTS "${PS2_WGPU_DIR}/lib/libwgpu_native.a" OR EXISTS "${PS2_WGPU_DIR}/lib/libwgpu_native.dll.a" OR EXISTS "${PS2_WGPU_DIR}/lib/libwgpu_native.so"))
    set(PS2_GS_WGSL "${CMAKE_BINARY_DIR}/gs_wgsl.cpp")
    add_custom_command(OUTPUT "${PS2_GS_WGSL}"
        COMMAND ${CMAKE_COMMAND} -DSRC=${CMAKE_CURRENT_SOURCE_DIR}/runtime/src/gs/gpu/gs.wgsl -DOUT=${PS2_GS_WGSL} -DNAME=kGsShader -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed.cmake
        DEPENDS runtime/src/gs/gpu/gs.wgsl cmake/embed.cmake)
    set(PS2_BLIT_WGSL "${CMAKE_BINARY_DIR}/blit_wgsl.cpp")
    add_custom_command(OUTPUT "${PS2_BLIT_WGSL}"
        COMMAND ${CMAKE_COMMAND} -DSRC=${CMAKE_CURRENT_SOURCE_DIR}/runtime/src/gs/gpu/blit.wgsl -DOUT=${PS2_BLIT_WGSL} -DNAME=kBlitShader -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed.cmake
        DEPENDS runtime/src/gs/gpu/blit.wgsl cmake/embed.cmake)
    set(PS2_HW_WGSL "${CMAKE_BINARY_DIR}/hw_wgsl.cpp")
    add_custom_command(OUTPUT "${PS2_HW_WGSL}"
        COMMAND ${CMAKE_COMMAND} -DSRC=${CMAKE_CURRENT_SOURCE_DIR}/runtime/src/gs/gpu/hw.wgsl -DOUT=${PS2_HW_WGSL} -DNAME=kHwShader -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed.cmake
        DEPENDS runtime/src/gs/gpu/hw.wgsl cmake/embed.cmake)
    target_sources(ps2runtime PRIVATE runtime/src/gs/gpu/gpu.cpp "${PS2_GS_WGSL}" "${PS2_BLIT_WGSL}" "${PS2_HW_WGSL}")
    target_compile_definitions(ps2runtime PUBLIC PS2_GPU)
    if(EMSCRIPTEN)
        target_compile_options(ps2runtime PUBLIC --use-port=emdawnwebgpu)
        target_link_options(ps2runtime PUBLIC --use-port=emdawnwebgpu)
    else()
        target_include_directories(ps2runtime PRIVATE "${PS2_WGPU_DIR}/include")
        if(ANDROID)
            # The Android release is a shared library; it is packaged into the
            # APK from app/src/main/jniLibs/arm64-v8a/libwgpu_native.so.
            add_library(wgpu_native SHARED IMPORTED)
            set_target_properties(wgpu_native PROPERTIES
                IMPORTED_LOCATION "${PS2_WGPU_DIR}/lib/libwgpu_native.so"
                IMPORTED_NO_SONAME TRUE)
            target_link_libraries(ps2runtime PUBLIC wgpu_native android log)
        elseif(WIN32)
            target_link_libraries(ps2runtime PUBLIC "${PS2_WGPU_DIR}/lib/libwgpu_native.dll.a"
                user32 gdi32 ole32 shell32 ws2_32 dxgi d3d12 bcrypt ntdll psapi)
        else()
            target_link_libraries(ps2runtime PUBLIC "${PS2_WGPU_DIR}/lib/libwgpu_native.a" dl pthread m)
        endif()
        if(APPLE)
            target_link_libraries(ps2runtime PUBLIC "-framework Metal" "-framework QuartzCore" "-framework Foundation" "-framework CoreFoundation" "-framework IOKit" "-framework IOSurface" objc)
        endif()
    endif()
endif()

if(ANDROID)
    # Android production uses the GPL GSdx Service for hardware rendering.
    # Compiling out the internal WebGPU compute GS removes libwgpu_native.so
    # from the APK and avoids its code/VRAM footprint in the main process.
    target_sources(ps2runtime PRIVATE runtime/src/gs/gpu/gpu_stub.cpp)
endif()

if(NOT (ANDROID AND PS2_A64_RECOMP))
    target_sources(ps2runtime PRIVATE
        runtime/src/vu_jit.cpp
        runtime/src/vu_jit_a64.cpp)
endif()

# ANCHOR_A64_VU_CMAKE
if(PS2_A64_RECOMP)
    if(PS2_GENERATED)
        message(FATAL_ERROR "PS2_A64_RECOMP cannot be combined with PS2_GENERATED (game-derived code in the APK)")
    endif()
    target_sources(ps2runtime PRIVATE
        recomp/r5900.cpp
        recomp/analysis.cpp
        recomp/elf.cpp
        recomp/snr2.cpp
        recomp/a64_codegen.cpp
        recomp/vu_extract.cpp
        runtime/src/jit/a64_runtime.cpp)
    target_include_directories(ps2runtime PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/recomp")
    target_compile_definitions(ps2runtime PUBLIC PS2_A64_RECOMP=1)
endif()

if(PS2_GENERATED)
    file(GLOB PS2_UNITS CONFIGURE_DEPENDS "${PS2_GENERATED}/*.cpp")
    add_library(ps2game STATIC ${PS2_UNITS})
    target_include_directories(ps2game PRIVATE "${PS2_GENERATED}")
    target_link_libraries(ps2game PUBLIC ps2runtime)
    target_compile_options(ps2game PRIVATE ${PS2_MARCH_FLAG} -Wno-unused-label -Wno-unused-variable)
    if(ANDROID)
        target_compile_options(ps2game PRIVATE -O3 -fomit-frame-pointer -fno-semantic-interposition -fvisibility=hidden -fno-stack-protector)
    endif()

    if(EMSCRIPTEN)
        set(PS2_WEB_ELF "" CACHE FILEPATH "Game executable preloaded as /game/core.elf")
        set(PS2_WEB_BOOT_FILE "" CACHE FILEPATH "Text file holding the argv[0] the game sees, preloaded as /game/boot.txt")
        set(PS2_WEB_PATCHES "" CACHE FILEPATH "Patch list the runtime writes into memory, preloaded as /game/patches.txt")
        add_executable(ps2web host/web.cpp)
        if(PS2_WEB_BOOT_FILE)
            target_link_options(ps2web PRIVATE "SHELL:--preload-file \"${PS2_WEB_BOOT_FILE}@/game/boot.txt\"")
        endif()
        if(PS2_WEB_PATCHES)
            target_link_options(ps2web PRIVATE "SHELL:--preload-file \"${PS2_WEB_PATCHES}@/game/patches.txt\"")
        endif()
        target_link_libraries(ps2web PRIVATE ps2game ps2runtime)
        target_link_options(ps2web PRIVATE --profiling-funcs -sJSPI -sALLOW_MEMORY_GROWTH=1 -sINITIAL_MEMORY=268435456 -sPTHREAD_POOL_SIZE=2 -sALLOW_TABLE_GROWTH=1 -lidbfs.js -sSTACK_SIZE=16777216 -sENVIRONMENT=web
            -sEXPORTED_FUNCTIONS=_main,_ps2web_pad,_ps2web_pad_connected,_ps2web_resize,_ps2web_gpu_ms,_ps2web_frames,_ps2web_primitives,_ps2web_audio_ring,_ps2web_audio_queued_ms,_ps2web_idle_ms,_ps2web_vu_interpreted
            -sEXPORTED_RUNTIME_METHODS=callMain,addRunDependency,removeRunDependency,HEAPU8,ENV
            --shell-file ${CMAKE_CURRENT_SOURCE_DIR}/web/shell.html --preload-file ${PS2_WEB_ELF}@/game/core.elf)
        set_target_properties(ps2web PROPERTIES SUFFIX ".html" LINK_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/web/shell.html)
        return()
    endif()

    if(NOT ANDROID)
    add_executable(ps2run host/main.cpp)
    target_link_libraries(ps2run PRIVATE ps2game ps2runtime)
    target_include_directories(ps2run PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/runtime/src")
    if(PS2_DEV_BUILD)
        target_compile_definitions(ps2run PRIVATE PS2_DEV_BUILD=1)
        message(STATUS "PS2 dev build: debug menu and tools enabled")
    endif()
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
        target_sources(ps2run PRIVATE host/profile.cpp)
        target_compile_definitions(ps2run PRIVATE PS2_PROFILE)
    endif()
    if(WIN32 AND SDL2_INCLUDE_DIR AND SDL2_LIBRARY)
        target_sources(ps2run PRIVATE host/window.cpp)
        target_compile_definitions(ps2run PRIVATE PS2_WINDOW SDL_MAIN_HANDLED)
        target_include_directories(ps2run PRIVATE "${SDL2_INCLUDE_DIR}")
        target_link_libraries(ps2run PRIVATE "${SDL2_LIBRARY}")
        add_custom_command(TARGET ps2run POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different "${PS2_WGPU_DIR}/lib/wgpu_native.dll" "$<TARGET_FILE_DIR:ps2run>")
        if(SDL2_DLL)
            add_custom_command(TARGET ps2run POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different "${SDL2_DLL}" "$<TARGET_FILE_DIR:ps2run>")
        endif()
        if(SDL3_DLL)
            add_custom_command(TARGET ps2run POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different "${SDL3_DLL}" "$<TARGET_FILE_DIR:ps2run>")
        endif()
    else()
        find_package(SDL2 QUIET)
        if(SDL2_FOUND AND NOT EMSCRIPTEN)
            target_sources(ps2run PRIVATE host/window.cpp)
            target_compile_definitions(ps2run PRIVATE PS2_WINDOW)
            target_link_libraries(ps2run PRIVATE SDL2::SDL2)
            if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
                find_package(PkgConfig QUIET)
                if(PkgConfig_FOUND)
                    pkg_check_modules(PIPEWIRE QUIET IMPORTED_TARGET libpipewire-0.3)
                    if(PIPEWIRE_FOUND)
                        target_compile_definitions(ps2run PRIVATE PS2_PIPEWIRE_AUDIO=1)
                        target_link_libraries(ps2run PRIVATE PkgConfig::PIPEWIRE)
                        message(STATUS "ps2run: PipeWire low-latency audio enabled")
                    endif()
                endif()
            endif()
        endif()
    endif()
    endif()
endif()

if(ANDROID)
    # Android: one shared library loaded by SDLActivity. It links the generic
    # runtime; with PS2_A64_RECOMP the game is compiled to ARM64 on device,
    # otherwise ps2game carries legacy precompiled code (local testing only).
    if(NOT TARGET SDL2::SDL2)
        message(FATAL_ERROR "SDL2::SDL2 is missing; add the SDL2 source subdirectory first")
    endif()
    add_library(main SHARED host/main.cpp host/window.cpp)
    target_include_directories(main PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/runtime/src")
    target_compile_definitions(main PRIVATE PS2_WINDOW)
    target_compile_options(main PRIVATE -Wall -Wextra -Wno-unused-parameter)
    if(TARGET ps2game)
        target_link_libraries(main PRIVATE ps2game ps2runtime SDL2::SDL2 android log aaudio)
    else()
        target_link_libraries(main PRIVATE ps2runtime SDL2::SDL2 android log aaudio)
    endif()
    target_link_options(main PRIVATE
        "-Wl,-z,max-page-size=16384"
        "-Wl,-z,common-page-size=16384"
        "-Wl,-Bsymbolic-functions")
    set_target_properties(main PROPERTIES OUTPUT_NAME "main")

    # Small JNI library with the PS2 save importer (.psu/.cbs/.max); loaded by
    # the launcher and game processes without loading libmain.so.
    add_library(ps2save SHARED host/ps2save_jni.cpp)
    target_link_libraries(ps2save PRIVATE ps2savecore)
    target_compile_options(ps2save PRIVATE -Wall -Wextra -Wno-unused-parameter)
    target_link_options(ps2save PRIVATE
        "-Wl,-z,max-page-size=16384"
        "-Wl,-z,common-page-size=16384"
        "-Wl,-Bsymbolic-functions")
    set_target_properties(ps2save PROPERTIES OUTPUT_NAME "ps2save")
endif()

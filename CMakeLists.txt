cmake_minimum_required(VERSION 3.22)
project(scarborough LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(PkgConfig REQUIRED)
pkg_check_modules(SDL3 REQUIRED IMPORTED_TARGET sdl3)
pkg_check_modules(VULKAN REQUIRED IMPORTED_TARGET vulkan)
pkg_check_modules(SHADERC REQUIRED IMPORTED_TARGET shaderc)
pkg_check_modules(FREETYPE REQUIRED IMPORTED_TARGET freetype2)
pkg_check_modules(PNG REQUIRED IMPORTED_TARGET libpng)
find_package(Threads REQUIRED)

# Patch-Only Native Linux Launcher (builds even before generated/sources.cmake is lifted)
add_executable(scarborough-launcher
    launcher/src/main.cpp
)
target_compile_options(scarborough-launcher PRIVATE
    -O2
    -Wall
    -Wextra
    -Wno-unused-parameter
)
target_link_libraries(scarborough-launcher PRIVATE
    PkgConfig::SDL3
    PkgConfig::FREETYPE
    PkgConfig::PNG
    Threads::Threads
)

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/generated/sources.cmake")
    include("${CMAKE_CURRENT_SOURCE_DIR}/generated/sources.cmake")

    # Recompiled Bayonetta 1 PC game code (separate static library for fast incremental runtime builds)
    add_library(scarborough_game STATIC ${SCARBOROUGH_GENERATED_SOURCES})
    target_include_directories(scarborough_game PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/runtime/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/generated"
    )
    target_compile_options(scarborough_game PRIVATE
        -O1
        -Wno-parentheses-equality
        -Wno-unused-label
        -Wno-unused-variable
    )

    # Native Linux runtime executable
    add_executable(scarborough
        runtime/src/main.cpp
        runtime/src/memory.cpp
        runtime/src/dispatch.cpp
        runtime/src/com.cpp
        runtime/src/win32/kernel32.cpp
        runtime/src/win32/user32.cpp
        runtime/src/win32/gdi32_imm_shell.cpp
        runtime/src/win32/crt_msvcr100.cpp
        runtime/src/win32/crt_msvcp100.cpp
        runtime/src/steam/steam_api.cpp
        runtime/src/input/input.cpp
        runtime/src/audio/xaudio2.cpp
        runtime/src/gfx/shader_sm3.cpp
        runtime/src/gfx/d3dx9.cpp
        runtime/src/gfx/d3d9.cpp
        runtime/src/mods/mods.cpp
    )
    target_include_directories(scarborough PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/runtime/include"
    )
    target_compile_options(scarborough PRIVATE
        -O2
        -Wall
        -Wextra
        -Wno-unused-parameter
    )
    target_link_libraries(scarborough PRIVATE
        scarborough_game
        PkgConfig::SDL3
        PkgConfig::VULKAN
        PkgConfig::SHADERC
        PkgConfig::FREETYPE
        Threads::Threads
    )
else()
    message(STATUS
        "generated/sources.cmake not found yet — building scarborough-launcher only.\n"
        "  Run ./build/scarborough-launcher to locate Bayonetta and build the native game binary.")
endif()

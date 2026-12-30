cmake_minimum_required(VERSION 3.22)
project(scarborough LANGUAGES CXX)
if(WIN32)
    enable_language(RC) # launcher/win32/scarborough.rc (MSVC's generators compile it without this, Ninja does not)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(SCARBOROUGH_CHECK_RUNTIME "Compile runtime library even before generated/sources.cmake exists (used for CI)" OFF)
# Release packaging (Linux): the runtime is prebuilt and linked against this game.so, and the player's PC builds the real
# one with `scarborough-recomp compile`. Takes precedence over generated/.
set(SCARBOROUGH_GAME_SO "" CACHE FILEPATH "Link scarborough against this game.so instead of the lifted code in generated/")
# Release packaging (Windows): the same split as SCARBOROUGH_GAME_SO, with game.dll loaded at start-up from beside
# scarborough.exe (runtime/src/game_host_win.cpp), since a DLL cannot import from the program that loads it.
option(SCARBOROUGH_GAME_DLL "Windows: build scarborough.exe to load build/game.dll instead of the lifted code in generated/" OFF)
set(SCARBOROUGH_SHADERC_PKG "shaderc" CACHE STRING "pkg-config module for shaderc (shaderc_combined links it statically)")

# The version the launcher shows. The release workflow passes the tag (v0.2.0 is shown as 0.2.0).
set(SCARBOROUGH_VERSION "dev" CACHE STRING "Version shown by the launcher")
string(REGEX REPLACE "^v" "" SCARBOROUGH_VERSION_SHOWN "${SCARBOROUGH_VERSION}")

find_package(Threads REQUIRED)

if(WIN32)
    find_package(SDL3 CONFIG REQUIRED)
    find_package(Freetype REQUIRED)
    find_package(PNG REQUIRED)
    find_package(Vulkan REQUIRED OPTIONAL_COMPONENTS shaderc_combined)

    set(SCARBOROUGH_SDL3_TARGET SDL3::SDL3)
    set(SCARBOROUGH_FREETYPE_TARGET Freetype::Freetype)
    set(SCARBOROUGH_PNG_TARGET PNG::PNG)
    set(SCARBOROUGH_VULKAN_TARGET Vulkan::Vulkan)

    # shaderc: prefer vcpkg unofficial-shaderc, fallback to LunarG Vulkan SDK shaderc_combined
    find_package(unofficial-shaderc CONFIG QUIET)
    if(TARGET unofficial::shaderc::shaderc)
        set(SCARBOROUGH_SHADERC_TARGET unofficial::shaderc::shaderc)
    elseif(TARGET Vulkan::shaderc_combined)
        set(SCARBOROUGH_SHADERC_TARGET Vulkan::shaderc_combined)
    else()
        find_library(SCARBOROUGH_SHADERC_LIB
            NAMES shaderc_combined shaderc_shared shaderc
            HINTS "$ENV{VULKAN_SDK}/Lib"
        )
        if(NOT SCARBOROUGH_SHADERC_LIB)
            message(FATAL_ERROR
                "Could not find shaderc library on Windows.\n"
                "Install via vcpkg (vcpkg.json manifest) or install the LunarG Vulkan SDK with shaderc.")
        endif()
        set(SCARBOROUGH_SHADERC_TARGET "${SCARBOROUGH_SHADERC_LIB}")
    endif()

    set(SCARBOROUGH_PLATFORM_LIBS advapi32)
    set(SCARBOROUGH_WIN32_RC "${CMAKE_CURRENT_SOURCE_DIR}/launcher/win32/scarborough.rc")
else()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(SDL3 REQUIRED IMPORTED_TARGET sdl3)
    pkg_check_modules(VULKAN REQUIRED IMPORTED_TARGET vulkan)
    pkg_check_modules(SHADERC REQUIRED IMPORTED_TARGET ${SCARBOROUGH_SHADERC_PKG})
    pkg_check_modules(FREETYPE REQUIRED IMPORTED_TARGET freetype2)
    pkg_check_modules(PNG REQUIRED IMPORTED_TARGET libpng)

    set(SCARBOROUGH_SDL3_TARGET PkgConfig::SDL3)
    set(SCARBOROUGH_FREETYPE_TARGET PkgConfig::FREETYPE)
    set(SCARBOROUGH_PNG_TARGET PkgConfig::PNG)
    set(SCARBOROUGH_VULKAN_TARGET PkgConfig::VULKAN)
    set(SCARBOROUGH_SHADERC_TARGET PkgConfig::SHADERC)
    set(SCARBOROUGH_PLATFORM_LIBS "")
    set(SCARBOROUGH_WIN32_RC "")
endif()

function(scarborough_apply_host_flags target)
    if(MINGW)
        # the toolchain's C++ runtime linked in (llvm-mingw's libc++ and libunwind): only SDL3.dll ships beside it
        target_link_options(${target} PRIVATE -static)
    endif()
    if(MSVC)
        target_compile_definitions(${target} PRIVATE
            _CRT_SECURE_NO_WARNINGS
            NOMINMAX
            WIN32_LEAN_AND_MEAN
        )
        target_compile_options(${target} PRIVATE
            /O2
            /W3
            /wd4100
            /wd4244
            /wd4267
            /wd4996
        )
    else()
        if(WIN32)
            target_compile_definitions(${target} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        endif()
        target_compile_options(${target} PRIVATE
            -O2
            -Wall
            -Wextra
            -Wno-unused-parameter
        )
    endif()
endfunction()

# Patch-Only Native Launcher (builds on Linux & Windows even before generated/sources.cmake is lifted)
add_executable(scarborough-launcher
    launcher/src/main.cpp
    ${SCARBOROUGH_WIN32_RC}
)
scarborough_apply_host_flags(scarborough-launcher)
target_include_directories(scarborough-launcher PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/runtime/include")
target_compile_definitions(scarborough-launcher PRIVATE SCARBOROUGH_VERSION="${SCARBOROUGH_VERSION_SHOWN}")
target_link_libraries(scarborough-launcher PRIVATE
    ${SCARBOROUGH_SDL3_TARGET}
    ${SCARBOROUGH_FREETYPE_TARGET}
    ${SCARBOROUGH_PNG_TARGET}
    ${SCARBOROUGH_PLATFORM_LIBS}
    Threads::Threads
)

set(SCARBOROUGH_RUNTIME_SOURCES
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
    runtime/src/mods/game_assets.cpp
    runtime/src/mods/mods.cpp
)

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/generated/sources.cmake" OR SCARBOROUGH_CHECK_RUNTIME OR SCARBOROUGH_GAME_SO OR SCARBOROUGH_GAME_DLL)
    add_library(scarborough_runtime OBJECT ${SCARBOROUGH_RUNTIME_SOURCES})
    target_include_directories(scarborough_runtime PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/runtime/include"
    )
    scarborough_apply_host_flags(scarborough_runtime)
    target_link_libraries(scarborough_runtime PUBLIC
        ${SCARBOROUGH_SDL3_TARGET}
        ${SCARBOROUGH_VULKAN_TARGET}
        ${SCARBOROUGH_SHADERC_TARGET}
        ${SCARBOROUGH_PLATFORM_LIBS}
        Threads::Threads
    )
endif()

if(SCARBOROUGH_GAME_DLL)
    if(NOT WIN32)
        message(FATAL_ERROR "SCARBOROUGH_GAME_DLL is for Windows; Linux uses SCARBOROUGH_GAME_SO")
    endif()
    add_executable(scarborough runtime/src/main.cpp runtime/src/game_host_win.cpp ${SCARBOROUGH_WIN32_RC})
    scarborough_apply_host_flags(scarborough)
    target_compile_definitions(scarborough PRIVATE SCARBOROUGH_GAME_DLL)
    target_link_libraries(scarborough PRIVATE scarborough_runtime)
elseif(SCARBOROUGH_GAME_SO)
    add_executable(scarborough runtime/src/main.cpp)
    scarborough_apply_host_flags(scarborough)
    # ENABLE_EXPORTS: game.so calls back into the runtime (dispatch_call, register_guest_function)
    set_target_properties(scarborough PROPERTIES ENABLE_EXPORTS ON BUILD_RPATH "\$ORIGIN")
    target_link_libraries(scarborough PRIVATE scarborough_runtime "${SCARBOROUGH_GAME_SO}")
elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/generated/sources.cmake")
    include("${CMAKE_CURRENT_SOURCE_DIR}/generated/sources.cmake")

    # Recompiled Bayonetta 1 PC game code (separate static library for fast incremental runtime builds)
    add_library(scarborough_game STATIC ${SCARBOROUGH_GENERATED_SOURCES})
    target_include_directories(scarborough_game PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/runtime/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/generated"
    )
    if(MSVC)
        target_compile_definitions(scarborough_game PRIVATE
            _CRT_SECURE_NO_WARNINGS
            NOMINMAX
            WIN32_LEAN_AND_MEAN
        )
        # /bigobj is required because each lifted shard exceeds COFF's default 65,535 section limit
        target_compile_options(scarborough_game PRIVATE
            /bigobj
            /O1
            /W0
        )
    else()
        if(WIN32)
            target_compile_definitions(scarborough_game PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
            target_compile_options(scarborough_game PRIVATE -Wa,-mbig-obj)
        endif()
        target_compile_options(scarborough_game PRIVATE
            -O1
            -Wno-parentheses-equality
            -Wno-unused-label
            -Wno-unused-variable
        )
    endif()

    # Native runtime executable (Linux & Windows x64)
    add_executable(scarborough
        runtime/src/main.cpp
        ${SCARBOROUGH_WIN32_RC}
    )
    scarborough_apply_host_flags(scarborough)
    target_link_libraries(scarborough PRIVATE
        scarborough_runtime
        scarborough_game
    )
else()
    if(SCARBOROUGH_CHECK_RUNTIME)
        add_executable(scarborough-runtime-check
            runtime/src/main.cpp
            runtime/src/game_stub.cpp
            ${SCARBOROUGH_WIN32_RC}
        )
        scarborough_apply_host_flags(scarborough-runtime-check)
        target_link_libraries(scarborough-runtime-check PRIVATE
            scarborough_runtime
        )
    endif()
    message(STATUS
        "generated/sources.cmake not found yet — building scarborough-launcher only.\n"
        "  Run scarborough-launcher to locate Bayonetta and build the native game binary.")
endif()

# otherwise Windows opens a console window beside the launcher and the game, and closing it kills them (#156)
foreach(target scarborough-launcher scarborough scarborough-runtime-check)
    if(TARGET ${target})
        set_target_properties(${target} PROPERTIES WIN32_EXECUTABLE ON)
        if(MSVC)
            # MSVC wants a WinMain for these unless it's told to start at main
            target_link_options(${target} PRIVATE /ENTRY:mainCRTStartup)
        endif()
    endif()
endforeach()

# the runtime names its version at the top of scarborough.log (runtime/src/main.cpp)
foreach(target scarborough scarborough-runtime-check)
    if(TARGET ${target})
        target_compile_definitions(${target} PRIVATE SCARBOROUGH_VERSION="${SCARBOROUGH_VERSION_SHOWN}")
    endif()
endforeach()

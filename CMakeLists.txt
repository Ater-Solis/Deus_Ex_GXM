cmake_minimum_required(VERSION 3.25)
project(deusex-vita LANGUAGES C CXX)

if(NOT VITA)
    message(FATAL_ERROR "This project targets PlayStation Vita. Configure with -DCMAKE_TOOLCHAIN_FILE=$ENV{VITASDK}/share/vita.toolchain.cmake")
endif()

include("$ENV{VITASDK}/share/vita.cmake" REQUIRED)

# Compiler configuration
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Choose the build type (Debug or Release)" FORCE)
endif()

# Enable ccache if available
find_program(CCACHE_PROGRAM ccache)
if(CCACHE_PROGRAM)
    set(CMAKE_C_COMPILER_LAUNCHER ${CCACHE_PROGRAM})
    set(CMAKE_CXX_COMPILER_LAUNCHER ${CCACHE_PROGRAM})
endif()

set(BUILD_SHARED_LIBS OFF)

# VitaSDK SDL2 & system libraries
add_library(SDL2::SDL2-static INTERFACE IMPORTED)
target_include_directories(SDL2::SDL2-static SYSTEM INTERFACE
    "$ENV{VITASDK}/arm-vita-eabi/include"
    "$ENV{VITASDK}/arm-vita-eabi/include/SDL2"
)
target_link_libraries(SDL2::SDL2-static INTERFACE
    SDL2
    SceGxm_stub SceDisplay_stub SceCtrl_stub SceAppMgr_stub SceAppUtil_stub
    SceAudio_stub SceAudioIn_stub SceSysmodule_stub SceIofilemgr_stub
    SceCommonDialog_stub SceTouch_stub SceHid_stub SceMotion_stub
    ScePower_stub SceProcessmgr_stub m
)

add_library(SDL2::SDL2main INTERFACE IMPORTED)
target_link_libraries(SDL2::SDL2main INTERFACE SDL2main)

# Native sceGxm backend
add_library(vita_gxm INTERFACE)
target_compile_definitions(vita_gxm INTERFACE DX_VITA_GXM)
target_link_libraries(vita_gxm INTERFACE
    SceGxm_stub SceDisplay_stub SceCommonDialog_stub SceKernelDmacMgr_stub
    SceAppMgr_stub mathneon
)

# miniaudio
add_library(miniaudio STATIC ${CMAKE_SOURCE_DIR}/vendor/miniaudio/miniaudio.c)
target_include_directories(miniaudio SYSTEM PUBLIC ${CMAKE_SOURCE_DIR}/vendor/miniaudio)
target_compile_definitions(miniaudio PUBLIC
    MA_NO_ENCODING MA_NO_GENERATION
    MA_NO_DEVICE_IO MA_NO_THREADING MA_NO_RUNTIME_LINKING
)
target_link_libraries(miniaudio PUBLIC m)

# stb_image
add_library(stb_image STATIC ${CMAKE_SOURCE_DIR}/vendor/stb/stb_image.c)
target_include_directories(stb_image SYSTEM PUBLIC ${CMAKE_SOURCE_DIR}/vendor/stb)

add_subdirectory(src)

cmake_minimum_required(VERSION 3.20)

# Standalone build for the capture -> area-downscale -> DComp canvas pipeline
# module. Mergeable into the host solution as-is (no globals, no window/desktop
# code in this module).
#
#   cmake -S src/pipeline -B build/pipeline -G "Visual Studio 17 2022" -A x64
#   cmake --build build/pipeline --config Release
project(wallpaper_pipeline LANGUAGES CXX)

if(NOT WIN32)
    message(FATAL_ERROR "wallpaper_pipeline is a Windows-only module (D3D11/WGC/DComp)")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)


# The module targets Windows 11 (26200.*) but keeps the public surface
# compatible with Windows 10 2004+; NTDDI_WIN11_GE is only needed so the SDK
# declares DCompositionWaitForCompositorClock / DCompositionCreateDevice3.
set(PIPELINE_WIN_DEFINITIONS
    UNICODE
    _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
    _WIN32_WINNT=0x0A00
    WINVER=0x0A00
    NTDDI_VERSION=0x0A000010
)

add_library(pipeline STATIC
    src/common.cpp
    src/d3d11_context.cpp
    src/wgc_capture.cpp
    src/area_downscale.cpp
    src/composition_canvas.cpp
)

target_include_directories(pipeline
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

target_compile_definitions(pipeline PUBLIC ${PIPELINE_WIN_DEFINITIONS})

if(MSVC)
    target_compile_options(pipeline PRIVATE /W4 /permissive- /EHsc /utf-8)
endif()

# windowsapp.lib: Windows Runtime (C++/WinRT) activation; d3d11/dxgi/dcomp/
# d3dcompiler: device, swapchain, DirectComposition, runtime HLSL compile.
target_link_libraries(pipeline
    PUBLIC
        d3d11
        dxgi
        dcomp
        d3dcompiler
        windowsapp
        ole32
        user32
)

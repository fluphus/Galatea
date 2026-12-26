cmake_minimum_required(VERSION 3.20)

# This directory is self-contained: it can be built standalone
# (cmake -S src/services -B out) or added with add_subdirectory() from the
# project root.  No external dependencies are required.
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(wallpaper_services LANGUAGES CXX)
endif()


add_library(wallpaper_services STATIC
    common/Json.cpp
    layout/LayoutMath.cpp
    layout/Scene.cpp
    power/PowerTypes.cpp
    power/OcclusionMath.cpp
    power/ForegroundClassifier.cpp
    power/PowerStateMachine.cpp
    audio/AudioPolicy.cpp
    audio/AudioSessionStore.cpp
    config/Config.cpp
)
add_library(wallpaper_services::wallpaper_services ALIAS wallpaper_services)

target_include_directories(wallpaper_services
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}"
)
target_compile_features(wallpaper_services PUBLIC cxx_std_20)
set_target_properties(wallpaper_services PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)

if(WIN32)
    # Win32/COM-only modules: read-only power detection + WASAPI session control.
    target_sources(wallpaper_services PRIVATE
        power/PowerStateDetector.cpp
        audio/AudioSessionController.cpp
    )
    target_compile_definitions(wallpaper_services PUBLIC
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        UNICODE
        _UNICODE
    )
    target_link_libraries(wallpaper_services PUBLIC
        user32      # RegisterPowerSettingNotification, SetWinEventHook, window queries
        dwmapi      # DwmGetWindowAttribute (extended frame bounds, cloaked)
        shell32     # SHQueryUserNotificationState, SHGetKnownFolderPath
        wtsapi32    # WTSRegisterSessionNotification
        ole32       # CoCreateInstance/CoInitializeEx
        oleaut32
        uuid        # power setting GUID symbols
        mmdevapi    # IMMDeviceEnumerator / IAudioSessionManager2
    )
endif()

if(MSVC)
    target_compile_options(wallpaper_services PRIVATE /W4 /permissive- /utf-8 /Zc:__cplusplus)
else()
    target_compile_options(wallpaper_services PRIVATE -Wall -Wextra)
endif()

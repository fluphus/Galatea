cmake_minimum_required(VERSION 3.25)

project(Galatea VERSION 0.6.13 LANGUAGES CXX)

if(NOT MSVC)
  message(FATAL_ERROR
    "Galatea targets MSVC (Win32 + D3D11 + DirectComposition). "
    "Use -G \"Visual Studio 17 2022\" -A x64.")
endif()

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  message(FATAL_ERROR "x64 only: configure with -A x64.")
endif()

# ---- Global options ---------------------------------------------------------
option(WLP_WARNINGS_AS_ERRORS "Treat MSVC warnings as errors" OFF)
option(WLP_STATIC_CRT "Link the MSVC CRT statically (/MT)" ON)
option(WLP_EMBED_MANIFEST "Embed the PerMonitorV2 manifest into wlp_host" ON)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Keep the local SDK path out of WinRT error metadata.
add_compile_definitions(WINRT_NO_SOURCE_LOCATION)

if(WLP_STATIC_CRT)
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
else()
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
endif()

# Win32 / DXGI / DComp headers expect these definitions.
set(WLP_WIN_DEFINITIONS
  UNICODE
  _UNICODE
  NOMINMAX
  WIN32_LEAN_AND_MEAN
  _WIN32_WINNT=0x0A00
  WINVER=0x0A00)

# ---- Shared MSVC options ----------------------------------------------------
function(wlp_apply_common_options target)
  target_compile_features(${target} PUBLIC cxx_std_20)
  target_compile_options(${target} PRIVATE
    /W4
    /permissive-
    /Zc:__cplusplus
    /utf-8
    /EHsc
    /external:anglebrackets
    /external:W0
    $<$<BOOL:${WLP_WARNINGS_AS_ERRORS}>:/WX>)
  set_target_properties(${target} PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF)
endfunction()

# ---- wlp_common -------------------------------------------------------------
set(WLP_COMMON_SOURCES
  src/common/error.cpp
  src/common/win32_util.cpp
  src/common/log.cpp
  src/common/ini_document.cpp
  src/common/config.cpp)

set(WLP_COMMON_HEADERS
  src/common/error.h
  src/common/format.h
  src/common/ini_document.h
  src/common/log.h
  src/common/config.h
  src/common/selftest.h
  src/common/win32_raii.h
  src/common/win32_util.h)

add_library(wlp_common STATIC ${WLP_COMMON_SOURCES} ${WLP_COMMON_HEADERS})
include(src/app/game_catalog.cmake)
wlp_game_catalog("${CMAKE_CURRENT_SOURCE_DIR}/src/app/supported-games.json"
                 "${CMAKE_CURRENT_BINARY_DIR}/generated/app/game_catalog.inc")
target_include_directories(wlp_common PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src"
                                            "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_compile_definitions(wlp_common PUBLIC ${WLP_WIN_DEFINITIONS})
# Static libs: link requirements must propagate to consumers.
target_link_libraries(wlp_common PUBLIC user32 gdi32 ole32 shell32)
wlp_apply_common_options(wlp_common)

# ---- wlp_desktop ------------------------------------------------------------
set(WLP_DESKTOP_SOURCES
  src/desktop/topology.cpp
  src/desktop/host_window.cpp
  src/desktop/compose_target.cpp
  src/desktop/desktop_host.cpp)

set(WLP_DESKTOP_HEADERS
  src/desktop/topology.h
  src/desktop/host_window.h
  src/desktop/compose_target.h
  src/desktop/desktop_host.h)

add_library(wlp_desktop STATIC ${WLP_DESKTOP_SOURCES} ${WLP_DESKTOP_HEADERS})
target_link_libraries(wlp_desktop PUBLIC
  wlp_common
  d3d11
  dxgi
  dcomp
  dwmapi
  shcore
  uuid
  wtsapi32)
wlp_apply_common_options(wlp_desktop)

# ---- wlp_selftest_lib (pure-CPU tests, shared by host + ctest) -------------
add_library(wlp_selftest_lib STATIC src/common/selftest.cpp src/common/selftest.h)
target_link_libraries(wlp_selftest_lib PUBLIC wlp_desktop)
wlp_apply_common_options(wlp_selftest_lib)

# Runtime modules
add_subdirectory(src/interaction)
add_subdirectory(src/pipeline)
add_subdirectory(src/services)
set(WLP_MODULE_TARGETS wlp_interaction pipeline wallpaper_services)

# The panel and both hosts share a single application mark.
function(wlp_brand target component)
  target_sources(${target} PRIVATE src/app/art/galatea.rc src/app/art/app_icon.h)
  target_include_directories(${target} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src/app/art")
  target_compile_definitions(${target} PRIVATE WLP_COMPONENT_${component}=1 WLP_VERSION_STRING="${PROJECT_VERSION}"
    WLP_MAJOR=${PROJECT_VERSION_MAJOR} WLP_MINOR=${PROJECT_VERSION_MINOR} WLP_PATCH=${PROJECT_VERSION_PATCH})
endfunction()

# ---- wlp_host (CLI executable) ---------------------------------------------
add_library(wlp_host_cli STATIC src/app/host_cli.cpp src/app/host_cli.h
  src/app/hotkey_spec.h src/app/layout_store.h src/app/admin_request.h
  src/app/managed_files.h src/app/host_tray.h)
target_link_libraries(wlp_host_cli PUBLIC wlp_common)
wlp_apply_common_options(wlp_host_cli)

add_executable(wlp_host src/app/main.cpp)
set_target_properties(wlp_host PROPERTIES OUTPUT_NAME GalateaHost)

wlp_brand(wlp_host HOST)
target_compile_definitions(wlp_host PRIVATE
  WLP_BUILD_CONFIG="$<CONFIG>")

if(WLP_EMBED_MANIFEST)
  target_link_options(wlp_host PRIVATE
    "/MANIFEST:EMBED"
    "/MANIFESTINPUT:${CMAKE_CURRENT_SOURCE_DIR}/src/app/wlp_host.manifest")
endif()

target_link_libraries(wlp_host PRIVATE wlp_host_cli wlp_desktop wlp_selftest_lib)
target_link_libraries(wlp_host PRIVATE ${WLP_MODULE_TARGETS})
wlp_apply_common_options(wlp_host)

# Admin variant: same executable, manifest requires elevation. Needed only for
# the actual host run against ACE/high-integrity games (window parking via UIPI).
if(WLP_EMBED_MANIFEST)
  add_executable(wlp_host_admin src/app/main.cpp)
  set_target_properties(wlp_host_admin PROPERTIES OUTPUT_NAME GalateaHostAdmin)
  wlp_brand(wlp_host_admin HOST_ADMIN)
  target_compile_definitions(wlp_host_admin PRIVATE
    WLP_BUILD_CONFIG="$<CONFIG>")
  target_link_options(wlp_host_admin PRIVATE
    "/MANIFEST:EMBED"
    "/MANIFESTUAC:level='requireAdministrator' uiAccess='false'"
    "/MANIFESTINPUT:${CMAKE_CURRENT_SOURCE_DIR}/src/app/wlp_host_admin.manifest")
  target_link_libraries(wlp_host_admin PRIVATE wlp_host_cli wlp_desktop wlp_selftest_lib)
  target_link_libraries(wlp_host_admin PRIVATE ${WLP_MODULE_TARGETS})
  wlp_apply_common_options(wlp_host_admin)
endif()

# ---- wlp_ui (native Win32 and Direct2D control panel) ---------------------------
add_library(wlp_game_discovery STATIC src/app/game_discovery.cpp src/app/game_discovery.h
  src/app/game_packs.cpp src/app/game_packs.h src/app/game_library.cpp src/app/game_library.h)
target_link_libraries(wlp_game_discovery PUBLIC wlp_common advapi32 uuid PRIVATE wallpaper_services version)
wlp_apply_common_options(wlp_game_discovery)

add_library(wlp_ui_scene STATIC src/app/ui_scene.cpp src/app/ui_scene.h
            src/app/ui_panel_layout.h src/app/ui_live_snapshot.h src/app/ui_map.h)
target_link_libraries(wlp_ui_scene PUBLIC wlp_common wlp_game_discovery d2d1 dwrite windowscodecs dwmapi)
wlp_apply_common_options(wlp_ui_scene)
function(wlp_panel target)
  target_sources(${target} PRIVATE src/app/art/panel.rc)
  wlp_brand(${target} PANEL)
  target_link_libraries(${target} PRIVATE wlp_ui_scene comctl32 shell32 ole32 uuid advapi32)
endfunction()
add_executable(wlp_ui WIN32 src/app/ui.cpp)
set_target_properties(wlp_ui PROPERTIES OUTPUT_NAME Galatea)
wlp_panel(wlp_ui)
target_link_libraries(wlp_ui PRIVATE ${WLP_MODULE_TARGETS})
if(WLP_EMBED_MANIFEST)
  target_link_options(wlp_ui PRIVATE
    "/MANIFEST:EMBED"
    "/MANIFESTINPUT:${CMAKE_CURRENT_SOURCE_DIR}/src/app/wlp_ui.manifest")
endif()
wlp_apply_common_options(wlp_ui)

set_property(DIRECTORY PROPERTY VS_STARTUP_PROJECT wlp_ui)

enable_testing()
add_test(NAME galatea_selftest COMMAND wlp_host selftest)
add_test(NAME galatea_version COMMAND wlp_host version)
set_tests_properties(galatea_version PROPERTIES PASS_REGULAR_EXPRESSION "${PROJECT_VERSION}")

install(TARGETS wlp_host wlp_ui RUNTIME DESTINATION . COMPONENT Runtime)
if(TARGET wlp_host_admin)
  install(TARGETS wlp_host_admin RUNTIME DESTINATION . COMPONENT Runtime)
  install(FILES tools/install-admin-task.ps1 DESTINATION tools COMPONENT Runtime)
endif()
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/generated/supported-games.json" README.md
        DESTINATION . COMPONENT Runtime)
install(DIRECTORY docs/ DESTINATION docs COMPONENT Runtime FILES_MATCHING PATTERN "*.md" PATTERN "*.json")

cmake_minimum_required(VERSION 3.25)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  project(WlpInteraction LANGUAGES CXX)
endif()

set(interaction_sources
    pointer_router.h pointer_router.cpp
    pointer_geometry.h pointer_geometry.cpp
    cursor_alignment.h cursor_alignment.cpp
    touchpad_gesture.h touchpad_gesture.cpp
    touchpad_input.h touchpad_input.cpp
    input_policy.h game_mouse.h popup_identity.h
    desktop_hit_test.h desktop_hit_test.cpp desktop_msaa.h icon_reader.h icon_reader.cpp)

function(configure_interaction target)
  target_compile_features(${target} PUBLIC cxx_std_20)
  target_compile_definitions(${target} PUBLIC UNICODE _UNICODE NOMINMAX
      WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00 WINVER=0x0A00)
  target_include_directories(${target} PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/..")
  target_link_libraries(
      ${target} PUBLIC user32 dwmapi gdi32 shcore ole32 oleaut32 oleacc uiautomationcore hid)
  if(COMMAND wlp_apply_common_options)
    wlp_apply_common_options(${target})
  elseif(MSVC)
    target_compile_options(${target} PRIVATE /W4 /permissive- /Zc:__cplusplus /utf-8 /EHsc)
  endif()
endfunction()

add_library(wlp_interaction STATIC ${interaction_sources})
configure_interaction(wlp_interaction)

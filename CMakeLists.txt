cmake_minimum_required(VERSION 3.25)
project(clipper LANGUAGES CXX RC)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
# Static CRT: the portable folder needs no VC++ redistributable.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

set(FFMPEG_DIR "${CMAKE_SOURCE_DIR}/third_party/ffmpeg" CACHE PATH "FFmpeg shared dev build")
if(NOT EXISTS "${FFMPEG_DIR}/include/libavcodec/avcodec.h")
  message(FATAL_ERROR "FFmpeg dev build not found in ${FFMPEG_DIR}")
endif()

add_library(core STATIC
  src/session.cpp
  src/window_info.cpp
  src/config.cpp
  src/clip_library.cpp
  src/game_detect.cpp
  src/converter.cpp
  src/capture_wgc.cpp
  src/capture_dda.cpp
  src/capture_switch.cpp
  src/encoder.cpp
  src/muxer.cpp
  src/locked_memory.cpp
  src/ring_buffer.cpp
  src/clip_saver.cpp
  src/hotkey.cpp
  src/audio_timeline.cpp
  src/audio_wasapi.cpp
  src/audio_track.cpp
  src/audio_mix.cpp)
target_compile_definitions(core PUBLIC UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
target_compile_options(core PUBLIC $<$<COMPILE_LANGUAGE:CXX>:/W4 /utf-8 /permissive- /EHsc>)
target_include_directories(core SYSTEM PUBLIC "${FFMPEG_DIR}/include")
target_link_directories(core PUBLIC "${FFMPEG_DIR}/lib")
target_link_libraries(core PUBLIC avcodec avformat avutil swresample d3d11 dxgi dwmapi windowsapp shell32 ole32
  user32 advapi32 version mmdevapi avrt)

# The app: lives in the tray, no console.
add_executable(clipper WIN32 src/tray.cpp src/chime.cpp src/clipper.rc)
target_link_libraries(clipper PRIVATE core gdi32 comctl32 winmm)

# The same recorder on a command line, for tests and diagnosis.
add_executable(clipper-cli src/main.cpp)
target_link_libraries(clipper-cli PRIVATE core)

file(GLOB FFMPEG_DLLS
  "${FFMPEG_DIR}/bin/avcodec-*.dll" "${FFMPEG_DIR}/bin/avformat-*.dll"
  "${FFMPEG_DIR}/bin/avutil-*.dll" "${FFMPEG_DIR}/bin/swresample-*.dll")
add_custom_command(TARGET clipper POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${FFMPEG_DLLS} $<TARGET_FILE_DIR:clipper>)

add_executable(fullscreen_window EXCLUDE_FROM_ALL tests/fullscreen_window.cpp)
target_compile_definitions(fullscreen_window PRIVATE UNICODE _UNICODE NOMINMAX)
target_compile_options(fullscreen_window PRIVATE /utf-8 /EHsc)
target_link_libraries(fullscreen_window PRIVATE d3d11 dxgi opengl32 gdi32 user32 windowsapp)

add_executable(flash_beep EXCLUDE_FROM_ALL tests/flash_beep.cpp)
target_compile_definitions(flash_beep PRIVATE UNICODE _UNICODE NOMINMAX)
target_compile_options(flash_beep PRIVATE /utf-8 /EHsc)
target_link_libraries(flash_beep PRIVATE d3d11 dxgi user32 ole32 windowsapp)

add_executable(swap_test EXCLUDE_FROM_ALL tests/swap_test.cpp src/audio_track.cpp src/audio_wasapi.cpp
  src/audio_timeline.cpp src/ring_buffer.cpp src/locked_memory.cpp)
target_compile_definitions(swap_test PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
target_compile_options(swap_test PRIVATE /W4 /utf-8 /permissive- /EHsc)
target_include_directories(swap_test SYSTEM PRIVATE "${FFMPEG_DIR}/include")
target_link_directories(swap_test PRIVATE "${FFMPEG_DIR}/lib")
target_link_libraries(swap_test PRIVATE avcodec avutil swresample user32 ole32 windowsapp mmdevapi avrt)

enable_testing()
add_executable(audio_test tests/audio_test.cpp src/audio_timeline.cpp)
target_compile_definitions(audio_test PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(audio_test PRIVATE /W4 /utf-8 /permissive- /EHsc)
target_include_directories(audio_test SYSTEM PRIVATE "${FFMPEG_DIR}/include")
target_link_directories(audio_test PRIVATE "${FFMPEG_DIR}/lib")
target_link_libraries(audio_test PRIVATE avcodec avutil swresample windowsapp)
add_test(NAME audio COMMAND audio_test)
add_executable(buffer_test tests/buffer_test.cpp src/ring_buffer.cpp src/locked_memory.cpp src/hotkey.cpp)
target_compile_definitions(buffer_test PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(buffer_test PRIVATE /W4 /utf-8 /permissive- /EHsc)
target_link_libraries(buffer_test PRIVATE user32)
add_test(NAME buffer COMMAND buffer_test)
add_executable(library_test tests/library_test.cpp)
target_link_libraries(library_test PRIVATE core)
add_test(NAME library COMMAND library_test)
add_executable(mix_test tests/mix_test.cpp)
target_link_libraries(mix_test PRIVATE core)
add_test(NAME mix COMMAND mix_test)

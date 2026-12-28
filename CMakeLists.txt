cmake_minimum_required(VERSION 3.25)
project(ClipsAndSnips LANGUAGES CXX RC)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
# Static CRT: the portable folder needs no VC++ redistributable.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
# /Zi: crash dumps need the PDB of the same build to show functions and lines.
set(CMAKE_MSVC_DEBUG_INFORMATION_FORMAT ProgramDatabase)

set(FFMPEG_DIR "${CMAKE_SOURCE_DIR}/third_party/ffmpeg" CACHE PATH "FFmpeg shared dev build")
if(NOT EXISTS "${FFMPEG_DIR}/include/libavcodec/avcodec.h")
  message(FATAL_ERROR "FFmpeg dev build not found in ${FFMPEG_DIR}")
endif()

set(IMGUI_DIR "${CMAKE_SOURCE_DIR}/third_party/imgui" CACHE PATH "Dear ImGui v1.93.1 source")
if(NOT EXISTS "${IMGUI_DIR}/imgui.h")
  message(FATAL_ERROR "Dear ImGui not found in ${IMGUI_DIR}. Get it with: "
    "git clone --depth 1 --branch v1.93.1 https://github.com/ocornut/imgui.git third_party/imgui")
endif()

# Shaders are compiled here, so the recorder needs no compiler at run time.
set(PF86 "ProgramFiles(x86)")
find_program(FXC fxc REQUIRED HINTS
  "$ENV{${PF86}}/Windows Kits/10/bin/${CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION}/x64"
  "$ENV{${PF86}}/Windows Kits/10/bin/${CMAKE_SYSTEM_VERSION}/x64")
set(SHADER_DIR "${CMAKE_BINARY_DIR}/shaders")
file(MAKE_DIRECTORY "${SHADER_DIR}")
foreach(entry vsFull psTonemap psPointer)
  string(SUBSTRING ${entry} 0 2 stage)
  add_custom_command(OUTPUT "${SHADER_DIR}/${entry}.h"
    COMMAND "${FXC}" /nologo /WX /O3 /T ${stage}_5_0 /E ${entry} /Fh "${SHADER_DIR}/${entry}.h" "${CMAKE_SOURCE_DIR}/src/shaders.hlsl"
    DEPENDS src/shaders.hlsl VERBATIM)
  list(APPEND SHADER_HEADERS "${SHADER_DIR}/${entry}.h")
endforeach()

add_library(core STATIC
  ${SHADER_HEADERS}
  src/displays.cpp
  src/pointer.cpp
  src/session.cpp
  src/window_info.cpp
  src/recorder_link.cpp
  src/app_icon.cpp
  src/config.cpp
  src/startup.cpp
  src/clip_library.cpp
  src/game_detect.cpp
  src/converter.cpp
  src/capture_wgc.cpp
  src/capture_dda.cpp
  src/capture_switch.cpp
  src/encoder.cpp
  src/ff_log.cpp
  src/muxer.cpp
  src/locked_memory.cpp
  src/ring_buffer.cpp
  src/clip_saver.cpp
  src/hotkey.cpp
  src/audio_timeline.cpp
  src/audio_wasapi.cpp
  src/audio_track.cpp
  src/audio_mix.cpp
  src/media_file.cpp
  src/exporter.cpp
  src/sized_export.cpp
  src/recycle.cpp)
target_compile_definitions(core PUBLIC UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
target_compile_options(core PUBLIC $<$<COMPILE_LANGUAGE:CXX>:/W4 /utf-8 /permissive- /EHsc>)
target_include_directories(core SYSTEM PUBLIC "${FFMPEG_DIR}/include")
target_include_directories(core PRIVATE "${SHADER_DIR}")
target_link_directories(core PUBLIC "${FFMPEG_DIR}/lib")
target_link_libraries(core PUBLIC avcodec avformat avutil swresample swscale d3d11 dxgi dwmapi windowsapp shell32 ole32
  user32 gdi32 advapi32 version mmdevapi avrt)

add_library(imgui STATIC
  "${IMGUI_DIR}/imgui.cpp" "${IMGUI_DIR}/imgui_draw.cpp" "${IMGUI_DIR}/imgui_tables.cpp" "${IMGUI_DIR}/imgui_widgets.cpp"
  "${IMGUI_DIR}/backends/imgui_impl_dx11.cpp" "${IMGUI_DIR}/backends/imgui_impl_win32.cpp")
target_compile_definitions(imgui PUBLIC UNICODE _UNICODE IMGUI_DISABLE_OBSOLETE_FUNCTIONS IMGUI_IMPL_WIN32_DISABLE_GAMEPAD)
target_include_directories(imgui SYSTEM PUBLIC "${IMGUI_DIR}")

# The app: lives in the tray, no console.
# With --browse it is the clip browser instead, as a separate process.
add_executable(ClipsAndSnips WIN32 src/tray.cpp src/crash_dump.cpp src/chime.cpp src/browser_ui.cpp src/browser_ui_helpers.cpp src/player.cpp src/thumbnails.cpp src/app.rc)
target_link_libraries(ClipsAndSnips PRIVATE core imgui winmm d3dcompiler delayimp)
# Only the browser compiles shaders; the recorder shouldn't carry the compiler.
target_link_options(ClipsAndSnips PRIVATE /DELAYLOAD:d3dcompiler_47.dll)
# Writes ClipsAndSnips.pdb next to the exe. The portable zip leaves it out.
target_link_options(ClipsAndSnips PRIVATE $<$<CONFIG:Release>:/DEBUG> $<$<CONFIG:Release>:/OPT:REF> $<$<CONFIG:Release>:/OPT:ICF>)

# The same recorder on a command line, for tests and diagnosis.
add_executable(ClipsAndSnips-cli src/main.cpp src/hw_test.cpp)
target_link_libraries(ClipsAndSnips-cli PRIVATE core)

file(GLOB FFMPEG_DLLS
  "${FFMPEG_DIR}/bin/avcodec-*.dll" "${FFMPEG_DIR}/bin/avformat-*.dll"
  "${FFMPEG_DIR}/bin/avutil-*.dll" "${FFMPEG_DIR}/bin/swresample-*.dll"
  "${FFMPEG_DIR}/bin/swscale-*.dll")
add_custom_command(TARGET ClipsAndSnips POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${FFMPEG_DLLS} $<TARGET_FILE_DIR:ClipsAndSnips>)

# FFmpeg builds name their license files differently (LICENSE, LICENSE.txt, COPYING.GPLv3).
file(GLOB FFMPEG_LICENSES LIST_DIRECTORIES false CONFIGURE_DEPENDS "${FFMPEG_DIR}/LICENSE*" "${FFMPEG_DIR}/COPYING*")
if(NOT FFMPEG_LICENSES)
  message(FATAL_ERROR "No LICENSE* or COPYING* file in ${FFMPEG_DIR}. The app can't be distributed without it.")
endif()
# A target of its own, not POST_BUILD: that only runs when the exe is linked again.
set(NOTICES_DIR "$<TARGET_FILE_DIR:ClipsAndSnips>")
add_custom_target(notices ALL
  COMMAND ${CMAKE_COMMAND} -E rm -rf "${NOTICES_DIR}/licenses"
  COMMAND ${CMAKE_COMMAND} -E make_directory "${NOTICES_DIR}/licenses/FFmpeg" "${NOTICES_DIR}/licenses/Dear ImGui"
  COMMAND ${CMAKE_COMMAND} -E copy "${CMAKE_SOURCE_DIR}/LICENSE" "${CMAKE_SOURCE_DIR}/README.txt" "${NOTICES_DIR}"
  COMMAND ${CMAKE_COMMAND} -E copy ${FFMPEG_LICENSES} "${NOTICES_DIR}/licenses/FFmpeg"
  COMMAND ${CMAKE_COMMAND} -E copy "${IMGUI_DIR}/LICENSE.txt" "${NOTICES_DIR}/licenses/Dear ImGui"
  VERBATIM)

# cmake --build build --config Release --target portable
set(PORTABLE_DIR "${CMAKE_BINARY_DIR}/portable")
add_custom_target(portable
  COMMAND ${CMAKE_COMMAND} -E rm -rf "${PORTABLE_DIR}"
  COMMAND ${CMAKE_COMMAND} -E make_directory "${PORTABLE_DIR}/ClipsAndSnips"
  COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:ClipsAndSnips> ${FFMPEG_DLLS} "${PORTABLE_DIR}/ClipsAndSnips"
  COMMAND ${CMAKE_COMMAND} -E copy "${NOTICES_DIR}/LICENSE" "${NOTICES_DIR}/README.txt" "${PORTABLE_DIR}/ClipsAndSnips"
  COMMAND ${CMAKE_COMMAND} -E copy_directory "${NOTICES_DIR}/licenses" "${PORTABLE_DIR}/ClipsAndSnips/licenses"
  COMMAND ${CMAKE_COMMAND} -E chdir "${PORTABLE_DIR}" ${CMAKE_COMMAND} -E tar cf ClipsAndSnips-portable.zip --format=zip ClipsAndSnips
  DEPENDS ClipsAndSnips notices VERBATIM)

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
add_executable(picture_test tests/picture_test.cpp)
target_link_libraries(picture_test PRIVATE core)
add_test(NAME picture COMMAND picture_test)
add_executable(export_test tests/export_test.cpp src/thumbnails.cpp)
target_link_libraries(export_test PRIVATE core)
add_test(NAME export COMMAND export_test)
add_executable(encoder_test tests/encoder_test.cpp)
target_link_libraries(encoder_test PRIVATE core)
add_test(NAME encoder COMMAND encoder_test)
add_executable(ui_helpers_test tests/ui_helpers_test.cpp src/browser_ui_helpers.cpp)
target_link_libraries(ui_helpers_test PRIVATE core)
foreach(part titles times storage tracks memory)
  add_test(NAME ui_${part} COMMAND ui_helpers_test ${part})
endforeach()
# Fails only if this PC can't record or export; warnings pass.
add_test(NAME hardware COMMAND ClipsAndSnips-cli --hw-test)
add_executable(player_test EXCLUDE_FROM_ALL tests/player_test.cpp src/player.cpp)
target_link_libraries(player_test PRIVATE core)

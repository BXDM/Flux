cmake_minimum_required(VERSION 3.20)
project(Flux VERSION 0.1.0 LANGUAGES CXX RC)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

include(cmake/ffmpeg.cmake)

add_executable(Flux WIN32
  src/main.cpp
  src/app.cpp
  src/script.cpp
  src/renderer.cpp
  src/trace.cpp
  src/media/source.cpp
  src/media/vdecoder.cpp
  src/media/audio_out.cpp
  src/media/player.cpp
  src/media/scrubber.cpp
  src/res/app.rc)
file(GLOB FLUX_RC_DEPS CONFIGURE_DEPENDS
  ${CMAKE_SOURCE_DIR}/src/res/app.manifest ${CMAKE_SOURCE_DIR}/src/res/*.ico)
set_source_files_properties(src/res/app.rc PROPERTIES OBJECT_DEPENDS "${FLUX_RC_DEPS}")

set(FLUX_DEFS UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX
  _WIN32_WINNT=0x0A00 WINVER=0x0A00 NTDDI_VERSION=0x0A000006)
target_compile_definitions(Flux PRIVATE ${FLUX_DEFS})
target_include_directories(Flux PRIVATE src)
target_include_directories(Flux SYSTEM PRIVATE ${FFMPEG_DIR}/include)
target_compile_options(Flux PRIVATE -Wall -Wextra)
# -static：libc++/libunwind 静态链接，除 FFmpeg DLL 外只依赖系统 DLL（UCRT 为 Win10 自带）。
target_link_options(Flux PRIVATE -municode -static $<$<CONFIG:Release>:-s>)
foreach(l ${FFMPEG_LIBS})
  target_link_libraries(Flux PRIVATE ${FFMPEG_DIR}/lib/lib${l}.dll.a)
endforeach()
target_link_libraries(Flux PRIVATE
  d2d1 d3d11 dxgi dcomp dwmapi dwrite
  dxguid imm32 ole32 shell32 shlwapi user32 uuid avrt winmm psapi)
foreach(d ${FFMPEG_DLLS})
  add_custom_command(TARGET Flux POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${FFMPEG_DIR}/bin/${d}.dll $<TARGET_FILE_DIR:Flux>)
endforeach()

# 核心逻辑单测（关键帧索引、拖动策略、时钟、LRU），控制台程序
add_executable(test_core tests/test_core.cpp)
target_include_directories(test_core PRIVATE src)
target_link_options(test_core PRIVATE -static)

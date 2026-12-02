# FFmpeg 预编译包（github.com/BtbN/FFmpeg-Builds，win64 LGPL 动态库版），首次配置时下载并校验 SHA-256，
# 解压到 third_party/（不进 git）。BtbN 的 autobuild 标签只保留一段时间：下载地址失效时，
# 手动把同名 zip 放进 third_party/ 也行（哈希对得上即可），或者换新版本并更新下面三行。
set(FFMPEG_TAG autobuild-2026-11-30-12-45)
set(FFMPEG_NAME ffmpeg-n9.1-7-gb19b76de55-win64-lgpl-shared-9.1)
set(FFMPEG_SHA256 6a8af335105d39a89a4314b03d913e5e2d37a54301ba3c88e9d4a02b04fdced7)
set(FFMPEG_DIR ${CMAKE_SOURCE_DIR}/third_party/${FFMPEG_NAME})

if(NOT EXISTS ${FFMPEG_DIR}/include/libavcodec/avcodec.h)
  set(_zip ${CMAKE_SOURCE_DIR}/third_party/${FFMPEG_NAME}.zip)
  if(NOT EXISTS ${_zip})
    message(STATUS "Downloading FFmpeg ${FFMPEG_NAME}")
    file(DOWNLOAD
      https://github.com/BtbN/FFmpeg-Builds/releases/download/${FFMPEG_TAG}/${FFMPEG_NAME}.zip
      ${_zip} EXPECTED_HASH SHA256=${FFMPEG_SHA256} STATUS _st)
    list(GET _st 0 _code)
    if(NOT _code EQUAL 0)
      file(REMOVE ${_zip})
      message(FATAL_ERROR "FFmpeg download failed: ${_st}")
    endif()
  endif()
  file(SHA256 ${_zip} _h)
  if(NOT _h STREQUAL FFMPEG_SHA256)
    message(FATAL_ERROR "FFmpeg zip hash mismatch: ${_h}")
  endif()
  file(ARCHIVE_EXTRACT INPUT ${_zip} DESTINATION ${CMAKE_SOURCE_DIR}/third_party)
endif()

# 只用这五个库；avfilter / avdevice 不链接、不发布
set(FFMPEG_LIBS avformat avcodec avutil swresample swscale)
set(FFMPEG_DLLS avformat-63 avcodec-63 avutil-61 swresample-7 swscale-10)

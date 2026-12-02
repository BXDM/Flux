// FFmpeg 头文件（C 接口）统一从这里引入。
#pragma once

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

#include <string>

namespace fx {

inline std::string averr(int e) {
    char buf[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(e, buf, sizeof buf);
    return buf;
}

inline double tsToSec(int64_t ts, AVRational tb) {
    return ts == AV_NOPTS_VALUE ? 0.0 : double(ts) * av_q2d(tb);
}
inline int64_t secToTs(double s, AVRational tb) { return int64_t(s / av_q2d(tb) + (s >= 0 ? 0.5 : -0.5)); }

}  // namespace fx

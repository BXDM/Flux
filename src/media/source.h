// 打开媒体源（本地文件；V0.3 起加网络流），整理出播放需要的流信息和关键帧索引。
#pragma once

#include <atomic>
#include <string>

#include "core/keyindex.h"
#include "media/ffmpeg.h"

namespace fx {

struct MediaInfo {
    int vidx = -1, aidx = -1;
    AVRational vtb{1, 1}, atb{1, 1};
    double duration = 0;     // 秒；未知为 0
    double startTime = 0;    // 秒（容器起始时间，通常为 0）
    int w = 0, h = 0;
    AVRational sar{1, 1};
    double fps = 0;
    KeyIndex keys;           // 视频流关键帧（流时基）
    std::string vcodec, acodec;
};

// abort 置位后阻塞中的 I/O 立即返回。失败返回空并写 err。
AVFormatContext* openInput(const std::wstring& path, std::atomic<bool>* abort, bool probeStreams, std::string* err);
// 从已打开的上下文整理流信息、读关键帧索引
MediaInfo describe(AVFormatContext* fmt);
std::string toUtf8(const std::wstring& s);

}  // namespace fx

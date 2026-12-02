// 打开本地媒体文件，整理出播放需要的流信息和关键帧索引。Flux 是纯本地播放器，不打开网络地址。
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

// abort 置位后阻塞中的 I/O 立即返回。失败返回空并写 err。用完必须 closeInput（自定义读取层要自己释放）。
// randomAccess：跳着读（拖动预览），用小缓冲；否则顺序读（播放），网络盘用大缓冲
AVFormatContext* openInput(const std::wstring& path, std::atomic<bool>* abort, bool probeStreams, std::string* err,
                           bool randomAccess = false);
// 从已打开的上下文整理流信息、读关键帧索引
MediaInfo describe(AVFormatContext* fmt);
void closeInput(AVFormatContext** fmt);
// 映射的网络盘（DRIVE_REMOTE）或 UNC 共享路径
bool isNetworkPath(const std::wstring& path);
std::string toUtf8(const std::wstring& s);
// FFmpeg 自己的日志：开了 FLUX_TRACE 时把警告和错误转进打点日志（网络问题好查），否则全部静默
void initFfmpegLog();

}  // namespace fx

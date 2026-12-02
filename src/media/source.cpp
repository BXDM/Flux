#include "media/source.h"

#include <windows.h>

#include <cstring>
#include <vector>

#include "trace.h"

namespace fx {

std::string toUtf8(const std::wstring& s) {
    int n = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), int(s.size()), nullptr, 0, nullptr, nullptr);
    std::string u(size_t(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.c_str(), int(s.size()), u.data(), n, nullptr, nullptr);
    return u;
}

bool isNetworkUrl(const std::wstring& s) {
    size_t p = s.find(L"://");
    if (p == std::wstring::npos || p < 2) return false;  // "C:" 这种单字母前缀是盘符，不是协议
    return _wcsnicmp(s.c_str(), L"file", 4) != 0;
}

static void logCb(void* avcl, int level, const char* fmt, va_list vl) {
    if (level > AV_LOG_WARNING || !traceOn()) return;
    char line[1024];
    int prefix = 1;
    av_log_format_line(avcl, level, fmt, vl, line, sizeof line, &prefix);
    size_t n = strlen(line);
    while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
    if (n) trace(L"ffmpeg: %hs", line);
}

void initFfmpegLog() { av_log_set_callback(logCb); }

static int interruptCb(void* p) { return p && static_cast<std::atomic<bool>*>(p)->load() ? 1 : 0; }

AVFormatContext* openInput(const std::wstring& path, std::atomic<bool>* abort, bool probeStreams, std::string* err) {
    AVFormatContext* fmt = avformat_alloc_context();
    fmt->interrupt_callback.callback = interruptCb;
    fmt->interrupt_callback.opaque = abort;
    // FFmpeg 在 Windows 上把文件名按 UTF-8 解析，中文路径没问题
    std::string url = toUtf8(path);
    AVDictionary* opts = nullptr;
    if (isNetworkUrl(path)) {
        // 网络：读写超时 15 秒；HTTP 断线自动重连（直播流 / 普通文件都重连），最长退避 4 秒
        av_dict_set(&opts, "rw_timeout", "15000000", 0);
        av_dict_set(&opts, "reconnect", "1", 0);
        av_dict_set(&opts, "reconnect_streamed", "1", 0);
        av_dict_set(&opts, "reconnect_on_network_error", "1", 0);
        av_dict_set(&opts, "reconnect_delay_max", "4", 0);
        av_dict_set(&opts, "user_agent", "Mozilla/5.0 (Windows NT 10.0; Win64; x64) Flux/0.1", 0);
    }
    int r = avformat_open_input(&fmt, url.c_str(), nullptr, &opts);
    av_dict_free(&opts);
    if (r < 0) {
        if (err) *err = averr(r);
        return nullptr;  // 失败时 FFmpeg 已释放 fmt
    }
    if (probeStreams) {
        r = avformat_find_stream_info(fmt, nullptr);
        if (r < 0) {
            if (err) *err = averr(r);
            avformat_close_input(&fmt);
            return nullptr;
        }
    }
    return fmt;
}

MediaInfo describe(AVFormatContext* fmt) {
    MediaInfo m;
    m.vidx = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    m.aidx = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, m.vidx, nullptr, 0);
    if (m.vidx >= 0 && (fmt->streams[m.vidx]->disposition & AV_DISPOSITION_ATTACHED_PIC)) m.vidx = -1;  // 封面图不算视频
    if (m.vidx < 0) m.vidx = -1;
    if (m.aidx < 0) m.aidx = -1;
    if (fmt->duration > 0) m.duration = double(fmt->duration) / AV_TIME_BASE;
    if (fmt->start_time != AV_NOPTS_VALUE) m.startTime = double(fmt->start_time) / AV_TIME_BASE;
    if (m.vidx >= 0) {
        AVStream* st = fmt->streams[m.vidx];
        m.vtb = st->time_base;
        m.w = st->codecpar->width;
        m.h = st->codecpar->height;
        m.sar = av_guess_sample_aspect_ratio(fmt, st, nullptr);
        if (m.sar.num <= 0) m.sar = {1, 1};
        AVRational fr = av_guess_frame_rate(fmt, st, nullptr);
        m.fps = fr.num > 0 ? av_q2d(fr) : 0;
        m.vcodec = avcodec_get_name(st->codecpar->codec_id);
        if (m.duration <= 0 && st->duration > 0) m.duration = tsToSec(st->duration, st->time_base);
        int n = avformat_index_get_entries_count(st);
        std::vector<int64_t> keys;
        keys.reserve(size_t(n));
        for (int i = 0; i < n; ++i) {
            const AVIndexEntry* e = avformat_index_get_entry(st, i);
            if (e && (e->flags & AVINDEX_KEYFRAME)) keys.push_back(e->timestamp);
        }
        m.keys.assign(std::move(keys));
    }
    if (m.aidx >= 0) {
        m.atb = fmt->streams[m.aidx]->time_base;
        m.acodec = avcodec_get_name(fmt->streams[m.aidx]->codecpar->codec_id);
    }
    return m;
}

}  // namespace fx

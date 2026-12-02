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

bool isNetworkPath(const std::wstring& path) {
    if (path.size() >= 2 && path[0] == L'\\' && path[1] == L'\\') {
        // \\?\C:\... 是本地长路径；\\?\UNC\... 和 \\server\share 是网络
        if (path.compare(0, 4, L"\\\\?\\") == 0) return path.compare(4, 4, L"UNC\\") == 0;
        return true;
    }
    if (path.size() >= 2 && path[1] == L':') {
        wchar_t root[4] = {path[0], L':', L'\\', 0};
        return GetDriveTypeW(root) == DRIVE_REMOTE;
    }
    return false;
}

static int interruptCb(void* p) { return p && static_cast<std::atomic<bool>*>(p)->load() ? 1 : 0; }

// ---------------------------------------------------------------------------
// 自己的文件读取层（代替 FFmpeg 的 file 协议）。
// 为什么：FFmpeg 默认 32 KB 缓冲，读 MP4 头部时一小块一小块地跳着读。本地盘无所谓，但在 SMB 网络盘上
// 每次读取都是一次网络往返（Flick 看图时遇到过同一个问题）。这里用 Win32 句柄 + 大缓冲（网络盘 2 MB），
// 往返次数降到几次；共享方式允许别的程序同时改名 / 删除（与 Folio 相同）。
namespace {
struct FileIo {
    HANDLE h = INVALID_HANDLE_VALUE;
    std::atomic<bool>* abort = nullptr;
    int64_t reads = 0, bytes = 0;
};

int ioRead(void* opaque, uint8_t* buf, int size) {
    auto* io = static_cast<FileIo*>(opaque);
    if (io->abort && io->abort->load()) return AVERROR_EXIT;
    DWORD got = 0;
    if (!ReadFile(io->h, buf, DWORD(size), &got, nullptr)) return AVERROR(EIO);
    if (got == 0) return AVERROR_EOF;
    ++io->reads;
    io->bytes += got;
    return int(got);
}

int64_t ioSeek(void* opaque, int64_t offset, int whence) {
    auto* io = static_cast<FileIo*>(opaque);
    if (whence & AVSEEK_SIZE) {
        LARGE_INTEGER sz;
        return GetFileSizeEx(io->h, &sz) ? sz.QuadPart : AVERROR(EIO);
    }
    DWORD method = (whence & 3) == SEEK_CUR ? FILE_CURRENT : (whence & 3) == SEEK_END ? FILE_END : FILE_BEGIN;
    LARGE_INTEGER to, now;
    to.QuadPart = offset;
    return SetFilePointerEx(io->h, to, &now, method) ? now.QuadPart : AVERROR(EIO);
}

void freeIo(AVIOContext** pb) {
    if (!*pb) return;
    auto* io = static_cast<FileIo*>((*pb)->opaque);
    av_freep(&(*pb)->buffer);
    avio_context_free(pb);
    if (io) {
        if (io->h != INVALID_HANDLE_VALUE) CloseHandle(io->h);
        delete io;
    }
}
}  // namespace

void closeInput(AVFormatContext** fmt) {
    if (!*fmt) return;
    AVIOContext* pb = (*fmt)->pb;
    const bool custom = ((*fmt)->flags & AVFMT_FLAG_CUSTOM_IO) != 0;
    avformat_close_input(fmt);  // 自定义读取层时 FFmpeg 不释放 pb，自己来
    if (custom) freeIo(&pb);
}

AVFormatContext* openInput(const std::wstring& path, std::atomic<bool>* abort, bool probeStreams, std::string* err,
                           bool randomAccess) {
    const double t0 = nowMs();
    const bool net = isNetworkPath(path);
    auto* io = new FileIo;
    io->abort = abort;
    io->h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | (randomAccess ? FILE_FLAG_RANDOM_ACCESS : FILE_FLAG_SEQUENTIAL_SCAN),
                        nullptr);
    if (io->h == INVALID_HANDLE_VALUE) {
        if (err) *err = averr(AVERROR(ENOENT));
        delete io;
        return nullptr;
    }
    // 顺序播放：网络盘一次读 2 MB，往返最少；跳着读（拖动预览只要一个关键帧）：256 KB，免得每次白读 2 MB
    const int bufSize = net && !randomAccess ? (2 << 20) : (256 << 10);
    auto* buf = static_cast<uint8_t*>(av_malloc(size_t(bufSize)));
    AVIOContext* pb = avio_alloc_context(buf, bufSize, 0, io, ioRead, nullptr, ioSeek);

    AVFormatContext* fmt = avformat_alloc_context();
    fmt->interrupt_callback.callback = interruptCb;
    fmt->interrupt_callback.opaque = abort;
    fmt->pb = pb;
    fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
    // 文件名只用来给 FFmpeg 猜格式（扩展名）；读写都走上面的句柄，不经过任何协议，自然也不联网
    std::string url = toUtf8(path);
    int r = avformat_open_input(&fmt, url.c_str(), nullptr, nullptr);
    if (r < 0) {
        if (err) *err = averr(r);
        freeIo(&pb);  // 失败时 FFmpeg 已释放 fmt，但不管自定义的 pb
        return nullptr;
    }
    if (probeStreams) {
        r = avformat_find_stream_info(fmt, nullptr);
        if (r < 0) {
            if (err) *err = averr(r);
            closeInput(&fmt);
            return nullptr;
        }
    }
    trace(L"open %ls%ls: %.1f ms, %lld reads, %.1f MB", probeStreams ? L"+probe" : L"", net ? L" (network)" : L"",
          nowMs() - t0, (long long)io->reads, double(io->bytes) / 1048576.0);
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

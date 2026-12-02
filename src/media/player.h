// 播放管线（结构参考 ffplay，界面部分全部自己做）：
//   加载线程：打开文件、等 D3D 设备、建解码器和音频输出，然后启动下面几个线程
//   解封装线程 → 视频 / 音频 PacketQueue → 视频解码线程 → FrameQueue → 渲染线程（App 里）调用 pick()
//                                        → 音频解码线程 → AudioRing → WASAPI 线程（写主时钟）
// seek：serial 加一，各级队列清空，旧 serial 的包 / 帧 / 样本一律丢弃；精确 seek 时早于目标的帧和样本也丢掉。
#pragma once

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "core/clock.h"
#include "media/audio_out.h"
#include "media/ffmpeg.h"
#include "media/gpu.h"
#include "media/queues.h"
#include "media/source.h"
#include "media/vdecoder.h"

namespace fx {

class Player {
public:
    struct Callbacks {
        std::function<void()> onInfo;    // 流信息就绪（任意线程）
        std::function<void()> onReady;   // 解码器就绪、开始出帧（任意线程）
        std::function<void()> onWake;    // 有新帧 / 状态变化，渲染线程该醒了（任意线程）
        std::function<void(const std::string&)> onError;
    };

    Player(Gpu* gpu, HANDLE gpuReady, Callbacks cb) : gpu_(gpu), gpuReady_(gpuReady), cb_(std::move(cb)) {}
    ~Player() { stop(); }

    void open(const std::wstring& path, bool startPaused);
    void stop();

    bool infoReady() const { return infoReady_; }
    const MediaInfo& info() const { return info_; }  // infoReady() 之后可读
    bool ready() const { return ready_; }
    bool hwDecoding() const { return vdec_.hw(); }
    // 视频流编码参数（ready() 之后可读，播放器存活期间不变），给拖动预览建解码器用
    const AVCodecParameters* videoPar() const { return info_.vidx >= 0 ? fmt_->streams[info_.vidx]->codecpar : nullptr; }

    void setPaused(bool p);
    void setVolume(float linear) { aout_.setGain(linear); }
    bool network() const { return network_; }
    bool live() const { return network_ && infoReady_ && info_.duration <= 0; }
    bool buffering() const { return buffering_; }
    // 已经下载、还没播的时长（秒）：网络流进度条上画“已缓存”用
    double bufferedAhead() const;
    bool paused() const { return paused_; }
    bool ended() const { return ended_; }
    // exact：精确到目标帧（从关键帧解码丢弃前面的帧）；否则落到目标前的关键帧。
    // pauseAfter：0 / 1 = seek 生效（旧数据清空）之后再设暂停状态，避免先播出一点旧声音；-1 = 不变
    void seek(double sec, bool exact, int pauseAfter = -1);
    int serial() const { return serial_; }
    double position(double nowSec) const;  // 当前播放位置（秒）

    // 渲染线程调用：按主时钟选这一刻该显示的帧。
    //   *changed = 显示帧换了；返回当前应显示的帧（可能为空：还没出第一帧）
    //   vsyncSec：显示器刷新间隔，用于决定提前多少把帧送上屏
    VFramePtr pick(double nowSec, double vsyncSec, bool* changed);
    bool hasCurrentFrame() const;  // 当前 serial 是否已经有帧上屏
    uint64_t droppedFrames() const { return dropped_; }

private:
    void load(std::wstring path);
    void demuxLoop();
    void videoLoop();
    void audioLoop();
    void wake() {
        if (cb_.onWake) cb_.onWake();
    }

    Gpu* gpu_;
    HANDLE gpuReady_;
    Callbacks cb_;

    std::atomic<bool> abort_{false};
    std::thread loadTh_, demuxTh_, videoTh_, audioTh_;

    AVFormatContext* fmt_ = nullptr;
    MediaInfo info_;
    std::atomic<bool> infoReady_{false}, ready_{false};

    VideoDecoder vdec_;
    AVCodecContext* adec_ = nullptr;
    SwrContext* swr_ = nullptr;
    AudioOut aout_;
    std::atomic<bool> haveAudio_{false};

    PacketQueue vq_, aq_;
    FrameQueue fq_{3};
    AudioRing ring_;
    Clock clock_;

    // seek 请求（解封装线程处理）
    std::mutex seekMu_;
    std::condition_variable demuxCv_;
    bool seekPending_ = false;
    double seekTarget_ = 0;
    bool seekExact_ = false;
    int seekPauseAfter_ = -1;
    std::atomic<int> serial_{0};
    std::atomic<bool> eof_{false};
    std::atomic<int> videoDrainedSerial_{-1};  // 视频解码器排空（流结束）时的 serial

    std::atomic<bool> paused_{false}, ended_{false};
    bool network_ = false;
    std::atomic<bool> buffering_{false};  // 网络流断粮：时钟暂停，攒够再播

    // 渲染线程私有
    mutable std::mutex curMu_;
    VFramePtr cur_;
    std::atomic<uint64_t> dropped_{0};
};

double secondsNow();  // QPC 秒

}  // namespace fx

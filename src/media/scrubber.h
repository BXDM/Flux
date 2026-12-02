// 拖动预览：独立的解封装 + 解码器（同一 D3D 设备），只为进度条拖动服务，不动播放管线。
//
// 请求槽只有一个（latest-wins）：request() 覆盖旧请求、序号加一；拖动线程每解一帧就看一眼序号，
// 有新请求就放弃当前工作（除非新请求还在同一 GOP 的前方——那就接着往前解，不用重新 seek）。
// 关键帧解出后拷一份进 GPU 缓存（按字节预算 LRU），拖回看过的位置直接贴缓存。
#pragma once

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "core/keyindex.h"
#include "core/lru.h"
#include "core/scrub_policy.h"
#include "media/ffmpeg.h"
#include "media/frame.h"
#include "media/gpu.h"
#include "media/source.h"
#include "media/vdecoder.h"

namespace fx {

class Scrubber {
public:
    enum class Kind { None, Cached, Key, Precise, Intermediate };
    struct Result {
        VFramePtr frame;
        uint64_t gen = 0;
        Kind kind = Kind::None;
        double requestedAt = 0;  // 请求发出时刻（ms，QPC）
        double publishedAt = 0;
        int decoded = 0;         // 为这个结果解了几帧
    };

    Scrubber(Gpu* gpu, std::function<void()> onWake) : gpu_(gpu), onWake_(std::move(onWake)) {}
    ~Scrubber() { stop(); }

    // 后台打开文件（不做流探测：编码参数直接用播放管线那份）
    void start(const std::wstring& path, const AVCodecParameters* par, const MediaInfo& info);
    void stop();

    // 目标时间（秒，流时间）与精度档位（见 core/scrub_policy.h）
    void request(double sec, ScrubMode mode);
    // 松手：立即停掉还在进行的精确解码，把硬件解码器让给播放管线（4K 下两边同时解会让播放起步丢帧）
    void cancel();
    uint64_t latestGen() const { return gen_; }
    Result latest() const {
        std::lock_guard lk(outMu_);
        return out_;
    }
    // 拖动结束（屏上已切回播放画面）：下一次拖动从头决策；闲置 2 秒后释放解码器和缓存
    void resetShown();

    // 统计
    std::atomic<uint64_t> superseded{0};  // 被新请求顶掉、没做完的请求

private:
    struct Req {
        double sec = 0;
        ScrubMode mode = ScrubMode::Fast;
        uint64_t gen = 0;
        double at = 0;
        bool cancel = false;  // 放弃手头的解码（松手时），不产出画面
    };
    void run(std::wstring path);
    bool takeNewer(Req* r);  // 有比 r 新的请求就取出并返回 true
    void handle(Req& r);
    bool seekTo(int64_t ts);
    // 解一帧；false = 流结束 / 出错
    bool decodeOne(VFramePtr* out);
    void publish(const VFramePtr& f, const Req& r, Kind k, int decoded);
    void cacheKey(int64_t key, const VFramePtr& f);
    void refreshKeys();
    void releaseDecoder();

    Gpu* gpu_;
    std::function<void()> onWake_;
    std::thread th_;
    std::atomic<bool> abort_{false};

    AVCodecParameters* par_ = nullptr;
    MediaInfo info_;
    AVFormatContext* fmt_ = nullptr;
    VideoDecoder dec_;
    AVPacket* pkt_ = nullptr;
    bool eof_ = false;

    std::mutex reqMu_;
    std::condition_variable reqCv_;
    Req req_;
    std::atomic<uint64_t> gen_{0};

    mutable std::mutex outMu_;
    Result out_;

    // 拖动线程私有
    ScrubDecoderPos pos_;
    VFramePtr last_;                       // 解码器最后解出的一帧
    int64_t shownTs_ = KeyIndex::kNone;    // 屏上拖动帧的时间戳
    ByteLru<int64_t, VFramePtr> cache_{size_t(64) << 20};  // 1080p 约 20 个关键帧
    std::atomic<bool> resetShown_{false};
    std::atomic<bool> dragOver_{true};
    double msPerFrame_ = 3.0;                      // 顺序解码每帧平均耗时（估算精确解码代价）
    int64_t skipBefore_ = KeyIndex::kNone;         // 早于这个时间的非参考帧跳过解码
};

}  // namespace fx

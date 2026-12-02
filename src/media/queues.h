// 播放管线里的队列。每个元素带 serial（ffplay 的做法）：seek 时 serial 加一，旧 serial 的数据一律丢弃，
// 保证 seek 之后不会显示 / 播放任何过期内容。
#pragma once

#include <condition_variable>
#include <deque>
#include <mutex>
#include <vector>

#include "media/ffmpeg.h"
#include "media/frame.h"

namespace fx {

// 解封装 → 解码器
class PacketQueue {
public:
    struct Item {
        AVPacket* pkt = nullptr;  // nullptr = 流结束（让解码器排空）
        int serial = 0;
        double trim = -1e18;      // 精确 seek：这个 serial 里早于 trim 秒的帧 / 样本要丢掉
    };

    ~PacketQueue() { clearLocked(); }

    void put(AVPacket* pkt) {
        std::lock_guard lk(mu_);
        if (pkt) {
            bytes_ += size_t(pkt->size);
            if (pkt->duration > 0) dur_ += pkt->duration;
        }
        q_.push_back({pkt, serial_, trim_});
        cv_.notify_all();
    }
    // 阻塞取；abort 后返回 false
    bool get(Item* out) {
        std::unique_lock lk(mu_);
        cv_.wait(lk, [&] { return abort_ || !q_.empty(); });
        if (abort_) return false;
        *out = q_.front();
        q_.pop_front();
        if (out->pkt) {
            bytes_ -= size_t(out->pkt->size);
            if (out->pkt->duration > 0) dur_ -= out->pkt->duration;
        }
        return true;
    }
    void flush(int serial, double trim) {
        std::lock_guard lk(mu_);
        clearLocked();
        serial_ = serial;
        trim_ = trim;
        cv_.notify_all();
    }
    void abort() {
        std::lock_guard lk(mu_);
        abort_ = true;
        cv_.notify_all();
    }
    size_t count() const {
        std::lock_guard lk(mu_);
        return q_.size();
    }
    size_t bytes() const {
        std::lock_guard lk(mu_);
        return bytes_;
    }
    int64_t duration() const {  // 流时基
        std::lock_guard lk(mu_);
        return dur_;
    }

private:
    void clearLocked() {
        for (auto& i : q_) av_packet_free(&i.pkt);
        q_.clear();
        bytes_ = 0;
        dur_ = 0;
    }
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::deque<Item> q_;
    size_t bytes_ = 0;
    int64_t dur_ = 0;
    int serial_ = 0;
    double trim_ = -1e18;
    bool abort_ = false;
};

// 视频解码 → 渲染。容量很小（帧在解码器纹理池里，池子要留余量）。
class FrameQueue {
public:
    explicit FrameQueue(size_t cap) : cap_(cap) {}

    // 满了就等；等的过程中 serial 变了（seek）就把这帧扔掉。返回 false = 中止或帧已过期
    bool push(VFramePtr f) {
        std::unique_lock lk(mu_);
        cv_.wait(lk, [&] { return abort_ || f->serial != serial_ || q_.size() < cap_; });
        if (abort_ || f->serial != serial_) return false;
        q_.push_back(std::move(f));
        return true;
    }
    void setSerial(int s) {
        std::lock_guard lk(mu_);
        serial_ = s;
        q_.clear();
        cv_.notify_all();
    }
    void abort() {
        std::lock_guard lk(mu_);
        abort_ = true;
        cv_.notify_all();
    }
    // 渲染线程用：在锁内查看 / 弹出
    template <class Fn>
    auto with(Fn&& fn) {
        std::lock_guard lk(mu_);
        struct Pop {
            std::deque<VFramePtr>& q;
            std::condition_variable& cv;
            void pop() {
                q.pop_front();
                cv.notify_all();
            }
        } pop{q_, cv_};
        return fn(q_, pop);
    }

private:
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<VFramePtr> q_;
    size_t cap_;
    int serial_ = 0;
    bool abort_ = false;
};

// 音频解码 → WASAPI。交错 float 样本，按块存放，每块带起始时间戳。
class AudioRing {
public:
    struct Chunk {
        std::vector<float> s;
        size_t pos = 0;  // 已读样本帧数
        double pts = 0;  // 第一帧（未读前）的时间
        int serial = 0;
    };

    void configure(int rate, int channels) {
        std::lock_guard lk(mu_);
        rate_ = rate;
        ch_ = channels;
    }
    int rate() const { return rate_; }
    int channels() const { return ch_; }

    // 积压超过 maxSec 就等（seek / 中止时放行，块被丢弃）
    bool push(Chunk c, double maxSec) {
        std::unique_lock lk(mu_);
        cv_.wait(lk, [&] { return abort_ || c.serial != serial_ || queuedFrames_ < size_t(maxSec * rate_); });
        if (abort_ || c.serial != serial_) return false;
        queuedFrames_ += c.s.size() / size_t(ch_);
        q_.push_back(std::move(c));
        return true;
    }
    // 读最多 frames 帧到 dst；返回读到的帧数。*nextPts = 读完后下一帧的时间（没数据时不改）
    size_t read(float* dst, size_t frames, double* nextPts) {
        std::lock_guard lk(mu_);
        size_t got = 0;
        while (got < frames && !q_.empty()) {
            Chunk& c = q_.front();
            size_t avail = c.s.size() / size_t(ch_) - c.pos;
            size_t n = std::min(avail, frames - got);
            std::copy_n(c.s.data() + c.pos * size_t(ch_), n * size_t(ch_), dst + got * size_t(ch_));
            c.pos += n;
            got += n;
            queuedFrames_ -= n;
            *nextPts = c.pts + double(c.pos) / rate_;
            if (c.pos * size_t(ch_) >= c.s.size()) q_.pop_front();
        }
        if (got) cv_.notify_all();
        return got;
    }
    void setSerial(int s) {
        std::lock_guard lk(mu_);
        serial_ = s;
        q_.clear();
        queuedFrames_ = 0;
        cv_.notify_all();
    }
    int serial() const {
        std::lock_guard lk(mu_);
        return serial_;
    }
    bool empty() const {
        std::lock_guard lk(mu_);
        return q_.empty();
    }
    void abort() {
        std::lock_guard lk(mu_);
        abort_ = true;
        cv_.notify_all();
    }

private:
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::deque<Chunk> q_;
    size_t queuedFrames_ = 0;
    int rate_ = 48000, ch_ = 2;
    int serial_ = 0;
    bool abort_ = false;
};

}  // namespace fx

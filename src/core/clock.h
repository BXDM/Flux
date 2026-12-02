// 播放主时钟（纯逻辑，有单测）。时间单位：秒。
// 有音轨时由音频输出线程不断 set()（正在被听到的位置），无音轨时开播时 set() 一次后自己走。
// 读者用 get(now) 外推两次更新之间的时间；暂停时冻结。
#pragma once

#include <cmath>
#include <mutex>

namespace fx {

class Clock {
public:
    void set(double pts, double nowSec) {
        std::lock_guard lk(mu_);
        pts_ = pts;
        at_ = nowSec;
        valid_ = true;
    }
    void invalidate() {
        std::lock_guard lk(mu_);
        valid_ = false;
    }
    bool valid() const {
        std::lock_guard lk(mu_);
        return valid_;
    }
    // NAN 表示时钟还没定（seek 之后、开播之前）
    double get(double nowSec) const {
        std::lock_guard lk(mu_);
        if (!valid_) return NAN;
        return paused_ ? pts_ : pts_ + (nowSec - at_);
    }
    void setPaused(bool p, double nowSec) {
        std::lock_guard lk(mu_);
        if (p == paused_) return;
        if (valid_) {
            if (p) pts_ = pts_ + (nowSec - at_);  // 冻结在暂停那一刻
            at_ = nowSec;
        }
        paused_ = p;
    }
    bool paused() const {
        std::lock_guard lk(mu_);
        return paused_;
    }

private:
    mutable std::mutex mu_;
    double pts_ = 0, at_ = 0;
    bool valid_ = false;
    bool paused_ = false;
};

}  // namespace fx

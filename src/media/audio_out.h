// WASAPI 共享模式、事件驱动的音频输出。自己一个线程（MMCSS 提权），从 AudioRing 取样本，
// 并把“正在被听到的时间”写进主时钟。
#pragma once

#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>

#include "core/clock.h"
#include "media/queues.h"

namespace fx {

class AudioOut {
public:
    ~AudioOut() { close(); }
    // 同步初始化设备（拿到混音格式后返回），失败返回 false（没有声卡等）——调用方按无音轨处理
    // canStart：开播（及每次 seek 后重新开播）前的闸门——有视频时等视频时钟起步（第一帧上屏、
    // 预缓冲够了）再出声，免得音频先走、视频追不上而丢帧
    bool open(AudioRing* ring, Clock* clock, double (*nowSec)(), std::function<bool()> canStart);
    void close();
    void setPaused(bool p);
    void flush();  // seek 后清掉设备缓冲里的旧声音
    // 线性增益 0..1（软件音量：不动系统音量混合器），任何线程可调
    void setGain(float g) { gain_ = g; }
    int rate() const { return rate_; }
    int channels() const { return ch_; }

private:
    void run();

    std::thread th_;
    std::mutex mu_;
    std::condition_variable cv_;
    bool ready_ = false, ok_ = false;
    HANDLE wake_ = nullptr;  // 命令事件（暂停 / 冲刷 / 退出）
    std::atomic<bool> quit_{false}, paused_{true}, flush_{false};
    std::atomic<float> gain_{1.0f};
    float curGain_ = 1.0f;  // 实际增益，向 gain_ 平滑过渡，免得调音量时爆音
    AudioRing* ring_ = nullptr;
    Clock* clock_ = nullptr;
    double (*now_)() = nullptr;
    std::function<bool()> canStart_;
    int rate_ = 48000, ch_ = 2;
};

}  // namespace fx

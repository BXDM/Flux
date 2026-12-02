#include "media/audio_out.h"

#include <audioclient.h>
#include <avrt.h>
#include <mmdeviceapi.h>
#include <mmreg.h>

#include <algorithm>

#include "common.h"
#include "trace.h"

namespace fx {

bool AudioOut::open(AudioRing* ring, Clock* clock, double (*nowSec)(), std::function<bool()> canStart) {
    canStart_ = std::move(canStart);
    ring_ = ring;
    clock_ = clock;
    now_ = nowSec;
    wake_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    th_ = std::thread([this] { run(); });
    std::unique_lock lk(mu_);
    cv_.wait(lk, [&] { return ready_; });
    if (!ok_) {
        lk.unlock();
        close();
        return false;
    }
    return true;
}

void AudioOut::close() {
    quit_ = true;
    if (wake_) SetEvent(wake_);
    if (th_.joinable()) th_.join();
    if (wake_) CloseHandle(wake_);
    wake_ = nullptr;
}

void AudioOut::setPaused(bool p) {
    paused_ = p;
    if (wake_) SetEvent(wake_);
}

void AudioOut::flush() {
    flush_ = true;
    if (wake_) SetEvent(wake_);
}

void AudioOut::run() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    double t0 = nowMs();
    ComPtr<IMMDeviceEnumerator> en;
    ComPtr<IMMDevice> dev;
    ComPtr<IAudioClient> client;
    ComPtr<IAudioRenderClient> render;
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    UINT32 bufFrames = 0;
    bool ok = false;
    do {
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)))) break;
        if (FAILED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev))) break;
        if (FAILED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &client))) break;
        WAVEFORMATEX* mix = nullptr;
        if (FAILED(client->GetMixFormat(&mix))) break;
        rate_ = int(mix->nSamplesPerSec);
        ch_ = std::min<int>(mix->nChannels, 8);
        CoTaskMemFree(mix);
        // 自己给 float 格式（混音器格式的采样率和声道数），让系统必要时自动转换
        WAVEFORMATEXTENSIBLE wf{};
        wf.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
        wf.Format.nChannels = WORD(ch_);
        wf.Format.nSamplesPerSec = DWORD(rate_);
        wf.Format.wBitsPerSample = 32;
        wf.Format.nBlockAlign = WORD(4 * ch_);
        wf.Format.nAvgBytesPerSec = wf.Format.nSamplesPerSec * wf.Format.nBlockAlign;
        wf.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
        wf.Samples.wValidBitsPerSample = 32;
        wf.dwChannelMask = ch_ == 1 ? SPEAKER_FRONT_CENTER
                         : ch_ == 2 ? (SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT)
                         : ch_ == 6 ? KSAUDIO_SPEAKER_5POINT1_SURROUND
                         : ch_ == 8 ? KSAUDIO_SPEAKER_7POINT1_SURROUND
                                    : 0;
        // KSDATAFORMAT_SUBTYPE_IEEE_FLOAT（mingw 没有导出这个符号，直接写值）
        wf.SubFormat = GUID{0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
        DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                      AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
        if (FAILED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 400000 /*40ms*/, 0, &wf.Format, nullptr)))
            break;
        if (FAILED(client->SetEventHandle(ev))) break;
        if (FAILED(client->GetBufferSize(&bufFrames))) break;
        if (FAILED(client->GetService(IID_PPV_ARGS(&render)))) break;
        ok = true;
    } while (false);
    trace(L"audio init %.1f ms: %ls, %d Hz x %d, buffer %u frames", nowMs() - t0, ok ? L"ok" : L"FAILED", rate_, ch_,
          bufFrames);
    {
        std::lock_guard lk(mu_);
        ready_ = true;
        ok_ = ok;
    }
    cv_.notify_all();
    if (!ok) {
        CloseHandle(ev);
        CoUninitialize();
        return;
    }

    DWORD taskIdx = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIdx);
    bool started = false;
    HANDLE waits[2] = {ev, wake_};
    while (!quit_) {
        if (flush_.exchange(false)) {
            client->Stop();
            client->Reset();
            started = false;
        }
        if (paused_) {
            if (started) {
                client->Stop();
                started = false;
            }
            WaitForSingleObject(wake_, 100);
            continue;
        }
        if (started) WaitForMultipleObjects(2, waits, FALSE, 100);
        if (quit_ || paused_ || flush_) continue;
        if (!started && canStart_ && !canStart_()) {
            WaitForSingleObject(wake_, 2);
            continue;
        }

        UINT32 padding = 0;
        if (FAILED(client->GetCurrentPadding(&padding))) break;
        UINT32 avail = bufFrames - padding;
        if (avail == 0) continue;
        BYTE* data = nullptr;
        if (FAILED(render->GetBuffer(avail, &data))) break;
        double nextPts = 0;
        size_t n = ring_->read(reinterpret_cast<float*>(data), avail, &nextPts);
        if (n < avail) ZeroMemory(data + n * size_t(4 * ch_), (avail - n) * size_t(4 * ch_));
        {
            // 音量：每帧向目标增益靠近一点（约 10ms 走完），整块为 1 时跳过
            const float target = gain_;
            if (target != 1.0f || curGain_ != 1.0f) {
                float* f = reinterpret_cast<float*>(data);
                const float step = 1.0f / (0.01f * float(rate_));
                for (size_t i = 0; i < n; ++i) {
                    if (curGain_ < target) curGain_ = std::min(target, curGain_ + step);
                    else if (curGain_ > target) curGain_ = std::max(target, curGain_ - step);
                    for (int c = 0; c < ch_; ++c) f[i * size_t(ch_) + size_t(c)] *= curGain_;
                }
            }
        }
        render->ReleaseBuffer(avail, 0);
        if (n > 0) {
            // 设备缓冲里排在最新这批真实样本前面的是 padding 帧旧数据；“正在被听到”的时间 = 下一帧 - 已排队的
            clock_->set(nextPts - double(padding + n) / rate_, now_());
        }
        if (!started) {
            if (n == 0) {  // 还没有数据（刚 seek / 开头）：不启动，避免空放一段静音拖后时钟
                client->Reset();
                WaitForSingleObject(wake_, 5);
                continue;
            }
            client->Start();
            started = true;
        }
    }
    if (started) client->Stop();
    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
    render.Reset();
    client.Reset();
    CloseHandle(ev);
    CoUninitialize();
}

}  // namespace fx

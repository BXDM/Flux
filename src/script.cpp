// 脚本模式：自动操作 + 打印性能统计，供 tools/bench.py 批量测试。
//   Flux.exe 视频.mp4 --script "wait:500;scrub:0.1-0.9,2000;hold:300;release;wait:1000;quit"
// 指令（分号分隔）：
//   wait:毫秒            等待
//   play / pause         播放 / 暂停
//   scrub:a-b,毫秒       在进度条上从比例 a 匀速拖到 b（按下后不松开）
//   hold:毫秒            保持按住不动（触发停顿后的精确帧）
//   release              松手
//   move:x,y             鼠标移到窗口内比例位置 (x, y)（显示控件 / 悬停效果）
//   fullscreen           切换全屏
//   shot:文件.png        下一帧画面存成 PNG
//   volume:0.3           设音量（0..1）
//   link                 打开链接输入框（不预填剪贴板）
//   type:文字            往链接输入框里输入文字；enter 回车提交
//   shot-link:文件.png   把链接输入框存成 PNG
//   quit                 打印统计并退出
// 脚本在第一帧视频上屏、拖动预览就绪之后才开始。
#include <algorithm>
#include <cwchar>
#include <numeric>

#include "app.h"
#include <dxgi1_4.h>
#include <psapi.h>

#include "trace.h"
#include "urlinput.h"

namespace fx {

void App::startScript(const std::wstring& text) {
    scriptMode_ = true;
    traceToStdout();
    size_t i = 0;
    while (i <= text.size()) {
        size_t j = text.find(L';', i);
        if (j == std::wstring::npos) j = text.size();
        std::wstring item = text.substr(i, j - i);
        i = j + 1;
        if (item.empty()) continue;
        Step s;
        size_t c = item.find(L':');
        s.op = item.substr(0, c);
        if (c != std::wstring::npos) {
            std::wstring arg = item.substr(c + 1);
            if (s.op == L"scrub") {
                swscanf(arg.c_str(), L"%lf-%lf,%lf", &s.a, &s.b, &s.ms);
            } else if (s.op == L"move") {
                swscanf(arg.c_str(), L"%lf,%lf", &s.a, &s.b);
            } else if (s.op == L"shot" || s.op == L"shot-link" || s.op == L"type") {
                s.text = arg;
            } else {
                s.ms = _wtof(arg.c_str());
            }
        }
        script_.push_back(s);
    }
    SetTimer(hwnd_, 2, 8, nullptr);
}

void App::scriptTick() {
    if (scriptPos_ >= script_.size()) return;
    {
        std::lock_guard lk(playerMu_);
        bool scrubReady = scrub_ != nullptr;
        if (!path_.empty() && (!firstFrameShown_ || !scrubReady)) return;  // 还没准备好（没开文件时直接跑）
    }
    // 松手后等播放管线出帧再继续（最多 3 秒，出不来也往下走，统计里会少一条）
    if (scrubShowing_ && !dragging_ && nowMs() - releaseAt_ < 3000) return;
    Step& s = script_[scriptPos_];
    const double now = nowMs();
    if (stepStart_ < 0) stepStart_ = now;
    const double el = now - stepStart_;
    bool done = true;
    if (s.op == L"wait" || s.op == L"hold") {
        done = el >= s.ms;
    } else if (s.op == L"play" || s.op == L"pause") {
        std::lock_guard lk(playerMu_);
        if (player_) player_->setPaused(s.op == L"pause");
        inputAt_ = nowMs();
    } else if (s.op == L"scrub") {
        double f = s.ms > 0 ? std::min(1.0, el / s.ms) : 1.0;
        double frac = s.a + (s.b - s.a) * f;
        if (!dragging_) beginDrag(frac);
        else dragTo(frac);
        done = f >= 1.0;
    } else if (s.op == L"release") {
        endDrag();
    } else if (s.op == L"move") {
        // 走真实的消息处理（悬停判定、控件显示）
        LPARAM lp = MAKELPARAM(int(s.a * clientW_), int(s.b * clientH_));
        SendMessageW(hwnd_, WM_MOUSEMOVE, 0, lp);
    } else if (s.op == L"volume") {
        setVolume(float(s.ms));
    } else if (s.op == L"link") {
        openLink();
    } else if (s.op == L"type") {
        if (HWND in = FindWindowW(L"FluxUrlInput", nullptr))
            if (HWND ed = FindWindowExW(in, nullptr, L"EDIT", nullptr)) SetWindowTextW(ed, s.text.c_str());
    } else if (s.op == L"enter") {  // 在链接输入框里按回车
        if (HWND in = FindWindowW(L"FluxUrlInput", nullptr))
            if (HWND ed = FindWindowExW(in, nullptr, L"EDIT", nullptr)) SendMessageW(ed, WM_KEYDOWN, VK_RETURN, 0);
    } else if (s.op == L"shot-link") {
        bool ok = saveUrlInputShot(s.text);
        trace(L"shot-link %ls: %ls", s.text.c_str(), ok ? L"ok" : L"FAILED");
    } else if (s.op == L"fullscreen") {
        toggleFullscreen();
    } else if (s.op == L"shot") {
        std::lock_guard sl(shotMu_);
        shotPath_ = s.text;
        wakeRender();
    } else if (s.op == L"quit") {
        KillTimer(hwnd_, 2);
        printMetrics();
        DestroyWindow(hwnd_);
        return;
    }
    if (done) {
        ++scriptPos_;
        stepStart_ = -1;
    }
}

static void stat(const wchar_t* name, std::vector<double> v) {
    if (v.empty()) {
        out(L"METRIC %-22ls n=0", name);
        return;
    }
    std::sort(v.begin(), v.end());
    auto pct = [&](double p) { return v[std::min(v.size() - 1, size_t(p * double(v.size() - 1) + 0.5))]; };
    double mean = std::accumulate(v.begin(), v.end(), 0.0) / double(v.size());
    out(L"METRIC %-22ls n=%-5zu p50=%7.1f p95=%7.1f max=%7.1f mean=%7.1f", name, v.size(), pct(0.5), pct(0.95),
        v.back(), mean);
}

void App::printMetrics() {
    std::lock_guard lk(metrics_.mu);
    out(L"METRIC window_shown_ms       %.1f", metrics_.windowShown);
    out(L"METRIC first_frame_ms        %.1f", metrics_.firstFrame);
    {
        std::lock_guard pl(playerMu_);
        if (player_) {
            const MediaInfo& m = player_->info();
            out(L"METRIC video                 %hs %dx%d %.3ffps %.1fs keys=%zu decode=%ls", m.vcodec.c_str(), m.w, m.h,
                m.fps, m.duration, m.keys.size(), player_->hwDecoding() ? L"hw" : L"sw");
            out(L"METRIC dropped_frames        %llu", (unsigned long long)player_->droppedFrames());
        }
        if (scrub_) out(L"METRIC scrub_superseded      %llu", (unsigned long long)scrub_->superseded.load());
    }
    out(L"METRIC scrub_requests        %llu", (unsigned long long)metrics_.scrubRequests);
    out(L"METRIC stale_frames          %llu", (unsigned long long)metrics_.staleFrames);
    out(L"METRIC frames_shown          %llu", (unsigned long long)metrics_.framesShown);
    stat(L"ui_latency_ms", metrics_.uiLatency);
    stat(L"scrub_cached_ms", metrics_.scrub[int(Scrubber::Kind::Cached)]);
    stat(L"scrub_key_ms", metrics_.scrub[int(Scrubber::Kind::Key)]);
    stat(L"scrub_precise_ms", metrics_.scrub[int(Scrubber::Kind::Precise)]);
    stat(L"scrub_intermediate_ms", metrics_.scrub[int(Scrubber::Kind::Intermediate)]);
    stat(L"scrub_precise_decoded", metrics_.scrubDecoded);
    stat(L"release_seek_ms", metrics_.release);
    stat(L"present_gap_ms", metrics_.presentGap);
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof pmc;
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof pmc))
        out(L"METRIC private_bytes_mb      %.1f", double(pmc.PrivateUsage) / 1048576.0);
    // 本进程的显存占用（核显上“本地”就是划给显卡的系统内存）
    ComPtr<IDXGIDevice> dd;
    ComPtr<IDXGIAdapter> ad;
    ComPtr<IDXGIAdapter3> ad3;
    if (gpu_.device && SUCCEEDED(gpu_.device.As(&dd)) && SUCCEEDED(dd->GetAdapter(&ad)) && SUCCEEDED(ad.As(&ad3))) {
        DXGI_QUERY_VIDEO_MEMORY_INFO local{}, nonlocal{};
        ad3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local);
        ad3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &nonlocal);
        out(L"METRIC gpu_mem_mb            local %.1f, non-local %.1f", double(local.CurrentUsage) / 1048576.0,
            double(nonlocal.CurrentUsage) / 1048576.0);
    }
}

}  // namespace fx

// 窗口、输入、进度条、渲染线程、性能统计。
//
// 线程分工：界面线程只处理消息、改状态、发请求，从不等解码；渲染线程按垂直同步取帧、画控件、呈现。
// 拖动进度条：按下时暂停播放管线，画面交给 Scrubber；松手时播放管线精确 seek，
// 新位置的第一帧出来之前一直显示拖动帧，不黑屏。
#pragma once

#include <d2d1_3.h>
#include <dwrite.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "common.h"
#include "media/gpu.h"
#include "media/player.h"
#include "media/scrubber.h"
#include "renderer.h"

namespace fx {

struct Metrics {
    std::mutex mu;
    double windowShown = 0;   // 进程启动 → 窗口显示（ms）
    double firstFrame = 0;    // 进程启动 → 第一帧视频呈现
    std::vector<double> uiLatency;           // 输入 → 呈现了反映该输入的画面
    std::vector<double> scrub[5];            // 按 Scrubber::Kind：请求 → 呈现
    std::vector<double> scrubDecoded;        // 每个精确请求解了几帧
    std::vector<double> release;             // 松手 → 播放管线新位置第一帧呈现
    std::vector<double> presentGap;          // 播放中相邻两次换帧的间隔
    uint64_t staleFrames = 0;                // 呈现了旧 serial 的播放帧（应为 0）
    uint64_t scrubRequests = 0;
    uint64_t framesShown = 0;
};

class App {
public:
    App();
    ~App();
    int run(HINSTANCE inst, const std::wstring& path, const std::wstring& script);

private:
    static LRESULT CALLBACK wndProc(HWND, UINT, WPARAM, LPARAM);
    LRESULT handle(UINT, WPARAM, LPARAM);

    void openFile(const std::wstring& path);
    void onPlayerReady();
    void fitWindowToVideo(bool show);
    void toggleFullscreen();
    void togglePlay();
    // ← / → 后退 / 前进（秒）。连按时在上一次目标上累加，不从旧画面位置重新算
    void seekBy(double delta);
    double keySeekAt_ = 0, keySeekTarget_ = 0;  // 界面线程
    void wakeRender() { SetEvent(wakeEv_); }
    void noteInput();

    // 进度条几何（物理像素）
    struct Bar {
        float left, right, y, hitTop, hitBottom;
    };
    Bar bar() const;
    // 进度条下面一行：左边 播放 / 暂停、时间；右边 音量按钮 + 音量条、全屏
    // 全屏时顶部另有一条标题栏：文件名，右边 最小化、退出全屏、关闭（代替系统标题栏）
    enum Btn { BtnNone, BtnPlay, BtnVolume, BtnFullscreen, BtnMinimize, BtnRestore, BtnClose };
    // 全屏顶栏照抄系统标题栏：按钮高 / 宽、字体都从系统读（进全屏前读一次），默认值是 Win10 的
    float topBarHeight() const { return std::round(captionH_.load() * float(k_)); }
    void readCaptionMetrics();
    std::atomic<float> captionH_{30}, captionBtnW_{46};  // 逻辑像素
    std::atomic<bool> captionFontDirty_{false};
    std::wstring captionFace_ = L"Segoe UI";  // 系统标题栏字体（uiMu_）
    float captionFontPx_ = 12;                // 逻辑像素
    D2D1_RECT_F buttonRect(Btn b) const;
    Btn buttonAt(float x, float y) const;
    void clickButton(Btn b);
    D2D1_RECT_F volTrack() const;  // 音量条的轨道
    bool volHit(float x, float y) const;
    float volFromX(float x) const;

    // 音量（0..1，界面线程改；按平方映射成增益，听感更均匀）。记在 HKCU\Software\Flux\Settings
    void setVolume(float v);
    void toggleMute();
    void applyVolume();  // 调用方不能持有 playerMu_
    void loadSettings();
    void saveSettings();
    double fracToSec(double frac) const;

    // 拖动（鼠标和脚本共用）
    void beginDrag(double frac);
    void dragTo(double frac);
    void endDrag();
    void onIdleTimer();

    // 渲染线程
    void renderLoop();
    struct OverlayState {
        double pos = 0, dur = 0;
        bool paused = true, controls = false;
        bool topBar = false;  // 全屏顶栏
    };
    void drawOverlay(ID2D1DeviceContext* dc, const OverlayState& st);
    void drawMessage(ID2D1DeviceContext* dc, const std::wstring& text);
    void ensureOverlayResources(ID2D1DeviceContext* dc);

    // 脚本模式（script.cpp）
    void startScript(const std::wstring& text);
    void scriptTick();
    void printMetrics();

    HINSTANCE inst_ = nullptr;
    HWND hwnd_ = nullptr;
    std::wstring path_;
    Gpu gpu_;
    Renderer renderer_{&gpu_};
    HANDLE wakeEv_ = nullptr;
    HANDLE infoEv_ = nullptr;

    std::mutex playerMu_;  // 换文件时保护 player_ / scrub_（渲染线程每帧持有）
    std::unique_ptr<Player> player_;
    std::unique_ptr<Scrubber> scrub_;
    std::string error_;

    std::thread renderTh_;
    std::atomic<bool> quit_{false};

    // 界面状态：界面线程写，渲染线程读（原子量 / uiMu_）
    std::mutex uiMu_;
    std::atomic<int> clientW_{1}, clientH_{1};
    std::atomic<float> k_{1};
    std::atomic<bool> hoverBar_{false}, dragging_{false};
    std::atomic<int> hoverBtn_{BtnNone};
    std::atomic<bool> hoverVol_{false}, volDragging_{false};
    std::atomic<bool> hoverTop_{false};  // 全屏时鼠标在顶栏区域：顶栏一直显示
    std::wstring title_;                 // 顶栏显示的文件名（uiMu_）
    std::atomic<float> volume_{1.0f};
    std::atomic<bool> muted_{false};
    std::atomic<double> dragPos_{0};
    std::atomic<double> lastMouseMove_{0};  // ms
    std::atomic<double> inputAt_{0};        // 最近一次需要反映到画面的输入（ms）
    std::atomic<bool> scrubShowing_{false}; // 屏上显示拖动帧（拖动中 + 松手后等播放管线出帧）
    std::atomic<uint64_t> scrubGenFloor_{0}; // 本次拖动第一个请求的序号：更早的预览帧不显示
    std::atomic<int> releaseSerial_{-1};    // 松手时播放管线的 serial；新 serial 的帧出来就切回
    std::atomic<double> releaseAt_{0};
    bool wasPaused_ = false;
    bool lastPrecise_ = false;
    struct Sample {
        double t, pos;
    };
    std::vector<Sample> dragHist_;
    std::atomic<bool> fullscreen_{false};
    WINDOWPLACEMENT savedPlacement_{};
    bool userSized_ = false;

    // 渲染线程私有
    ComPtr<ID2D1SolidColorBrush> brush_;
    ComPtr<ID2D1LinearGradientBrush> shade_, topShade_;
    ComPtr<IDWriteTextFormat> timeFont_, msgFont_, tagFont_;
    ComPtr<ID2D1SvgDocument> icPlay_, icPause_, icFull_, icFullExit_;  // 界面图标（白色）
    ComPtr<ID2D1SvgDocument> icVolHigh_, icVolLow_, icVolMute_, icMin_, icClose_;
    ComPtr<IDWriteTextFormat> titleFont_, glyphFont_;
    ComPtr<ID2D1Bitmap> appIcon_;
    float resK_ = 0;
    float shadeH_ = 0;

    Metrics metrics_;

    // 脚本
    struct Step {
        std::wstring op;
        double a = 0, b = 0, ms = 0;
        std::wstring text;
    };
    std::vector<Step> script_;
    size_t scriptPos_ = 0;
    double stepStart_ = -1;
    std::atomic<bool> scriptMode_{false};
    std::atomic<bool> firstFrameShown_{false};
    std::mutex shotMu_;
    std::wstring shotPath_;  // 非空：渲染线程下一帧把画面存到这里（脚本 shot: 指令）
};

}  // namespace fx

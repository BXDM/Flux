#include "app.h"

#include <dwmapi.h>
#include <imm.h>
#include <shellapi.h>
#include <timeapi.h>
#include <wincodec.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>

#include "res/resource.h"
#include "svgicon.h"
#include "trace.h"

namespace fx {

namespace {
constexpr UINT WM_APP_INFO = WM_APP + 1;
constexpr UINT WM_APP_READY = WM_APP + 2;
constexpr UINT WM_APP_ERROR = WM_APP + 3;
constexpr UINT_PTR TIMER_IDLE = 1;    // 拖动停顿 → 补发精确请求
constexpr UINT_PTR TIMER_SCRIPT = 2;
constexpr double kHideMs = 2000;      // 播放中鼠标不动多久隐藏控件
const wchar_t kClass[] = L"FluxPlayer";

// Segoe UI 的大写字母高度（em 的比例），文字竖直居中用
float capHeightEm(IDWriteFactory* f) {
    static float cached = 0;
    if (cached > 0) return cached;
    cached = 0.7f;
    ComPtr<IDWriteFontCollection> col;
    UINT32 idx = 0;
    BOOL exists = FALSE;
    ComPtr<IDWriteFontFamily> fam;
    ComPtr<IDWriteFont> font;
    if (SUCCEEDED(f->GetSystemFontCollection(&col)) && SUCCEEDED(col->FindFamilyName(L"Segoe UI", &idx, &exists)) &&
        exists && SUCCEEDED(col->GetFontFamily(idx, &fam)) &&
        SUCCEEDED(fam->GetFirstMatchingFont(DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                            DWRITE_FONT_STYLE_NORMAL, &font))) {
        DWRITE_FONT_METRICS m{};
        font->GetMetrics(&m);
        if (m.designUnitsPerEm) cached = float(m.capHeight) / m.designUnitsPerEm;
    }
    return cached;
}

// 分辨率标签：按画面档位取名（长边或短边任一达到就算，兼容 1920×800 这类宽银幕和竖屏）
std::wstring resolutionTag(int w, int h) {
    if (w <= 0 || h <= 0) return {};
    const int lo = std::min(w, h), hi = std::max(w, h);
    if (hi >= 7680 || lo >= 4320) return L"8K";
    if (hi >= 3840 || lo >= 2160) return L"4K";
    if (hi >= 2560 || lo >= 1440) return L"2K";
    if (hi >= 1920 || lo >= 1080) return L"1080P";
    if (hi >= 1280 || lo >= 720) return L"720P";
    if (lo >= 480) return L"480P";
    return std::to_wstring(lo) + L"P";
}

std::wstring fmtTime(double s, bool hours) {
    if (!(s >= 0)) s = 0;
    long t = long(s);
    wchar_t b[32];
    if (hours) swprintf(b, 32, L"%ld:%02ld:%02ld", t / 3600, t / 60 % 60, t % 60);
    else swprintf(b, 32, L"%02ld:%02ld", t / 60, t % 60);
    return b;
}

double refreshPeriodSec() {
    DWM_TIMING_INFO ti{};
    ti.cbSize = sizeof ti;
    if (SUCCEEDED(DwmGetCompositionTimingInfo(nullptr, &ti)) && ti.rateRefresh.uiNumerator && ti.rateRefresh.uiDenominator)
        return double(ti.rateRefresh.uiDenominator) / ti.rateRefresh.uiNumerator;
    return 1.0 / 60;
}
}  // namespace

App::App() {
    wakeEv_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    infoEv_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
}

App::~App() {
    quit_ = true;
    SetEvent(wakeEv_);
    if (renderTh_.joinable()) renderTh_.join();
    {
        std::lock_guard lk(playerMu_);
        scrub_.reset();
        player_.reset();
    }
    CloseHandle(wakeEv_);
    CloseHandle(infoEv_);
}

// ---------------------------------------------------------------------------
// 启动

int App::run(HINSTANCE inst, const std::wstring& path, const std::wstring& script) {
    inst_ = inst;
    renderer_.prepareAsync();  // 后台建 D3D 设备
    loadSettings();
    // 播放器不需要文字输入：关掉本线程的输入法。否则窗口第一次激活时要加载输入法框架，
    // ShowWindow 会多卡几十毫秒（也免得中文输入法吞掉空格等快捷键）
    ImmDisableIME(0);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof wc;
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = wndProc;
    wc.hInstance = inst;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    wc.lpszClassName = kClass;
    RegisterClassExW(&wc);
    hwnd_ = CreateWindowExW(0, kClass, L"Flux", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, 0, 960, 540,
                            nullptr, nullptr, inst, this);
    if (!hwnd_) return 1;
    BOOL dark = TRUE;
    DwmSetWindowAttribute(hwnd_, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof dark);
    DragAcceptFiles(hwnd_, TRUE);

    trace(L"window created at %.1f ms", msSinceProcessStart());
    if (!path.empty()) {
        openFile(path);
        // 等一小会儿流信息，按视频尺寸开窗口，免得先开一个默认大小再跳
        WaitForSingleObject(infoEv_, 60);
    }
    fitWindowToVideo(true);
    {
        std::lock_guard lk(metrics_.mu);
        metrics_.windowShown = msSinceProcessStart();
    }
    trace(L"window shown at %.1f ms since process start", metrics_.windowShown);

    renderTh_ = std::thread([this] { renderLoop(); });
    if (!script.empty()) startScript(script);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return int(msg.wParam);
}

void App::openFile(const std::wstring& path) {
    double t0 = nowMs();
    path_ = path;
    ResetEvent(infoEv_);
    {
        std::lock_guard lk(playerMu_);
        scrub_.reset();
        player_.reset();
        error_.clear();
        Player::Callbacks cb;
        cb.onInfo = [this] {
            SetEvent(infoEv_);
            PostMessageW(hwnd_, WM_APP_INFO, 0, 0);
        };
        cb.onReady = [this] { PostMessageW(hwnd_, WM_APP_READY, 0, 0); };
        cb.onWake = [this] { wakeRender(); };
        cb.onError = [this](const std::string& e) {
            {
                std::lock_guard lk(uiMu_);
                error_ = e;
            }
            PostMessageW(hwnd_, WM_APP_ERROR, 0, 0);
            wakeRender();
        };
        player_ = std::make_unique<Player>(&gpu_, renderer_.preparedEvent(), std::move(cb));
        player_->setVolume(muted_ ? 0.0f : volume_ * volume_);
        player_->open(path, false);
    }
    scrubShowing_ = false;
    dragging_ = false;
    firstFrameShown_ = false;
    std::wstring name = path;
    if (size_t s = path.find_last_of(L'\\'); s != std::wstring::npos) name = path.substr(s + 1);
    SetWindowTextW(hwnd_, (name + L" - Flux").c_str());
    {
        std::lock_guard ul(uiMu_);
        title_ = name;
    }
    trace(L"openFile %ls (%.1f ms to start)", path.c_str(), nowMs() - t0);
    wakeRender();
}

void App::onPlayerReady() {
    std::lock_guard lk(playerMu_);
    if (!player_ || !player_->ready() || scrub_) return;
    if (const AVCodecParameters* par = player_->videoPar()) {
        scrub_ = std::make_unique<Scrubber>(&gpu_, [this] { wakeRender(); });
        scrub_->start(path_, par, player_->info());
    }
}

// 按视频尺寸（物理像素 1:1，放不下就等比缩小到工作区 85%）调整窗口并居中
void App::fitWindowToVideo(bool show) {
    if (fullscreen_ || userSized_) {
        if (show) ShowWindow(hwnd_, SW_SHOWNORMAL);
        return;
    }
    HMONITOR mon = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof mi;
    GetMonitorInfoW(mon, &mi);
    const RECT wa = mi.rcWork;
    const UINT dpi = GetDpiForWindow(hwnd_);
    const double k = dpi / 96.0;
    double vw = 960 * k, vh = 540 * k;
    {
        std::lock_guard lk(playerMu_);
        if (player_ && player_->infoReady() && player_->info().w > 0) {
            const MediaInfo& m = player_->info();
            // 按逻辑像素算（随系统缩放放大），高 DPI 屏上 720P 不会缩成一小块
            vw = m.w * av_q2d(m.sar) * k;
            vh = m.h * k;
        }
    }
    const double maxW = (wa.right - wa.left) * 0.85, maxH = (wa.bottom - wa.top) * 0.85;
    double s = std::min({1.0, maxW / vw, maxH / vh});
    if (vw * s < 640 * k) s = std::min({640 * k / vw, maxW / vw, maxH / vh});  // 太小的视频放大到好操作的尺寸
    RECT r{0, 0, LONG(vw * s + 0.5), LONG(vh * s + 0.5)};
    AdjustWindowRectExForDpi(&r, WS_OVERLAPPEDWINDOW, FALSE, 0, dpi);
    const int w = r.right - r.left, h = r.bottom - r.top;
    SetWindowPos(hwnd_, nullptr, wa.left + ((wa.right - wa.left) - w) / 2, wa.top + ((wa.bottom - wa.top) - h) / 2, w,
                 h, SWP_NOZORDER | SWP_NOACTIVATE);
    if (show) ShowWindow(hwnd_, SW_SHOWNORMAL);
}

// 读系统标题栏的按钮尺寸（当前窗口实际的，含 DPI）和标题字体，全屏顶栏照着画
void App::readCaptionMetrics() {
    const float k = k_;
    RECT r{};
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd_, DWMWA_CAPTION_BUTTON_BOUNDS, &r, sizeof r)) && r.bottom > r.top &&
        r.right - r.left > 0) {
        captionH_ = float(r.bottom - r.top) / k;
        captionBtnW_ = float(r.right - r.left) / 3 / k;  // 最小化、最大化、关闭三个按钮
    }
    NONCLIENTMETRICSW ncm{};
    ncm.cbSize = sizeof ncm;
    if (SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof ncm, &ncm, 0, 96)) {
        std::lock_guard ul(uiMu_);
        captionFace_ = ncm.lfCaptionFont.lfFaceName;
        captionFontPx_ = float(std::abs(ncm.lfCaptionFont.lfHeight));
        if (captionFontPx_ < 8) captionFontPx_ = 12;
    }
    captionFontDirty_ = true;
    trace(L"caption: buttons %.1f x %.1f (logical), font %ls %.0f px", captionBtnW_.load(), captionH_.load(),
          captionFace_.c_str(), captionFontPx_);
}

void App::toggleFullscreen() {
    DWORD style = DWORD(GetWindowLongPtrW(hwnd_, GWL_STYLE));
    if (!fullscreen_) {
        readCaptionMetrics();  // 趁窗口还有系统标题栏，量一下它
        savedPlacement_.length = sizeof savedPlacement_;
        GetWindowPlacement(hwnd_, &savedPlacement_);
        MONITORINFO mi{};
        mi.cbSize = sizeof mi;
        GetMonitorInfoW(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST), &mi);
        SetWindowLongPtrW(hwnd_, GWL_STYLE, (style & ~WS_OVERLAPPEDWINDOW) | WS_POPUP);
        SetWindowPos(hwnd_, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        fullscreen_ = true;
    } else {
        SetWindowLongPtrW(hwnd_, GWL_STYLE, (style & ~WS_POPUP) | WS_OVERLAPPEDWINDOW);
        SetWindowPlacement(hwnd_, &savedPlacement_);
        SetWindowPos(hwnd_, nullptr, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        fullscreen_ = false;
    }
    wakeRender();
}

void App::seekBy(double delta) {
    std::lock_guard lk(playerMu_);
    if (!player_ || !player_->ready() || dragging_) return;
    const MediaInfo& m = player_->info();
    if (m.duration <= 0) return;
    const double now = nowMs();
    // 连按（上一次 0.8 秒内）：新画面可能还没出来，位置以上一次的目标为准
    const double base = now - keySeekAt_ < 800 ? keySeekTarget_ : player_->position(now / 1000.0);
    const double t = std::clamp(base + delta, m.startTime, m.startTime + std::max(0.0, m.duration - 0.1));
    keySeekAt_ = now;
    keySeekTarget_ = t;
    player_->seek(t, true);
    lastMouseMove_ = now;  // 亮出控制栏，看得到时间
    noteInput();
}

void App::togglePlay() {
    std::lock_guard lk(playerMu_);
    if (!player_ || !player_->ready() || dragging_) return;
    player_->setPaused(!player_->paused());
    noteInput();
}

void App::noteInput() {
    inputAt_ = nowMs();
    wakeRender();
}

// ---------------------------------------------------------------------------
// 进度条与拖动

// 进度条在底边上方 64px，按钮行中线在底边上方 32px（离边缘留出余量，手不会滑出窗口）
App::Bar App::bar() const {
    const float k = k_, w = float(clientW_), h = float(clientH_);
    Bar b;
    b.left = std::round(20 * k);
    b.right = w - std::round(20 * k);
    b.y = h - std::round(64 * k);
    b.hitTop = b.y - 12 * k;  // 进度条只有 4px 粗，点击区域上下各放宽 12px
    b.hitBottom = b.y + 12 * k;
    return b;
}

D2D1_RECT_F App::buttonRect(Btn btn) const {
    const float k = k_, s = std::round(36 * k);
    const float cy = float(clientH_) - std::round(32 * k);
    Bar b = bar();
    const float r = b.right + std::round(8 * k);  // 右边图标视觉上对齐进度条右端
    // 左：播放、时间；右：音量按钮、音量条、全屏
    const float volW = std::round(80 * k) + 2 * std::round(6 * k);  // 音量条连同两侧间距
    float x = 0;
    switch (btn) {
    case BtnPlay: x = b.left - std::round(8 * k); break;  // 左下，图标视觉上对齐进度条左端
    case BtnVolume: x = r - 2 * s - volW; break;
    case BtnFullscreen: x = r - s; break;
    case BtnMinimize:
    case BtnRestore:
    case BtnClose: {  // 全屏顶栏右上角：最小化、退出全屏、关闭，尺寸同系统标题栏按钮
        const float bw = std::round(captionBtnW_.load() * k), bh = topBarHeight();
        const float right = float(clientW_) - (btn == BtnClose ? 0 : btn == BtnRestore ? bw : 2 * bw);
        return D2D1::RectF(right - bw, 0, right, bh);
    }
    default: return D2D1::RectF(0, 0, 0, 0);
    }
    return D2D1::RectF(x, cy - s / 2, x + s, cy + s / 2);
}

App::Btn App::buttonAt(float x, float y) const {
    for (Btn b : {BtnPlay, BtnVolume, BtnFullscreen, BtnMinimize, BtnRestore, BtnClose}) {
        if (b >= BtnMinimize && !fullscreen_) continue;  // 顶栏按钮只在全屏时有
        D2D1_RECT_F r = buttonRect(b);
        if (x >= r.left && x < r.right && y >= r.top && y < r.bottom) return b;
    }
    return BtnNone;
}

void App::clickButton(Btn b) {
    switch (b) {
    case BtnPlay: togglePlay(); break;
    case BtnVolume: toggleMute(); break;
    case BtnFullscreen: toggleFullscreen(); break;
    case BtnMinimize: ShowWindow(hwnd_, SW_MINIMIZE); break;
    case BtnRestore: toggleFullscreen(); break;
    case BtnClose: PostMessageW(hwnd_, WM_CLOSE, 0, 0); break;
    default: break;
    }
}

D2D1_RECT_F App::volTrack() const {
    const float k = k_;
    D2D1_RECT_F r = buttonRect(BtnVolume);
    const float cy = (r.top + r.bottom) / 2, x0 = r.right + std::round(6 * k);
    return D2D1::RectF(x0, cy - 2 * k, x0 + std::round(80 * k), cy + 2 * k);
}

bool App::volHit(float x, float y) const {
    const float k = k_;
    D2D1_RECT_F t = volTrack();
    const float cy = (t.top + t.bottom) / 2;
    return x >= t.left - 6 * k && x <= t.right + 6 * k && y >= cy - 14 * k && y <= cy + 14 * k;
}

float App::volFromX(float x) const {
    D2D1_RECT_F t = volTrack();
    return std::clamp((x - t.left) / std::max(1.f, t.right - t.left), 0.f, 1.f);
}

// ---------------------------------------------------------------------------
// 音量、设置、链接

void App::applyVolume() {
    std::lock_guard lk(playerMu_);
    if (player_) player_->setVolume(muted_ ? 0.0f : volume_ * volume_);
}

void App::setVolume(float v) {
    volume_ = std::clamp(v, 0.0f, 1.0f);
    muted_ = false;
    applyVolume();
    noteInput();
}

void App::toggleMute() {
    muted_ = !muted_;
    if (!muted_ && volume_ < 0.01f) volume_ = 0.5f;  // 音量拉到 0 再点：恢复到一半
    applyVolume();
    noteInput();
}

static const wchar_t kSettingsKey[] = L"Software\\Flux\\Settings";

void App::loadSettings() {
    DWORD v = 0, sz = sizeof v;
    if (RegGetValueW(HKEY_CURRENT_USER, kSettingsKey, L"Volume", RRF_RT_REG_DWORD, nullptr, &v, &sz) == ERROR_SUCCESS)
        volume_ = std::min<DWORD>(v, 100) / 100.0f;
    sz = sizeof v;
    if (RegGetValueW(HKEY_CURRENT_USER, kSettingsKey, L"Muted", RRF_RT_REG_DWORD, nullptr, &v, &sz) == ERROR_SUCCESS)
        muted_ = v != 0;
}

void App::saveSettings() {
    DWORD v = DWORD(std::lround(volume_ * 100)), m = muted_ ? 1 : 0;
    RegSetKeyValueW(HKEY_CURRENT_USER, kSettingsKey, L"Volume", REG_DWORD, &v, sizeof v);
    RegSetKeyValueW(HKEY_CURRENT_USER, kSettingsKey, L"Muted", REG_DWORD, &m, sizeof m);
}

double App::fracToSec(double frac) const {
    // 调用方持有 playerMu_
    const MediaInfo& m = player_->info();
    return m.startTime + std::clamp(frac, 0.0, 1.0) * m.duration;
}

void App::beginDrag(double frac) {
    std::lock_guard lk(playerMu_);
    if (!player_ || !player_->ready() || !scrub_ || player_->info().duration <= 0) return;
    wasPaused_ = player_->paused();
    player_->setPaused(true);
    scrub_->resetShown();
    dragging_ = true;
    scrubShowing_ = true;
    dragHist_.clear();
    lastPrecise_ = false;
    if (!scriptMode_) SetCapture(hwnd_);  // 脚本模式下窗口多半不在前台，捕获会被系统立即收回
    double pos = fracToSec(frac);
    dragHist_.push_back({nowMs(), pos});
    dragPos_ = pos;
    lastPrecise_ = true;  // 按下的那一下就要精确帧
    scrub_->request(pos, ScrubMode::Exact);
    scrubGenFloor_ = scrub_->latestGen();
    {
        std::lock_guard ml(metrics_.mu);
        ++metrics_.scrubRequests;
    }
    SetTimer(hwnd_, TIMER_IDLE, UINT(kIdleMs), nullptr);
    noteInput();
}

void App::dragTo(double frac) {
    std::lock_guard lk(playerMu_);
    if (!dragging_ || !scrub_) return;
    double now = nowMs();
    double pos = fracToSec(frac);
    if (pos == dragPos_.load()) return;
    // 拖动速度：最近 80ms 的平均（媒体秒 / 真实秒）
    dragHist_.push_back({now, pos});
    while (dragHist_.size() > 2 && now - dragHist_.front().t > 80) dragHist_.erase(dragHist_.begin());
    double speed = 0;
    if (dragHist_.size() >= 2) {
        const Sample &a = dragHist_.front(), &b = dragHist_.back();
        if (b.t > a.t) speed = std::fabs(b.pos - a.pos) / ((b.t - a.t) / 1000.0);
    }
    lastPrecise_ = false;  // 停顿时补发 Exact
    dragPos_ = pos;
    scrub_->request(pos, modeForSpeed(speed));
    {
        std::lock_guard ml(metrics_.mu);
        ++metrics_.scrubRequests;
    }
    SetTimer(hwnd_, TIMER_IDLE, UINT(kIdleMs), nullptr);  // 重新计时：停顿 60ms 补精确帧
    noteInput();
}

void App::onIdleTimer() {
    KillTimer(hwnd_, TIMER_IDLE);
    std::lock_guard lk(playerMu_);
    if (!dragging_ || !scrub_ || lastPrecise_) return;
    lastPrecise_ = true;
    scrub_->request(dragPos_, ScrubMode::Exact);
    std::lock_guard ml(metrics_.mu);
    ++metrics_.scrubRequests;
}

void App::endDrag() {
    if (!dragging_) return;
    dragging_ = false;  // 先清标志：ReleaseCapture 会同步发 WM_CAPTURECHANGED，不能再进来一次
    KillTimer(hwnd_, TIMER_IDLE);
    if (GetCapture() == hwnd_) ReleaseCapture();
    std::lock_guard lk(playerMu_);
    if (!player_) return;
    releaseSerial_ = player_->serial();
    releaseAt_ = nowMs();
    // 精确 seek；seek 生效后再恢复拖动前的播放 / 暂停状态
    player_->seek(dragPos_, true, wasPaused_ ? 1 : 0);
    if (scrub_) scrub_->cancel();
    noteInput();
}

// ---------------------------------------------------------------------------
// 消息

LRESULT CALLBACK App::wndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(l);
        SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        reinterpret_cast<App*>(cs->lpCreateParams)->hwnd_ = h;
    }
    auto* app = reinterpret_cast<App*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    return app ? app->handle(m, w, l) : DefWindowProcW(h, m, w, l);
}

LRESULT App::handle(UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_CREATE:
        k_ = GetDpiForWindow(hwnd_) / 96.0f;
        return 0;
    case WM_SIZE:
        clientW_ = std::max(1, int(LOWORD(l)));
        clientH_ = std::max(1, int(HIWORD(l)));
        wakeRender();
        return 0;
    case WM_EXITSIZEMOVE:
        userSized_ = true;  // 用户自己调过大小 / 位置，换文件时不再自动改
        return 0;
    case WM_DPICHANGED: {
        k_ = HIWORD(w) / 96.0f;
        auto* r = reinterpret_cast<RECT*>(l);
        SetWindowPos(hwnd_, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(hwnd_, &ps);
        EndPaint(hwnd_, &ps);
        wakeRender();
        return 0;
    }
    case WM_MOUSEMOVE: {
        float x = float(GET_X_LPARAM(l)), y = float(GET_Y_LPARAM(l));
        lastMouseMove_ = nowMs();
        if (dragging_) {
            Bar b = bar();
            dragTo((x - b.left) / std::max(1.f, b.right - b.left));
            return 0;
        }
        if (volDragging_) {
            setVolume(volFromX(x));
            return 0;
        }
        Bar b = bar();
        bool hover = y >= b.hitTop && y <= b.hitBottom && x >= b.left - 8 && x <= b.right + 8;
        int btn = buttonAt(x, y);
        bool hv = volHit(x, y);
        bool ht = fullscreen_ && y < topBarHeight() + 12 * k_;  // 顶部一带（略宽于顶栏）
        if (hover != hoverBar_ || btn != hoverBtn_ || hv != hoverVol_ || ht != hoverTop_) {
            hoverBar_ = hover;
            hoverBtn_ = btn;
            hoverVol_ = hv;
            hoverTop_ = ht;
            noteInput();
        } else {
            wakeRender();  // 控件可能要重新显示
        }
        TRACKMOUSEEVENT tme{};
        tme.cbSize = sizeof tme;
        tme.dwFlags = TME_LEAVE;
        tme.hwndTrack = hwnd_;
        if (!scriptMode_) TrackMouseEvent(&tme);  // 脚本模式里真实光标不在窗口上，会立刻收到 WM_MOUSELEAVE
        return 0;
    }
    case WM_MOUSELEAVE:
        if (hoverBar_ || hoverBtn_ != BtnNone || hoverVol_ || hoverTop_) {
            hoverBar_ = false;
            hoverBtn_ = BtnNone;
            hoverVol_ = false;
            hoverTop_ = false;
            noteInput();
        }
        return 0;
    case WM_LBUTTONDOWN: {
        float x = float(GET_X_LPARAM(l)), y = float(GET_Y_LPARAM(l));
        if (Btn btn = buttonAt(x, y)) {
            clickButton(btn);
            return 0;
        }
        if (volHit(x, y)) {
            volDragging_ = true;
            SetCapture(hwnd_);
            setVolume(volFromX(x));
            return 0;
        }
        Bar b = bar();
        if (y >= b.hitTop && y <= b.hitBottom && x >= b.left - 8 && x <= b.right + 8)
            beginDrag((x - b.left) / std::max(1.f, b.right - b.left));
        return 0;
    }
    case WM_LBUTTONUP:
        if (volDragging_) {
            volDragging_ = false;
            if (GetCapture() == hwnd_) ReleaseCapture();
            noteInput();
        }
        endDrag();
        return 0;
    case WM_CAPTURECHANGED:
        volDragging_ = false;
        if (dragging_ && reinterpret_cast<HWND>(l) != hwnd_) endDrag();
        return 0;
    case WM_MOUSEWHEEL:  // 滚轮调音量，一格 5%
        lastMouseMove_ = nowMs();
        setVolume((muted_ ? 0.0f : volume_.load()) + 0.05f * float(GET_WHEEL_DELTA_WPARAM(w)) / WHEEL_DELTA);
        return 0;
    case WM_LBUTTONDBLCLK: {
        float x = float(GET_X_LPARAM(l)), y = float(GET_Y_LPARAM(l));
        if (Btn btn = buttonAt(x, y)) clickButton(btn);  // 快速点两下按钮 = 点两次，不算双击画面
        else if (volHit(x, y)) setVolume(volFromX(x));
        else if (y < bar().hitTop) toggleFullscreen();
        return 0;
    }
    case WM_KEYDOWN:
        switch (w) {
        case VK_SPACE:
            togglePlay();
            return 0;
        case VK_ESCAPE:
            if (fullscreen_) toggleFullscreen();
            return 0;
        case VK_F11:
        case VK_RETURN:
            toggleFullscreen();
            return 0;
        case 'W':
            if (GetKeyState(VK_CONTROL) < 0) DestroyWindow(hwnd_);
            return 0;
        case VK_LEFT:
        case VK_RIGHT: {
            const double step = GetKeyState(VK_CONTROL) < 0 ? 30.0 : 5.0;
            seekBy(w == VK_LEFT ? -step : step);
            return 0;
        }
        case VK_UP:
        case VK_DOWN:
            lastMouseMove_ = nowMs();  // 顺便亮出控件，看得到音量条
            setVolume((muted_ ? 0.0f : volume_.load()) + (w == VK_UP ? 0.05f : -0.05f));
            return 0;
        case 'M':
            lastMouseMove_ = nowMs();
            toggleMute();
            return 0;
        }
        break;
    case WM_TIMER:
        if (w == TIMER_IDLE) onIdleTimer();
        else if (w == TIMER_SCRIPT) scriptTick();
        return 0;
    case WM_DROPFILES: {
        auto drop = reinterpret_cast<HDROP>(w);
        wchar_t buf[32768];
        if (DragQueryFileW(drop, 0, buf, 32768)) {
            userSized_ = false;
            openFile(buf);
        }
        DragFinish(drop);
        return 0;
    }
    case WM_APP_INFO:
        if (IsWindowVisible(hwnd_)) fitWindowToVideo(false);
        return 0;
    case WM_APP_READY:
        onPlayerReady();
        return 0;
    case WM_APP_ERROR:
        wakeRender();
        return 0;
    case WM_DESTROY:
        saveSettings();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd_, m, w, l);
}

// ---------------------------------------------------------------------------
// 渲染线程

void App::ensureOverlayResources(ID2D1DeviceContext* dc) {
    const float k = k_;
    if (brush_ && resK_ == k && shadeH_ == float(clientH_) && !captionFontDirty_) return;
    captionFontDirty_ = false;
    resK_ = k;
    shadeH_ = float(clientH_);
    if (!brush_) dc->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &brush_);
    // 底部渐变遮罩，让白色进度条在亮画面上也看得清
    D2D1_GRADIENT_STOP stops[2] = {{0, D2D1::ColorF(0, 0, 0, 0)}, {1, D2D1::ColorF(0, 0, 0, 0.55f)}};
    ComPtr<ID2D1GradientStopCollection> coll;
    dc->CreateGradientStopCollection(stops, 2, &coll);
    const float h = float(clientH_);
    shade_.Reset();
    topShade_.Reset();
    {
        D2D1_GRADIENT_STOP ts[2] = {{0, D2D1::ColorF(0, 0, 0, 0.6f)}, {1, D2D1::ColorF(0, 0, 0, 0)}};
        ComPtr<ID2D1GradientStopCollection> tc;
        dc->CreateGradientStopCollection(ts, 2, &tc);
        dc->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, 0),
                                                                          D2D1::Point2F(0, topBarHeight() * 1.8f)),
                                      tc.Get(), &topShade_);
    }
    dc->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, h - 120 * k), D2D1::Point2F(0, h)),
                                  coll.Get(), &shade_);
    timeFont_.Reset();
    msgFont_.Reset();
    renderer_.dwrite()->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                                         DWRITE_FONT_STRETCH_NORMAL, 13 * k, L"zh-CN", &timeFont_);
    renderer_.dwrite()->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                         DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 15 * k, L"zh-CN",
                                         &msgFont_);
    if (msgFont_) {
        msgFont_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        msgFont_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
    if (timeFont_) timeFont_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    tagFont_.Reset();  // 分辨率标签：小号半粗
    renderer_.dwrite()->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL,
                                         DWRITE_FONT_STRETCH_NORMAL, 10.5f * k, L"zh-CN", &tagFont_);
    if (tagFont_) {
        tagFont_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        tagFont_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
    glyphFont_.Reset();  // 系统标题栏按钮的图标字体，10 逻辑像素
    renderer_.dwrite()->CreateTextFormat(L"Segoe MDL2 Assets", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                         DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 10 * k, L"zh-CN",
                                         &glyphFont_);
    if (glyphFont_) {
        glyphFont_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        glyphFont_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
    appIcon_.Reset();  // 程序图标（16 逻辑像素那一档），经 WIC 转成 D2D 位图
    {
        const int is = int(std::round(16 * k));
        if (HICON hi = static_cast<HICON>(LoadImageW(inst_, MAKEINTRESOURCEW(IDI_APP), IMAGE_ICON, is, is, 0))) {
            ComPtr<IWICImagingFactory> wic;
            ComPtr<IWICBitmap> wb;
            ComPtr<IWICFormatConverter> cv;
            if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
                SUCCEEDED(wic->CreateBitmapFromHICON(hi, &wb)) && SUCCEEDED(wic->CreateFormatConverter(&cv)) &&
                SUCCEEDED(cv->Initialize(wb.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0,
                                         WICBitmapPaletteTypeCustom)))
                dc->CreateBitmapFromWicBitmap(cv.Get(), nullptr, &appIcon_);
            DestroyIcon(hi);
        }
    }
    titleFont_.Reset();
    std::wstring face;
    float fpx;
    {
        std::lock_guard ul(uiMu_);
        face = captionFace_;
        fpx = captionFontPx_;
    }
    renderer_.dwrite()->CreateTextFormat(face.c_str(), nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                                         DWRITE_FONT_STRETCH_NORMAL, fpx * k, L"zh-CN", &titleFont_);
    if (titleFont_) {
        titleFont_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        titleFont_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        DWRITE_TRIMMING tr{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
        ComPtr<IDWriteInlineObject> ell;
        renderer_.dwrite()->CreateEllipsisTrimmingSign(titleFont_.Get(), &ell);
        titleFont_->SetTrimming(&tr, ell.Get());  // 文件名太长用省略号收尾
    }
    if (!icPlay_) {  // SVG 图标与 DPI 无关，建一次
        ComPtr<ID2D1DeviceContext5> dc5;
        if (SUCCEEDED(dc->QueryInterface(IID_PPV_ARGS(&dc5)))) {
            icPlay_ = loadSvg(dc5.Get(), resourceText(IDR_UI_PLAY), "#FFFFFF");
            icPause_ = loadSvg(dc5.Get(), resourceText(IDR_UI_PAUSE), "#FFFFFF");
            icFull_ = loadSvg(dc5.Get(), resourceText(IDR_UI_FULLSCREEN), "#FFFFFF");
            icFullExit_ = loadSvg(dc5.Get(), resourceText(IDR_UI_FULLSCREEN_EXIT), "#FFFFFF");
            icVolHigh_ = loadSvg(dc5.Get(), resourceText(IDR_UI_VOLUME_HIGH), "#FFFFFF");
            icVolLow_ = loadSvg(dc5.Get(), resourceText(IDR_UI_VOLUME_LOW), "#FFFFFF");
            icVolMute_ = loadSvg(dc5.Get(), resourceText(IDR_UI_VOLUME_MUTE), "#FFFFFF");
            icMin_ = loadSvg(dc5.Get(), resourceText(IDR_UI_MINIMIZE), "#FFFFFF");
            icClose_ = loadSvg(dc5.Get(), resourceText(IDR_UI_CLOSE), "#FFFFFF");
        }
    }
}

void App::drawMessage(ID2D1DeviceContext* dc, const std::wstring& text) {
    if (!msgFont_ || text.empty()) return;
    const float k = k_, w = float(clientW_), h = float(clientH_);
    const float bw = std::min(w - 40 * k, std::max(160 * k, float(text.size()) * 15 * k + 56 * k)), bh = 44 * k;
    D2D1_RECT_F r = D2D1::RectF((w - bw) / 2, (h - bh) / 2, (w + bw) / 2, (h + bh) / 2);
    brush_->SetColor(D2D1::ColorF(0, 0, 0, 0.55f));
    dc->FillRoundedRectangle(D2D1::RoundedRect(r, 7 * k, 7 * k), brush_.Get());
    brush_->SetColor(D2D1::ColorF(1, 1, 1, 0.9f));
    dc->DrawText(text.c_str(), UINT32(text.size()), msgFont_.Get(), r, brush_.Get());
}

void App::drawOverlay(ID2D1DeviceContext* dc, const OverlayState& st) {
    ensureOverlayResources(dc);
    const float k = k_, w = float(clientW_), h = float(clientH_);
    ComPtr<ID2D1DeviceContext5> dc5;
    dc->QueryInterface(IID_PPV_ARGS(&dc5));

    // 全屏顶栏：照着系统（深色）标题栏画——纯黑底、左边程序图标 + “文件名 - Flux”，
    // 右边按钮用系统标题栏自己的图标字体 Segoe MDL2 Assets（最小化 E921 / 还原 E923 / 关闭 E8BB），
    // 尺寸和字体也取自系统（readCaptionMetrics）。真正全屏的窗口没有系统标题栏，临时加回来会把整个画面往下挤
    if (st.topBar) {
        const float tb = topBarHeight();
        brush_->SetColor(D2D1::ColorF(0, 0, 0, 1));
        dc->FillRectangle(D2D1::RectF(0, 0, w, tb), brush_.Get());
        static const wchar_t glyphs[] = {0xE921, 0xE923, 0xE8BB};
        int gi = 0;
        for (Btn id : {BtnMinimize, BtnRestore, BtnClose}) {
            D2D1_RECT_F r = buttonRect(id);
            const bool hot = hoverBtn_ == id;
            if (hot) {  // 系统深色标题栏：普通按钮悬停浅灰，关闭悬停红底
                brush_->SetColor(id == BtnClose ? D2D1::ColorF(0xE81123) : D2D1::ColorF(1, 1, 1, 0.1f));
                dc->FillRectangle(r, brush_.Get());
            }
            brush_->SetColor(D2D1::ColorF(1, 1, 1, 1));
            if (glyphFont_) dc->DrawText(&glyphs[gi], 1, glyphFont_.Get(), r, brush_.Get());
            ++gi;
        }
        float tx = 8 * k;
        if (appIcon_) {  // 程序图标，16 逻辑像素，和系统一样
            const float is = std::round(16 * k), iy = std::round((tb - is) / 2);
            dc->DrawBitmap(appIcon_.Get(), D2D1::RectF(tx, iy, tx + is, iy + is));
            tx += is + 10 * k;  // 图标和标题之间留出间隔
        }
        std::wstring t;
        {
            std::lock_guard ul(uiMu_);
            t = title_ + L" - Flux";
        }
        if (titleFont_) {
            brush_->SetColor(D2D1::ColorF(1, 1, 1, 1));
            const float right = buttonRect(BtnMinimize).left - 8 * k;
            dc->DrawText(t.c_str(), UINT32(t.size()), titleFont_.Get(), D2D1::RectF(tx, 0, right, tb), brush_.Get());
        }
    }

    if (!st.controls) return;
    dc->FillRectangle(D2D1::RectF(0, h - 120 * k, w, h), shade_.Get());

    // 进度条：粗细固定 4px，悬停不变；拖动中显示一个小圆点标出位置
    if (st.dur > 0) {
        Bar b = bar();
        const float th = 4 * k, r = th / 2, span = b.right - b.left;
        const float px = b.left + span * float(std::clamp(st.pos / st.dur, 0.0, 1.0));
        brush_->SetColor(D2D1::ColorF(1, 1, 1, 0.28f));
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(b.left, b.y - r, b.right, b.y + r), r, r), brush_.Get());
        brush_->SetColor(D2D1::ColorF(1, 1, 1, 0.95f));
        if (px > b.left)
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(b.left, b.y - r, px, b.y + r), r, r), brush_.Get());
        if (dragging_) dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(px, b.y), 6 * k, 6 * k), brush_.Get());
    }

    // 按钮：悬停时垫一块 7px 圆角的浅色底（与 Flick / Folio 同一圆角）
    auto button = [&](Btn id, ID2D1SvgDocument* icon) {
        D2D1_RECT_F r = buttonRect(id);
        if (hoverBtn_ == id) {
            brush_->SetColor(D2D1::ColorF(1, 1, 1, 0.16f));
            dc->FillRoundedRectangle(D2D1::RoundedRect(r, 7 * k, 7 * k), brush_.Get());
        }
        const float is = std::round(22 * k), cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
        const float x = std::round(cx - is / 2), y = std::round(cy - is / 2);
        if (dc5 && icon) drawSvg(dc5.Get(), icon, D2D1::RectF(x, y, x + is, y + is));
    };
    const float vol = muted_ ? 0.0f : volume_.load();
    button(BtnPlay, st.paused ? icPlay_.Get() : icPause_.Get());
    button(BtnVolume, vol <= 0.001f ? icVolMute_.Get() : vol < 0.5f ? icVolLow_.Get() : icVolHigh_.Get());
    button(BtnFullscreen, fullscreen_ ? icFullExit_.Get() : icFull_.Get());

    // 音量条：和进度条同样 4px，圆点常显（不随悬停变化）
    D2D1_RECT_F t = volTrack();
    const float vr = (t.bottom - t.top) / 2, vx = t.left + (t.right - t.left) * vol, vcy = (t.top + t.bottom) / 2;
    brush_->SetColor(D2D1::ColorF(1, 1, 1, 0.28f));
    dc->FillRoundedRectangle(D2D1::RoundedRect(t, vr, vr), brush_.Get());
    brush_->SetColor(D2D1::ColorF(1, 1, 1, 0.95f));
    if (vx > t.left) dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(t.left, t.top, vx, t.bottom), vr, vr), brush_.Get());
    dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(vx, vcy), 5 * k, 5 * k), brush_.Get());

    // 时间
    std::wstring text;
    if (st.dur > 0) {
        const bool hours = st.dur >= 3600;
        text = fmtTime(st.pos, hours) + L" / " + fmtTime(st.dur, hours);
    }
    D2D1_RECT_F pb = buttonRect(BtnPlay);
    if (!timeFont_ || text.empty()) return;
    const float tx = pb.right + 10 * k;
    // 文字按大写字母（数字）高度的中线对齐到按钮图标中线，而不是按行框居中（行框含下伸部，字会偏低）
    const float cy = std::round((pb.top + pb.bottom) / 2 - std::round(22 * k) / 2) + std::round(22 * k) / 2;
    auto capTop = [&](IDWriteTextLayout* l, float size) {
        l->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        DWRITE_LINE_METRICS lm{};
        UINT32 n = 0;
        l->GetLineMetrics(&lm, 1, &n);
        return std::round(cy - lm.baseline + capHeightEm(renderer_.dwrite()) * size / 2);
    };
    ComPtr<IDWriteTextLayout> tl;
    renderer_.dwrite()->CreateTextLayout(text.c_str(), UINT32(text.size()), timeFont_.Get(), 300 * k, 40 * k, &tl);
    if (!tl) return;
    dc->DrawTextLayout(D2D1::Point2F(tx, capTop(tl.Get(), 13 * k)), tl.Get(), brush_.Get());

    // 分辨率标签：时间右边一个描边小圆角框（4K / 1080P …）
    if (!tagFont_ || !player_ || !player_->infoReady()) return;
    const std::wstring tag = resolutionTag(player_->info().w, player_->info().h);
    if (tag.empty()) return;
    DWRITE_TEXT_METRICS tm{};
    tl->GetMetrics(&tm);
    ComPtr<IDWriteTextLayout> gl;
    renderer_.dwrite()->CreateTextLayout(tag.c_str(), UINT32(tag.size()), tagFont_.Get(), 200 * k, 16 * k, &gl);
    if (!gl) return;
    DWRITE_TEXT_METRICS gm{};
    gl->GetMetrics(&gm);
    const float gw = std::round(gm.width + 10 * k), gh = std::round(16 * k);
    const float gx = std::round(tx + tm.width + 10 * k), gy = std::round(cy - gh / 2);
    const float sw = std::max(1.0f, std::round(k));
    const D2D1_RECT_F gr = D2D1::RectF(gx + sw / 2, gy + sw / 2, gx + gw - sw / 2, gy + gh - sw / 2);
    brush_->SetColor(D2D1::ColorF(1, 1, 1, 0.7f));
    dc->DrawRoundedRectangle(D2D1::RoundedRect(gr, 3 * k, 3 * k), brush_.Get(), sw);
    brush_->SetColor(D2D1::ColorF(1, 1, 1, 0.9f));
    dc->DrawTextLayout(D2D1::Point2F(gx + (gw - 200 * k) / 2, capTop(gl.Get(), 10.5f * k)), gl.Get(), brush_.Get());
}

void App::renderLoop() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);  // 截图（WIC）要用 COM
    timeBeginPeriod(1);
    WaitForSingleObject(renderer_.preparedEvent(), INFINITE);
    if (FAILED(renderer_.init(hwnd_, UINT(clientW_.load()), UINT(clientH_.load())))) {
        trace(L"renderer init failed");
        timeEndPeriod(1);
        CoUninitialize();
        return;
    }
    const double vsync = refreshPeriodSec();
    trace(L"display refresh %.2f Hz", 1.0 / vsync);
    uint64_t shownScrubGen = 0;
    double lastShownInput = 0;
    double lastFrameChange = 0;
    const VideoFrame* lastFramePtr = nullptr;

    while (!quit_) {
        // 播放中按垂直同步走；否则等事件（输入、新帧、控件自动隐藏的时间点）
        bool playing = false;
        {
            std::lock_guard lk(playerMu_);
            playing = player_ && player_->ready() && !player_->paused();
        }
        bool busy = playing || scrubShowing_;
        if (!busy) {
            DWORD timeout = 500;
            double sinceMove = nowMs() - lastMouseMove_;
            if (sinceMove < kHideMs) timeout = DWORD(kHideMs - sinceMove) + 5;
            WaitForSingleObject(wakeEv_, timeout);
        }
        if (quit_) break;
        WaitForSingleObject(renderer_.frameWaitable(), 100);

        if (int cw = clientW_, ch = clientH_; UINT(cw) != renderer_.width() || UINT(ch) != renderer_.height())
            renderer_.resize(UINT(cw), UINT(ch));

        std::lock_guard lk(playerMu_);
        const double now = nowMs();
        VFramePtr frame;
        double pos = 0, dur = 0;
        bool paused = true;
        bool fromScrub = false;
        Scrubber::Result sr;
        std::string err;
        {
            std::lock_guard ul(uiMu_);
            err = error_;
        }
        if (player_ && player_->ready()) {
            bool changed = false;
            VFramePtr main = player_->pick(now / 1000.0, vsync, &changed);
            const MediaInfo& mi = player_->info();
            dur = mi.duration;
            paused = player_->paused();
            pos = player_->position(now / 1000.0) - mi.startTime;
            if (scrubShowing_) {
                // 松手后：播放管线新位置的第一帧出来就切回
                if (!dragging_ && player_->serial() > releaseSerial_ && player_->hasCurrentFrame()) {
                    scrubShowing_ = false;
                    if (scrub_) scrub_->resetShown();
                    {
                        std::lock_guard gl(gpu_.mu);
                        renderer_.dropViewsExcept(main ? main->tex.Get() : nullptr);
                    }
                    std::lock_guard ml(metrics_.mu);
                    metrics_.release.push_back(now - releaseAt_);
                    trace(L"release -> first frame at new position: %.1f ms", now - releaseAt_.load());
                } else if (scrub_) {
                    sr = scrub_->latest();
                    // 只显示这次拖动发出的请求解出来的帧：预览解码器手里可能还留着上一次拖动的最后一帧，
                    // 新位置还没解出来时显示它会闪一下旧位置（这时继续显示当前播放画面）
                    if (sr.frame && sr.gen >= scrubGenFloor_) {
                        frame = sr.frame;
                        fromScrub = true;
                    }
                }
            }
            if (!fromScrub) {
                frame = main;
                if (frame && frame->serial != player_->serial() && player_->hasCurrentFrame()) {
                    std::lock_guard ml(metrics_.mu);
                    ++metrics_.staleFrames;
                }
            }
            if (scrubShowing_ || dragging_) pos = dragPos_ - mi.startTime;
        }

        const bool controls = paused || dragging_ || volDragging_ || hoverBar_ || hoverVol_ || hoverTop_ ||
                              hoverBtn_ != BtnNone ||
                              nowMs() - lastMouseMove_ < kHideMs;

        // 画
        RECT dst{0, 0, LONG(renderer_.width()), LONG(renderer_.height())};
        if (frame) {
            const double fw = frame->w * av_q2d(frame->sar), fh = frame->h;
            const double s = std::min(dst.right / fw, dst.bottom / fh);
            const LONG w = LONG(fw * s + 0.5), h = LONG(fh * s + 0.5);
            dst = RECT{(dst.right - w) / 2, (dst.bottom - h) / 2, (dst.right - w) / 2 + w, (dst.bottom - h) / 2 + h};
        }
        {
            std::lock_guard gl(gpu_.mu);
            bool blitted = frame && renderer_.blit(frame.get(), dst);
            ID2D1DeviceContext* dc = renderer_.dc();
            renderer_.beginDraw();
            if (!blitted) dc->Clear(D2D1::ColorF(0, 0, 0, 1));
            ensureOverlayResources(dc);
            drawOverlay(dc, OverlayState{pos, dur, paused, controls, fullscreen_ && (controls || hoverTop_)});
            if (!err.empty()) drawMessage(dc, L"无法打开：" + std::wstring(err.begin(), err.end()));
            renderer_.endDraw();
            {
                std::lock_guard sl(shotMu_);
                if (!shotPath_.empty()) {
                    bool ok = renderer_.saveBackbuffer(shotPath_);
                    trace(L"shot %ls: %ls", shotPath_.c_str(), ok ? L"ok" : L"FAILED");
                    shotPath_.clear();
                }
            }
            renderer_.present();
        }
        const double presented = nowMs();

        // 统计
        std::lock_guard ml(metrics_.mu);
        if (frame && !firstFrameShown_) {
            firstFrameShown_ = true;
            metrics_.firstFrame = msSinceProcessStart();
            trace(L"FIRST VIDEO FRAME presented at %.1f ms since process start (%ls decode)", metrics_.firstFrame,
                  player_ && player_->hwDecoding() ? L"hw" : L"sw");
        }
        if (fromScrub && sr.gen != shownScrubGen) {
            shownScrubGen = sr.gen;
            metrics_.scrub[int(sr.kind)].push_back(presented - sr.requestedAt);
            if (sr.kind == Scrubber::Kind::Precise) metrics_.scrubDecoded.push_back(sr.decoded);
        }
        if (double in = inputAt_; in > lastShownInput) {
            lastShownInput = in;
            metrics_.uiLatency.push_back(presented - in);
        }
        if (frame && !fromScrub && frame.get() != lastFramePtr) {
            if (lastFramePtr && playing && lastFrameChange > 0) metrics_.presentGap.push_back(presented - lastFrameChange);
            lastFrameChange = presented;
            ++metrics_.framesShown;
        }
        if (!playing) lastFrameChange = 0;
        lastFramePtr = frame.get();
    }
    timeEndPeriod(1);
    CoUninitialize();
}

}  // namespace fx

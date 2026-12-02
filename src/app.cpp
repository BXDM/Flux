#include "app.h"

#include <dwmapi.h>
#include <imm.h>
#include <shellapi.h>
#include <timeapi.h>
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
        player_->open(path, false);
    }
    scrubShowing_ = false;
    dragging_ = false;
    firstFrameShown_ = false;
    const wchar_t* name = wcsrchr(path.c_str(), L'\\');
    SetWindowTextW(hwnd_, (std::wstring(name ? name + 1 : path.c_str()) + L" - Flux").c_str());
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
            vw = m.w * av_q2d(m.sar);
            vh = m.h;
        }
    }
    const double maxW = (wa.right - wa.left) * 0.85, maxH = (wa.bottom - wa.top) * 0.85;
    double s = std::min({1.0, maxW / vw, maxH / vh});
    if (vw * s < 480 * k) s = 480 * k / vw;  // 太小的视频放大到能操作的尺寸
    RECT r{0, 0, LONG(vw * s + 0.5), LONG(vh * s + 0.5)};
    AdjustWindowRectExForDpi(&r, WS_OVERLAPPEDWINDOW, FALSE, 0, dpi);
    const int w = r.right - r.left, h = r.bottom - r.top;
    SetWindowPos(hwnd_, nullptr, wa.left + ((wa.right - wa.left) - w) / 2, wa.top + ((wa.bottom - wa.top) - h) / 2, w,
                 h, SWP_NOZORDER | SWP_NOACTIVATE);
    if (show) ShowWindow(hwnd_, SW_SHOWNORMAL);
}

void App::toggleFullscreen() {
    DWORD style = DWORD(GetWindowLongPtrW(hwnd_, GWL_STYLE));
    if (!fullscreen_) {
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

App::Bar App::bar() const {
    const float k = k_, w = float(clientW_), h = float(clientH_);
    Bar b;
    b.left = std::round(16 * k);
    b.right = w - std::round(16 * k);
    b.y = h - std::round(56 * k);
    b.hitTop = b.y - 14 * k;
    b.hitBottom = b.y + 10 * k;
    return b;
}

D2D1_RECT_F App::buttonRect(Btn btn) const {
    const float k = k_, s = std::round(32 * k);
    const float cy = float(clientH_) - std::round(24 * k);
    Bar b = bar();
    float x = btn == BtnPlay ? b.left - std::round(6 * k) : b.right + std::round(6 * k) - s;
    return D2D1::RectF(x, cy - s / 2, x + s, cy + s / 2);
}

App::Btn App::buttonAt(float x, float y) const {
    for (Btn b : {BtnPlay, BtnFullscreen}) {
        D2D1_RECT_F r = buttonRect(b);
        if (x >= r.left && x < r.right && y >= r.top && y < r.bottom) return b;
    }
    return BtnNone;
}

void App::clickButton(Btn b) {
    if (b == BtnPlay) togglePlay();
    else if (b == BtnFullscreen) toggleFullscreen();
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
        Bar b = bar();
        bool hover = y >= b.hitTop && y <= b.hitBottom && x >= b.left - 8 && x <= b.right + 8;
        int btn = buttonAt(x, y);
        if (hover != hoverBar_ || btn != hoverBtn_) {
            hoverBar_ = hover;
            hoverBtn_ = btn;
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
        if (hoverBar_ || hoverBtn_ != BtnNone) {
            hoverBar_ = false;
            hoverBtn_ = BtnNone;
            noteInput();
        }
        return 0;
    case WM_LBUTTONDOWN: {
        float x = float(GET_X_LPARAM(l)), y = float(GET_Y_LPARAM(l));
        if (Btn btn = buttonAt(x, y)) {
            clickButton(btn);
            return 0;
        }
        Bar b = bar();
        if (y >= b.hitTop && y <= b.hitBottom && x >= b.left - 8 && x <= b.right + 8)
            beginDrag((x - b.left) / std::max(1.f, b.right - b.left));
        return 0;
    }
    case WM_LBUTTONUP:
        endDrag();
        return 0;
    case WM_CAPTURECHANGED:
        if (dragging_ && reinterpret_cast<HWND>(l) != hwnd_) endDrag();
        return 0;
    case WM_LBUTTONDBLCLK: {
        float x = float(GET_X_LPARAM(l)), y = float(GET_Y_LPARAM(l));
        if (Btn btn = buttonAt(x, y)) clickButton(btn);  // 快速点两下按钮 = 点两次，不算双击画面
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
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd_, m, w, l);
}

// ---------------------------------------------------------------------------
// 渲染线程

void App::ensureOverlayResources(ID2D1DeviceContext* dc) {
    const float k = k_;
    if (brush_ && resK_ == k && shadeH_ == float(clientH_)) return;
    resK_ = k;
    shadeH_ = float(clientH_);
    if (!brush_) dc->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &brush_);
    // 底部渐变遮罩，让白色进度条在亮画面上也看得清
    D2D1_GRADIENT_STOP stops[2] = {{0, D2D1::ColorF(0, 0, 0, 0)}, {1, D2D1::ColorF(0, 0, 0, 0.55f)}};
    ComPtr<ID2D1GradientStopCollection> coll;
    dc->CreateGradientStopCollection(stops, 2, &coll);
    const float h = float(clientH_);
    shade_.Reset();
    dc->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, h - 96 * k), D2D1::Point2F(0, h)),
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
    if (!icPlay_) {  // SVG 图标与 DPI 无关，建一次
        ComPtr<ID2D1DeviceContext5> dc5;
        if (SUCCEEDED(dc->QueryInterface(IID_PPV_ARGS(&dc5)))) {
            icPlay_ = loadSvg(dc5.Get(), resourceText(IDR_UI_PLAY), "#FFFFFF");
            icPause_ = loadSvg(dc5.Get(), resourceText(IDR_UI_PAUSE), "#FFFFFF");
            icFull_ = loadSvg(dc5.Get(), resourceText(IDR_UI_FULLSCREEN), "#FFFFFF");
            icFullExit_ = loadSvg(dc5.Get(), resourceText(IDR_UI_FULLSCREEN_EXIT), "#FFFFFF");
        }
    }
}

void App::drawOverlay(ID2D1DeviceContext* dc, double pos, double dur, bool paused, bool controls) {
    ensureOverlayResources(dc);
    const float k = k_, w = float(clientW_), h = float(clientH_);
    if (!controls || dur <= 0) return;
    dc->FillRectangle(D2D1::RectF(0, h - 96 * k, w, h), shade_.Get());
    Bar b = bar();
    const bool active = hoverBar_ || dragging_;
    const float th = (active ? 6 : 4) * k;
    const float frac = float(std::clamp(pos / dur, 0.0, 1.0));
    const float px = b.left + (b.right - b.left) * frac;
    const float r = th / 2;
    brush_->SetColor(D2D1::ColorF(1, 1, 1, 0.28f));
    dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(b.left, b.y - th / 2, b.right, b.y + th / 2), r, r),
                             brush_.Get());
    brush_->SetColor(D2D1::ColorF(1, 1, 1, 0.95f));
    if (px > b.left)
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(b.left, b.y - th / 2, px, b.y + th / 2), r, r),
                                 brush_.Get());
    if (active) dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(px, b.y), 7 * k, 7 * k), brush_.Get());

    // 按钮：悬停时垫一块 7px 圆角的浅色底（与 Flick / Folio 同一圆角）
    ComPtr<ID2D1DeviceContext5> dc5;
    dc->QueryInterface(IID_PPV_ARGS(&dc5));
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
    button(BtnPlay, paused ? icPlay_.Get() : icPause_.Get());
    button(BtnFullscreen, fullscreen_ ? icFullExit_.Get() : icFull_.Get());

    const bool hours = dur >= 3600;
    std::wstring t = fmtTime(pos, hours) + L" / " + fmtTime(dur, hours);
    D2D1_RECT_F pr = buttonRect(BtnPlay);
    brush_->SetColor(D2D1::ColorF(1, 1, 1, 0.95f));
    if (timeFont_)
        dc->DrawText(t.c_str(), UINT32(t.size()), timeFont_.Get(),
                     D2D1::RectF(pr.right + 8 * k, pr.top, pr.right + 300 * k, pr.bottom), brush_.Get());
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
                    if (sr.frame) {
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

        const bool controls =
            paused || dragging_ || hoverBar_ || hoverBtn_ != BtnNone || nowMs() - lastMouseMove_ < kHideMs;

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
            if (!err.empty() && msgFont_) {
                std::wstring m = L"无法打开：" + std::wstring(err.begin(), err.end());
                brush_->SetColor(D2D1::ColorF(1, 1, 1, 0.8f));
                dc->DrawText(m.c_str(), UINT32(m.size()), msgFont_.Get(),
                             D2D1::RectF(0, 0, float(clientW_), float(clientH_)), brush_.Get());
            }
            drawOverlay(dc, pos, dur, paused, controls);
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

#include "urlinput.h"

#include <commctrl.h>
#include <dwmapi.h>

#include <wincodec.h>

#include <cwctype>

namespace fx {
namespace {

const wchar_t kClass[] = L"FluxUrlInput";
constexpr COLORREF kBg = RGB(0x2A, 0x2A, 0x2E);
constexpr COLORREF kBorder = RGB(0x48, 0x48, 0x50);
constexpr COLORREF kText = RGB(0xF3, 0xF5, 0xF8);

struct State {
    HWND wnd = nullptr, edit = nullptr;
    HFONT font = nullptr;
    HBRUSH bg = nullptr;
    WNDPROC editProc = nullptr;
    std::function<void(const std::wstring&)> onSubmit;
};
State g;

std::wstring trim(std::wstring s) {
    size_t a = 0, b = s.size();
    while (a < b && std::iswspace(s[a])) ++a;
    while (b > a && std::iswspace(s[b - 1])) --b;
    return s.substr(a, b - a);
}

// 剪贴板里像链接（含 "://"、一行、不太长）就拿来预填
std::wstring clipboardUrl(HWND owner) {
    std::wstring out;
    if (!OpenClipboard(owner)) return out;
    if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
        if (auto* p = static_cast<const wchar_t*>(GlobalLock(h))) {
            std::wstring s = trim(p);
            GlobalUnlock(h);
            if (s.size() < 4096 && s.find(L"://") != std::wstring::npos && s.find_first_of(L" \t\r\n") == std::wstring::npos)
                out = s;
        }
    }
    CloseClipboard();
    return out;
}

void submit() {
    int n = GetWindowTextLengthW(g.edit);
    std::wstring s(size_t(n) + 1, L'\0');
    GetWindowTextW(g.edit, s.data(), n + 1);
    s.resize(size_t(n));
    s = trim(s);
    auto cb = std::move(g.onSubmit);
    DestroyWindow(g.wnd);
    if (!s.empty() && cb) cb(s);
}

LRESULT CALLBACK editProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_KEYDOWN && w == VK_RETURN) {
        submit();
        return 0;
    }
    if (m == WM_KEYDOWN && w == VK_ESCAPE) {
        DestroyWindow(g.wnd);
        return 0;
    }
    if (m == WM_CHAR && (w == L'\r' || w == 27)) return 0;  // 不要“叮”的一声
    if (m == WM_KEYDOWN && w == 'A' && GetKeyState(VK_CONTROL) < 0) {  // 单行编辑框默认不支持 Ctrl+A
        SendMessageW(h, EM_SETSEL, 0, -1);
        return 0;
    }
    return CallWindowProcW(g.editProc, h, m, w, l);
}

LRESULT CALLBACK wndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_CTLCOLOREDIT:
        SetTextColor(reinterpret_cast<HDC>(w), kText);
        SetBkColor(reinterpret_cast<HDC>(w), kBg);
        return reinterpret_cast<LRESULT>(g.bg);
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT r;
        GetClientRect(h, &r);
        FillRect(dc, &r, g.bg);
        // 细边框：沿圆角区域描一圈
        HRGN rgn = CreateRectRgn(0, 0, 0, 0);
        if (GetWindowRgn(h, rgn) != ERROR) {
            HBRUSH b = CreateSolidBrush(kBorder);
            FrameRgn(dc, rgn, b, 1, 1);
            DeleteObject(b);
        }
        DeleteObject(rgn);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_ACTIVATE:
        if (LOWORD(w) == WA_INACTIVE) PostMessageW(h, WM_CLOSE, 0, 0);  // 点到别处就关
        else SetFocus(g.edit);
        return 0;
    case WM_CLOSE:
        DestroyWindow(h);
        return 0;
    case WM_DESTROY:
        if (g.font) DeleteObject(g.font);
        if (g.bg) DeleteObject(g.bg);
        g = State{};
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

}  // namespace

bool urlInputOpen() { return g.wnd != nullptr; }

bool saveUrlInputShot(const std::wstring& path) {
    if (!g.wnd) return false;
    RECT r;
    GetWindowRect(g.wnd, &r);
    const int w = r.right - r.left, h = r.bottom - r.top;
    HDC screen = GetDC(nullptr);
    HDC mem = CreateCompatibleDC(screen);
    HBITMAP bmp = CreateCompatibleBitmap(screen, w, h);
    HGDIOBJ old = SelectObject(mem, bmp);
    BOOL ok = PrintWindow(g.wnd, mem, 2 /* PW_RENDERFULLCONTENT */);
    SelectObject(mem, old);
    DeleteDC(mem);
    ReleaseDC(nullptr, screen);
    bool saved = false;
    ComPtr<IWICImagingFactory> wic;
    ComPtr<IWICBitmap> wb;
    ComPtr<IWICStream> st;
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> fr;
    WICPixelFormatGUID pf = GUID_WICPixelFormat24bppBGR;
    if (ok && SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
        SUCCEEDED(wic->CreateBitmapFromHBITMAP(bmp, nullptr, WICBitmapIgnoreAlpha, &wb)) &&
        SUCCEEDED(wic->CreateStream(&st)) && SUCCEEDED(st->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
        SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) &&
        SUCCEEDED(enc->Initialize(st.Get(), WICBitmapEncoderNoCache)) && SUCCEEDED(enc->CreateNewFrame(&fr, nullptr)) &&
        SUCCEEDED(fr->Initialize(nullptr)) && SUCCEEDED(fr->SetSize(UINT(w), UINT(h))) &&
        SUCCEEDED(fr->SetPixelFormat(&pf)) && SUCCEEDED(fr->WriteSource(wb.Get(), nullptr)) &&
        SUCCEEDED(fr->Commit()) && SUCCEEDED(enc->Commit()))
        saved = true;
    DeleteObject(bmp);
    return saved;
}

void showUrlInput(HWND owner, float k, std::function<void(const std::wstring&)> onSubmit, bool prefillFromClipboard) {
    if (g.wnd) {
        SetForegroundWindow(g.wnd);
        return;
    }
    HINSTANCE inst = GetModuleHandleW(nullptr);
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof wc;
        wc.lpfnWndProc = wndProc;
        wc.hInstance = inst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kClass;
        RegisterClassExW(&wc);
        registered = true;
    }
    RECT oc;
    GetClientRect(owner, &oc);
    POINT o{0, 0};
    ClientToScreen(owner, &o);
    const int ow = oc.right - oc.left, oh = oc.bottom - oc.top;
    const int w = std::min(int(560 * k), ow - int(32 * k)), h = int(48 * k);
    const int x = o.x + (ow - w) / 2, y = o.y + int(oh * 0.38f) - h / 2;

    g.onSubmit = std::move(onSubmit);
    g.bg = CreateSolidBrush(kBg);
    g.wnd = CreateWindowExW(WS_EX_TOOLWINDOW, kClass, L"打开链接", WS_POPUP, x, y, w, h, owner, nullptr, inst, nullptr);
    if (!g.wnd) return;
    const int r = int(7 * k * 2);  // 7px 圆角（与 Flick / Folio 一致）
    SetWindowRgn(g.wnd, CreateRoundRectRgn(0, 0, w + 1, h + 1, r, r), FALSE);

    g.font = CreateFontW(-int(15 * k), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                         CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    const int pad = int(16 * k), eh = int(22 * k);
    g.edit = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, pad, (h - eh) / 2, w - 2 * pad,
                             eh, g.wnd, nullptr, inst, nullptr);
    SendMessageW(g.edit, WM_SETFONT, reinterpret_cast<WPARAM>(g.font), TRUE);
    SendMessageW(g.edit, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(L"粘贴视频链接（http / m3u8 / rtmp …），回车播放"));
    SendMessageW(g.edit, EM_SETLIMITTEXT, 8192, 0);
    g.editProc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(g.edit, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(editProc)));
    std::wstring pre = prefillFromClipboard ? clipboardUrl(owner) : std::wstring();
    if (!pre.empty()) {
        SetWindowTextW(g.edit, pre.c_str());
        SendMessageW(g.edit, EM_SETSEL, 0, -1);
    }
    ShowWindow(g.wnd, SW_SHOW);
    SetForegroundWindow(g.wnd);
    SetFocus(g.edit);
}

}  // namespace fx

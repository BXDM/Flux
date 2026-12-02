#include <objbase.h>
#include <shellapi.h>

#include <string>

#include "app.h"
#include "trace.h"

namespace {
std::wstring fullPath(const wchar_t* p) {
    DWORD n = GetFullPathNameW(p, 0, nullptr, nullptr);
    std::wstring s(n, L'\0');
    n = n ? GetFullPathNameW(p, n, s.data(), nullptr) : 0;
    if (!n) return p;
    s.resize(n);
    return s;
}
}  // namespace

// Flux.exe [视频文件] [--script "..."]
int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) {
    fx::traceInit();
    fx::trace(L"--- start, wWinMain at %.1f ms", fx::msSinceProcessStart());

    std::wstring path, script;
    int argc = 0;
    if (LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc)) {
        for (int i = 1; i < argc; ++i) {
            if (lstrcmpiW(argv[i], L"--script") == 0 && i + 1 < argc) script = argv[++i];
            else if (path.empty()) path = fullPath(argv[i]);
        }
        LocalFree(argv);
    }

    if (!script.empty()) fx::traceToStdout();  // 脚本模式：打点同时打印到标准输出
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    int rc;
    {
        fx::App app;
        rc = app.run(inst, path, script);
    }
    CoUninitialize();
    return rc;
}

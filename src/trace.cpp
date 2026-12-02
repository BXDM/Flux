#include "trace.h"

#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <string>

#include "common.h"

namespace fx {
namespace {
FILE* g_file = nullptr;
bool g_stdout = false;
std::mutex g_mu;
double g_qpcToMs = 0;

// GUI 程序没有控制台：父进程给了管道/文件就直接写；否则挂到父进程的控制台上。
HANDLE stdoutHandle() {
    static HANDLE h = [] {
        HANDLE s = GetStdHandle(STD_OUTPUT_HANDLE);
        if (s && s != INVALID_HANDLE_VALUE) return s;
        if (AttachConsole(ATTACH_PARENT_PROCESS)) {
            s = CreateFileW(L"CONOUT$", GENERIC_WRITE, FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
            if (s != INVALID_HANDLE_VALUE) return s;
        }
        return HANDLE(nullptr);
    }();
    return h;
}

void writeStdout(const wchar_t* s) {
    HANDLE h = stdoutHandle();
    if (!h) return;
    int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return;
    std::string u(size_t(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s, -1, u.data(), n, nullptr, nullptr);
    DWORD w;
    WriteFile(h, u.data(), DWORD(u.size()), &w, nullptr);
}

std::wstring vformat(const wchar_t* fmt, va_list ap) {
    wchar_t buf[2048];
    int n = vswprintf(buf, 2048, fmt, ap);
    return n < 0 ? std::wstring(fmt) : std::wstring(buf, size_t(n));
}
}  // namespace

void traceInit() {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    g_qpcToMs = 1000.0 / double(f.QuadPart);

    wchar_t v[8] = {};
    if (GetEnvironmentVariableW(L"FLUX_TRACE", v, 8) == 0 || v[0] == L'0') return;
    wchar_t tmp[MAX_PATH + 1];
    DWORD n = GetTempPathW(MAX_PATH + 1, tmp);
    if (n == 0 || n > MAX_PATH) return;
    std::wstring path = std::wstring(tmp) + L"flux-trace.log";
    g_file = _wfopen(path.c_str(), L"a, ccs=UTF-8");
}

bool traceOn() { return g_file != nullptr || g_stdout; }

void traceToStdout() { g_stdout = true; }

void trace(const wchar_t* fmt, ...) {
    if (!g_file && !g_stdout) return;
    va_list ap;
    va_start(ap, fmt);
    std::wstring msg = vformat(fmt, ap);
    va_end(ap);
    wchar_t stamp[32];
    swprintf(stamp, 32, L"[%9.1f] ", msSinceProcessStart());
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_file) {
        fwprintf(g_file, L"%ls%ls\n", stamp, msg.c_str());
        fflush(g_file);
    }
    if (g_stdout) writeStdout((stamp + msg + L"\n").c_str());
}

void out(const wchar_t* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::wstring msg = vformat(fmt, ap);
    va_end(ap);
    std::lock_guard<std::mutex> lk(g_mu);
    writeStdout((msg + L"\n").c_str());
}

double nowMs() {
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return double(c.QuadPart) * g_qpcToMs;
}

double msSinceProcessStart() {
    FILETIME created, exited, kernel, user, now;
    if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) return 0;
    GetSystemTimePreciseAsFileTime(&now);
    ULARGE_INTEGER a, b;
    a.LowPart = created.dwLowDateTime;
    a.HighPart = created.dwHighDateTime;
    b.LowPart = now.dwLowDateTime;
    b.HighPart = now.dwHighDateTime;
    return double(b.QuadPart - a.QuadPart) / 10000.0;
}

}  // namespace fx

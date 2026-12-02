#include "register.h"

#include "common.h"  // windows.h 必须在 shellapi.h 之前

#include <shellapi.h>
#include <shlobj.h>

#include <string>

#include "res/resource.h"

namespace fx {
namespace {

const wchar_t kAppName[] = L"Flux";
const wchar_t kCapabilities[] = L"Software\\Flux\\Capabilities";

// 关联的扩展名和类型名（每个扩展名一个 ProgId：Flux.mp4 …，资源管理器里显示各自的类型名）
struct Ext {
    const wchar_t* ext;
    const wchar_t* name;
};
// 顺序与 src/res/resource.h 的 IDI_FT_* 资源（tools/filetype_icons.cpp 的格式表）一致
const Ext kExts[] = {
    {L".mp4", L"MP4 视频"},   {L".m4v", L"M4V 视频"},     {L".mkv", L"MKV 视频"},    {L".mov", L"MOV 视频"},
    {L".webm", L"WebM 视频"}, {L".avi", L"AVI 视频"},     {L".wmv", L"WMV 视频"},    {L".flv", L"FLV 视频"},
    {L".ts", L"MPEG-TS 视频"}, {L".m2ts", L"M2TS 视频"},  {L".mts", L"MTS 视频"},    {L".3gp", L"3GP 视频"},
    {L".mpg", L"MPEG 视频"},  {L".mpeg", L"MPEG 视频"},   {L".ogv", L"OGG 视频"},
};

std::wstring exePath() {
    std::wstring p(MAX_PATH, L'\0');
    for (;;) {
        DWORD n = GetModuleFileNameW(nullptr, p.data(), DWORD(p.size()));
        if (n < p.size()) {
            p.resize(n);
            return p;
        }
        p.resize(p.size() * 2);
    }
}

bool setString(HKEY root, const std::wstring& key, const wchar_t* name, const std::wstring& value) {
    return RegSetKeyValueW(root, key.c_str(), name, REG_SZ, value.c_str(),
                           DWORD((value.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
}

std::wstring progId(const wchar_t* ext) { return std::wstring(L"Flux") + ext; }  // ".mp4" → "Flux.mp4"

}  // namespace

int registerApp(bool quiet) {
    const HKEY cu = HKEY_CURRENT_USER;
    const std::wstring classes = L"Software\\Classes\\";
    std::wstring exe = exePath();
    std::wstring command = L"\"" + exe + L"\" \"%1\"";
    // 负数 = 按资源 ID 取图标，不受图标在 exe 里的排序影响
    std::wstring appIcon = L"\"" + exe + L"\",-" + std::to_wstring(IDI_APP);
    bool ok = true;

    // "打开方式"里显示的名字和图标
    std::wstring app = classes + L"Applications\\Flux.exe";
    ok &= setString(cu, app, L"FriendlyAppName", kAppName);
    ok &= setString(cu, app + L"\\DefaultIcon", nullptr, appIcon);
    ok &= setString(cu, app + L"\\shell\\open\\command", nullptr, command);

    // 默认应用的能力声明
    ok &= setString(cu, kCapabilities, L"ApplicationName", kAppName);
    ok &= setString(cu, kCapabilities, L"ApplicationDescription", L"快速、轻量的视频播放器");
    ok &= setString(cu, kCapabilities, L"ApplicationIcon", appIcon);

    for (size_t i = 0; i < std::size(kExts); ++i) {
        const Ext& e = kExts[i];
        std::wstring pid = progId(e.ext);
        // 每种格式自己的图标（资源 ID 顺序与 kExts 一致）
        std::wstring typeIcon = L"\"" + exe + L"\",-" + std::to_wstring(IDI_FT_FIRST + int(i));
        ok &= setString(cu, app + L"\\SupportedTypes", e.ext, L"");
        // 文件类型：类型名、文件图标、打开命令
        std::wstring pk = classes + pid;
        ok &= setString(cu, pk, nullptr, e.name);
        ok &= setString(cu, pk + L"\\DefaultIcon", nullptr, typeIcon);
        ok &= setString(cu, pk + L"\\shell\\open\\command", nullptr, command);
        ok &= setString(cu, classes + e.ext + L"\\OpenWithProgids", pid.c_str(), L"");
        ok &= setString(cu, std::wstring(kCapabilities) + L"\\FileAssociations", e.ext, pid);
    }
    ok &= setString(cu, L"Software\\RegisteredApplications", kAppName, kCapabilities);
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);

    if (quiet) return ok ? 0 : 1;
    if (!ok) {
        MessageBoxW(nullptr, L"注册时有部分注册表项写入失败。", kAppName, MB_ICONWARNING);
        return 1;
    }
    int r = MessageBoxW(nullptr,
                        L"已注册到\"打开方式\"和\"默认应用\"。\n\n"
                        L"要设为默认视频播放器：在\"设置 → 应用 → 默认应用 → 视频播放器\"里选 Flux。\n"
                        L"设为默认后，视频文件显示 Flux 的文件类型图标。\n\n"
                        L"现在打开\"默认应用\"设置吗？",
                        kAppName, MB_ICONINFORMATION | MB_YESNO);
    if (r == IDYES) ShellExecuteW(nullptr, L"open", L"ms-settings:defaultapps", nullptr, nullptr, SW_SHOWNORMAL);
    return 0;
}

int unregisterApp(bool quiet) {
    const HKEY cu = HKEY_CURRENT_USER;
    const std::wstring classes = L"Software\\Classes\\";
    RegDeleteTreeW(cu, (classes + L"Applications\\Flux.exe").c_str());
    for (const Ext& e : kExts) {
        std::wstring pid = progId(e.ext);
        RegDeleteTreeW(cu, (classes + pid).c_str());
        RegDeleteKeyValueW(cu, (classes + e.ext + L"\\OpenWithProgids").c_str(), pid.c_str());
    }
    RegDeleteTreeW(cu, L"Software\\Flux\\Capabilities");  // Settings（音量等）留着
    RegDeleteKeyValueW(cu, L"Software\\RegisteredApplications", kAppName);
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    if (!quiet) MessageBoxW(nullptr, L"已撤销 Flux 的文件关联注册。", kAppName, MB_ICONINFORMATION);
    return 0;
}

}  // namespace fx

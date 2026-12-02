// 链接输入框：点控制栏的链接按钮弹出，输入（或自动带出剪贴板里的）视频链接，回车播放。
// 深色小弹窗，7px 圆角；Esc 或点到别处关闭。链接交给 FFmpeg 识别：http(s) 直链、HLS（m3u8）、DASH（mpd）、
// RTMP / RTSP 等。不解析视频网站的网页地址（不做视频网站适配，见 README）。
#pragma once

#include <functional>
#include <string>

#include "common.h"

namespace fx {

// 在 owner 窗口中间偏上弹出；k = DPI / 96。onSubmit 在界面线程调用，参数已去掉首尾空白、非空。
// prefillFromClipboard：剪贴板里是链接就预填并全选（脚本模式关掉，不碰用户剪贴板）
void showUrlInput(HWND owner, float k, std::function<void(const std::wstring&)> onSubmit, bool prefillFromClipboard = true);
bool urlInputOpen();
// 开发用：把输入框窗口（含编辑框）存成 PNG（脚本 shot-link: 指令）
bool saveUrlInputShot(const std::wstring& path);

}  // namespace fx

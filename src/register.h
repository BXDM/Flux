// 视频文件关联（只写当前用户 HKCU，不需要管理员），与 Folio 同一做法：
//   Flux.exe --register     注册到"打开方式"和"设置 → 默认应用 → 视频播放器"候选，视频文件显示 Flux 的文件类型图标
//   Flux.exe --unregister   全部撤销
//   后面加 --quiet 不弹任何对话框
// Win10 不允许程序自己把自己设为默认，最后一步由用户在"默认应用 → 视频播放器"里选 Flux。
#pragma once

namespace fx {

int registerApp(bool quiet = false);  // 返回进程退出码
int unregisterApp(bool quiet = false);

}  // namespace fx

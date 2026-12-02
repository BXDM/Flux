// 性能打点。设置环境变量 FLUX_TRACE=1 后追加写入 %TEMP%\flux-trace.log，否则全部是空操作。
// 脚本模式（--script）下同时打印到标准输出，便于命令行里看结果。
#pragma once

namespace fx {

void traceInit();
bool traceOn();
void traceToStdout();  // 之后的 trace 也写到标准输出
void trace(const wchar_t* fmt, ...);
void out(const wchar_t* fmt, ...);  // 只写标准输出（UTF-8）
double nowMs();                // QPC 单调时钟
double msSinceProcessStart();  // 以进程创建时间为零点（含加载器耗时）

}  // namespace fx

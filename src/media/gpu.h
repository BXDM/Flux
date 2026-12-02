// 解码与渲染共用的 D3D11 设备。
// 立即上下文不是线程安全的：两个解码器（播放、拖动预览）和渲染线程都用它，统一由 mu 串行化。
// FFmpeg 的 D3D11VA 通过 AVD3D11VADeviceContext::lock/unlock 用同一把锁（要求可重入）。
#pragma once

#include <d3d11.h>

#include <mutex>

#include "common.h"

namespace fx {

struct Gpu {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    std::recursive_mutex mu;
    bool videoSupport = false;  // 设备是否带 VIDEO_SUPPORT 创建（WARP 时为 false，只能软解）

    // 释放大块显存（解码器纹理池）之后调用：D3D 是延迟销毁，驱动还会留着释放的内存当缓存；
    // ClearState + Flush + IDXGIDevice3::Trim 让它真正还给系统。渲染每帧都重新设置状态，ClearState 无副作用。
    void trim();

    static void lockFn(void* p) { static_cast<Gpu*>(p)->mu.lock(); }
    static void unlockFn(void* p) { static_cast<Gpu*>(p)->mu.unlock(); }
};

}  // namespace fx

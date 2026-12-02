// D3D11 设备（带 VIDEO_SUPPORT，与解码共用）+ DXGI 合成交换链 + DirectComposition + Direct2D。
// 渲染栈沿用 Flick / Folio；视频帧用 D3D11 视频处理器从解码纹理直接转换缩放到后缓冲（YUV → RGB、
// 保持宽高比），D2D 在同一后缓冲上画控件。视频帧全程不离开 GPU。
// 除 prepareAsync() 外只在渲染线程调用；用到立即上下文的调用方要持有 gpu.mu。
#pragma once

#include <d2d1_1.h>
#include <d3d11_1.h>
#include <dcomp.h>
#include <dwrite.h>
#include <dxgi1_3.h>

#include <map>
#include <string>
#include <thread>
#include <utility>

#include "common.h"
#include "media/frame.h"
#include "media/gpu.h"

namespace fx {

class Renderer {
public:
    explicit Renderer(Gpu* gpu) : gpu_(gpu) {}
    ~Renderer();
    // 后台线程建 D3D 设备（最耗时的一步），和建窗口、打开文件并行。完成后 preparedEvent() 置位。
    void prepareAsync();
    HANDLE preparedEvent() const { return prepEvent_; }
    HRESULT init(HWND hwnd, UINT w, UINT h);
    HRESULT resize(UINT w, UINT h);
    UINT width() const { return w_; }
    UINT height() const { return h_; }
    HANDLE frameWaitable() const { return waitable_; }

    // 以下需持有 gpu.mu
    // 把视频帧画进后缓冲 dst 区域（其余部分填黑）；f 为空时整屏填黑
    bool blit(const VideoFrame* f, const RECT& dst);
    // 丢掉除 keep 之外所有纹理的输入视图（视图持有纹理引用：不丢的话拖动预览解码器的纹理池释放不掉）
    void dropViewsExcept(ID3D11Texture2D* keep);
    // 把后缓冲存成 PNG（脚本模式的 shot: 指令，开发用）。在 endDraw 之后、present 之前调用
    bool saveBackbuffer(const std::wstring& path);
    void beginDraw();
    bool endDraw();   // false = 需要重建设备
    bool present();   // false = 设备丢失

    ID2D1DeviceContext* dc() const { return dc_.Get(); }
    IDWriteFactory* dwrite() const { return dwrite_.Get(); }

private:
    HRESULT createDevice();
    HRESULT createTarget();
    bool ensureProcessor(const VideoFrame& f);
    ID3D11VideoProcessorInputView* inputView(const VideoFrame& f);

    Gpu* gpu_;
    std::thread prep_;
    HANDLE prepEvent_ = nullptr;
    HRESULT prepHr_ = S_OK;

    HWND hwnd_ = nullptr;
    UINT w_ = 1, h_ = 1;
    ComPtr<IDXGISwapChain2> swap_;
    HANDLE waitable_ = nullptr;
    ComPtr<IDCompositionDevice> dcomp_;
    ComPtr<IDCompositionTarget> dcompTarget_;
    ComPtr<IDCompositionVisual> visual_;
    ComPtr<ID2D1Factory1> d2d_;
    ComPtr<ID2D1Device> d2dDevice_;
    ComPtr<ID2D1DeviceContext> dc_;
    ComPtr<ID2D1Bitmap1> target_;
    ComPtr<IDWriteFactory> dwrite_;
    ComPtr<ID3D11Texture2D> backbuffer_;

    // 视频处理器
    ComPtr<ID3D11VideoDevice> vdev_;
    ComPtr<ID3D11VideoContext> vctx_;
    ComPtr<ID3D11VideoContext1> vctx1_;
    ComPtr<ID3D11VideoProcessorEnumerator> vpe_;
    ComPtr<ID3D11VideoProcessor> vp_;
    ComPtr<ID3D11VideoProcessorOutputView> outView_;
    int vpInW_ = 0, vpInH_ = 0;
    DXGI_FORMAT vpFmt_ = DXGI_FORMAT_UNKNOWN;
    UINT vpOutW_ = 0, vpOutH_ = 0;
    // 解码器纹理池的输入视图缓存（池子里的纹理反复用）
    std::map<std::pair<ID3D11Texture2D*, UINT>, ComPtr<ID3D11VideoProcessorInputView>> views_;
    ComPtr<ID3D11VideoProcessorInputView> oneShot_;  // 自有纹理（缓存帧 / 软解帧）的视图，只用一次
};

}  // namespace fx

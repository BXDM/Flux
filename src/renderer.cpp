#include "renderer.h"

#include <d3d10.h>
#include <wincodec.h>

#include <algorithm>
#include <cwchar>

#include "trace.h"

namespace fx {

void Gpu::trim() {
    std::lock_guard lk(mu);
    if (!context) return;
    context->ClearState();
    context->Flush();
    ComPtr<IDXGIDevice3> d3;
    if (SUCCEEDED(device.As(&d3))) d3->Trim();
}

HRESULT Renderer::createDevice() {
    HRESULT hr;
    if (!dwrite_) {
        hr = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                 reinterpret_cast<IUnknown**>(dwrite_.GetAddressOf()));
        if (FAILED(hr)) return hr;
    }
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1,
                                        D3D_FEATURE_LEVEL_10_0};
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    bool video = true;
    hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels, ARRAYSIZE(levels),
                           D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    if (FAILED(hr)) {  // 显卡不支持视频（或远程桌面 / 虚拟机）：先去掉 VIDEO_SUPPORT，再退到 WARP，只能软解
        video = false;
        flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels, ARRAYSIZE(levels),
                               D3D11_SDK_VERSION, &dev, nullptr, &ctx);
        if (FAILED(hr))
            hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags, levels, ARRAYSIZE(levels),
                                   D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    }
    if (FAILED(hr)) return hr;
    // 立即上下文由多个线程（解码器、渲染）在 gpu.mu 保护下交替使用；再开 D3D 自身的多线程保护兜底
    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(ctx.As(&mt))) mt->SetMultithreadProtected(TRUE);
    gpu_->device = dev;
    gpu_->context = ctx;
    gpu_->videoSupport = video;
    return S_OK;
}

void Renderer::prepareAsync() {
    prepEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    prep_ = std::thread([this] {
        double t0 = nowMs();
        prepHr_ = createDevice();
        trace(L"d3d device (background) %.1f ms, video support %d", nowMs() - t0, gpu_->videoSupport ? 1 : 0);
        SetEvent(prepEvent_);
        // 顺手预热控件要用的字体
        if (dwrite_) {
            double t1 = nowMs();
            ComPtr<IDWriteTextFormat> f;
            ComPtr<IDWriteTextLayout> l;
            const wchar_t sample[] = L"0123456789:/ ";
            if (SUCCEEDED(dwrite_->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                                    DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 13, L"zh-CN",
                                                    &f)) &&
                SUCCEEDED(dwrite_->CreateTextLayout(sample, UINT32(wcslen(sample)), f.Get(), 1000, 100, &l))) {
                DWRITE_TEXT_METRICS m;
                l->GetMetrics(&m);
            }
            trace(L"font warm-up (background) %.1f ms", nowMs() - t1);
        }
    });
}

Renderer::~Renderer() {
    if (prep_.joinable()) prep_.join();
    if (prepEvent_) CloseHandle(prepEvent_);
    if (waitable_) CloseHandle(waitable_);
}

HRESULT Renderer::init(HWND hwnd, UINT w, UINT h) {
    hwnd_ = hwnd;
    double t0 = nowMs();
    HRESULT hr;
    if (prep_.joinable()) prep_.join();
    if (FAILED(prepHr_)) return prepHr_;
    ID3D11Device* d3d = gpu_->device.Get();

    ComPtr<IDXGIDevice> dxgiDevice;
    if (FAILED(hr = gpu_->device.As(&dxgiDevice))) return hr;
    D2D1_FACTORY_OPTIONS fo = {};
    hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), &fo,
                           reinterpret_cast<void**>(d2d_.ReleaseAndGetAddressOf()));
    if (FAILED(hr)) return hr;
    if (FAILED(hr = d2d_->CreateDevice(dxgiDevice.Get(), &d2dDevice_))) return hr;
    if (FAILED(hr = d2dDevice_->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &dc_))) return hr;
    dc_->SetUnitMode(D2D1_UNIT_MODE_PIXELS);  // 全程物理像素

    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory2> factory;
    if (FAILED(hr = dxgiDevice->GetAdapter(&adapter))) return hr;
    if (FAILED(hr = adapter->GetParent(IID_PPV_ARGS(&factory)))) return hr;

    w_ = std::max(1u, w);
    h_ = std::max(1u, h);
    DXGI_SWAP_CHAIN_DESC1 desc = {};
    desc.Width = w_;
    desc.Height = h_;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    desc.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    ComPtr<IDXGISwapChain1> sc;
    if (FAILED(hr = factory->CreateSwapChainForComposition(d3d, &desc, nullptr, &sc))) return hr;
    if (FAILED(hr = sc.As(&swap_))) return hr;
    swap_->SetMaximumFrameLatency(1);
    waitable_ = swap_->GetFrameLatencyWaitableObject();

    hr = DCompositionCreateDevice(dxgiDevice.Get(), __uuidof(IDCompositionDevice),
                                  reinterpret_cast<void**>(dcomp_.ReleaseAndGetAddressOf()));
    if (FAILED(hr)) return hr;
    if (FAILED(hr = dcomp_->CreateTargetForHwnd(hwnd, TRUE, &dcompTarget_))) return hr;
    if (FAILED(hr = dcomp_->CreateVisual(&visual_))) return hr;
    if (FAILED(hr = visual_->SetContent(swap_.Get()))) return hr;
    if (FAILED(hr = dcompTarget_->SetRoot(visual_.Get()))) return hr;
    if (FAILED(hr = dcomp_->Commit())) return hr;

    if (gpu_->videoSupport) {
        gpu_->device.As(&vdev_);
        gpu_->context.As(&vctx_);
        if (vctx_) vctx_.As(&vctx1_);
    }
    hr = createTarget();
    trace(L"renderer init %.1f ms, video processor %ls", nowMs() - t0, vctx_ ? L"yes" : L"no");
    return hr;
}

HRESULT Renderer::createTarget() {
    HRESULT hr = swap_->GetBuffer(0, IID_PPV_ARGS(&backbuffer_));
    if (FAILED(hr)) return hr;
    ComPtr<IDXGISurface> surface;
    if (FAILED(hr = backbuffer_.As(&surface))) return hr;
    D2D1_BITMAP_PROPERTIES1 p = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.0f, 96.0f);
    if (FAILED(hr = dc_->CreateBitmapFromDxgiSurface(surface.Get(), &p, &target_))) return hr;
    dc_->SetTarget(target_.Get());
    return S_OK;
}

HRESULT Renderer::resize(UINT w, UINT h) {
    if (!swap_) return E_UNEXPECTED;
    w = std::max(1u, w);
    h = std::max(1u, h);
    if (w == w_ && h == h_) return S_OK;
    std::lock_guard lk(gpu_->mu);
    dc_->SetTarget(nullptr);
    target_.Reset();
    outView_.Reset();
    backbuffer_.Reset();
    vp_.Reset();  // 输出尺寸变了，处理器按新尺寸重建
    vpOutW_ = vpOutH_ = 0;
    HRESULT hr = swap_->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT);
    if (FAILED(hr)) return hr;
    w_ = w;
    h_ = h;
    return createTarget();
}

bool Renderer::ensureProcessor(const VideoFrame& f) {
    if (!vdev_ || !vctx_) return false;
    if (vp_ && vpInW_ == f.w && vpInH_ == f.h && vpFmt_ == f.fmt && vpOutW_ == w_ && vpOutH_ == h_) return true;
    double t0 = nowMs();
    vp_.Reset();
    vpe_.Reset();
    outView_.Reset();
    views_.clear();
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{};
    cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    cd.InputFrameRate = {60, 1};
    cd.InputWidth = UINT(f.w);
    cd.InputHeight = UINT(f.h);
    cd.OutputFrameRate = {60, 1};
    cd.OutputWidth = w_;
    cd.OutputHeight = h_;
    cd.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
    if (FAILED(vdev_->CreateVideoProcessorEnumerator(&cd, &vpe_))) return false;
    UINT support = 0;
    if (FAILED(vpe_->CheckVideoProcessorFormat(f.fmt, &support)) ||
        !(support & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT)) {
        trace(L"video processor: input format %d not supported", int(f.fmt));
        return false;
    }
    if (FAILED(vdev_->CreateVideoProcessor(vpe_.Get(), 0, &vp_))) return false;
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC od{};
    od.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    if (FAILED(vdev_->CreateVideoProcessorOutputView(backbuffer_.Get(), vpe_.Get(), &od, &outView_))) {
        vp_.Reset();
        return false;
    }
    vctx_->VideoProcessorSetStreamAutoProcessingMode(vp_.Get(), 0, FALSE);
    vctx_->VideoProcessorSetStreamFrameFormat(vp_.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
    vpInW_ = f.w;
    vpInH_ = f.h;
    vpFmt_ = f.fmt;
    vpOutW_ = w_;
    vpOutH_ = h_;
    trace(L"video processor %dx%d fmt %d -> %ux%u: %.1f ms", f.w, f.h, int(f.fmt), w_, h_, nowMs() - t0);
    return true;
}

ID3D11VideoProcessorInputView* Renderer::inputView(const VideoFrame& f) {
    D3D11_TEXTURE2D_DESC td;
    f.tex->GetDesc(&td);
    const bool pooled = td.ArraySize > 1;  // 解码器纹理池：视图反复用，缓存起来
    auto key = std::make_pair(f.tex.Get(), f.slice);
    if (pooled) {
        auto it = views_.find(key);
        if (it != views_.end()) return it->second.Get();
        if (views_.size() > 96) views_.clear();
    }
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC d{};
    d.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    d.Texture2D.ArraySlice = f.slice;
    ComPtr<ID3D11VideoProcessorInputView> v;
    if (FAILED(vdev_->CreateVideoProcessorInputView(f.tex.Get(), vpe_.Get(), &d, &v))) return nullptr;
    if (pooled) return (views_[key] = v).Get();
    oneShot_ = v;
    return oneShot_.Get();
}

void Renderer::dropViewsExcept(ID3D11Texture2D* keep) {
    for (auto it = views_.begin(); it != views_.end();)
        it = it->first.first == keep ? std::next(it) : views_.erase(it);
    oneShot_.Reset();
}

static DXGI_COLOR_SPACE_TYPE inputSpace(const VideoFrame& f) {
    const bool full = f.range == AVCOL_RANGE_JPEG;
    if (f.space == AVCOL_SPC_BT2020_NCL || f.space == AVCOL_SPC_BT2020_CL || f.primaries == AVCOL_PRI_BT2020) {
        if (f.trc == AVCOL_TRC_SMPTE2084) return DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_LEFT_P2020;
        if (f.trc == AVCOL_TRC_ARIB_STD_B67) return DXGI_COLOR_SPACE_YCBCR_STUDIO_GHLG_TOPLEFT_P2020;
        return full ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P2020 : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P2020;
    }
    bool is601 = f.space == AVCOL_SPC_BT470BG || f.space == AVCOL_SPC_SMPTE170M || f.space == AVCOL_SPC_FCC;
    if (f.space == AVCOL_SPC_UNSPECIFIED) is601 = f.h <= 576;  // 没标：标清按 601，高清按 709
    if (is601) return full ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P601 : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P601;
    return full ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P709 : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709;
}

bool Renderer::blit(const VideoFrame* f, const RECT& dst) {
    if (!f || !f->tex || !ensureProcessor(*f)) return false;
    ID3D11VideoProcessorInputView* view = inputView(*f);
    if (!view) return false;
    ID3D11VideoProcessor* vp = vp_.Get();
    RECT src{0, 0, f->w, f->h};
    RECT full{0, 0, LONG(w_), LONG(h_)};
    vctx_->VideoProcessorSetStreamSourceRect(vp, 0, TRUE, &src);
    vctx_->VideoProcessorSetStreamDestRect(vp, 0, TRUE, &dst);
    vctx_->VideoProcessorSetOutputTargetRect(vp, TRUE, &full);
    D3D11_VIDEO_COLOR black{};
    black.RGBA = {0, 0, 0, 1};
    vctx_->VideoProcessorSetOutputBackgroundColor(vp, FALSE, &black);
    if (vctx1_) {
        vctx1_->VideoProcessorSetStreamColorSpace1(vp, 0, inputSpace(*f));
        vctx1_->VideoProcessorSetOutputColorSpace1(vp, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
    } else {
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE cs{};
        DXGI_COLOR_SPACE_TYPE t = inputSpace(*f);
        cs.YCbCr_Matrix = (t == DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P601 || t == DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P601) ? 0 : 1;
        cs.Nominal_Range = f->range == AVCOL_RANGE_JPEG ? D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255
                                                        : D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
        vctx_->VideoProcessorSetStreamColorSpace(vp, 0, &cs);
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE out{};
        vctx_->VideoProcessorSetOutputColorSpace(vp, &out);
    }
    D3D11_VIDEO_PROCESSOR_STREAM st{};
    st.Enable = TRUE;
    st.pInputSurface = view;
    return SUCCEEDED(vctx_->VideoProcessorBlt(vp, outView_.Get(), 0, 1, &st));
}

bool Renderer::saveBackbuffer(const std::wstring& path) {
    D3D11_TEXTURE2D_DESC d;
    backbuffer_->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    d.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> st;
    if (FAILED(gpu_->device->CreateTexture2D(&d, nullptr, &st))) return false;
    gpu_->context->CopyResource(st.Get(), backbuffer_.Get());
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(gpu_->context->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
    ComPtr<IWICImagingFactory> wic;
    ComPtr<IWICBitmap> bmp;
    ComPtr<IWICStream> s;
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> fr;
    WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGR;
    bool ok = SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
              SUCCEEDED(wic->CreateBitmapFromMemory(d.Width, d.Height, GUID_WICPixelFormat32bppBGR, m.RowPitch,
                                                    m.RowPitch * d.Height, static_cast<BYTE*>(m.pData), &bmp)) &&
              SUCCEEDED(wic->CreateStream(&s)) && SUCCEEDED(s->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
              SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) &&
              SUCCEEDED(enc->Initialize(s.Get(), WICBitmapEncoderNoCache)) &&
              SUCCEEDED(enc->CreateNewFrame(&fr, nullptr)) && SUCCEEDED(fr->Initialize(nullptr)) &&
              SUCCEEDED(fr->SetSize(d.Width, d.Height)) && SUCCEEDED(fr->SetPixelFormat(&pf)) &&
              SUCCEEDED(fr->WriteSource(bmp.Get(), nullptr)) && SUCCEEDED(fr->Commit()) && SUCCEEDED(enc->Commit());
    gpu_->context->Unmap(st.Get(), 0);
    return ok;
}

void Renderer::beginDraw() {
    dc_->BeginDraw();
    dc_->SetTransform(D2D1::Matrix3x2F::Identity());
}

bool Renderer::endDraw() { return dc_->EndDraw() != D2DERR_RECREATE_TARGET; }

bool Renderer::present() {
    HRESULT hr = swap_->Present(1, 0);
    return !(hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET);
}

}  // namespace fx

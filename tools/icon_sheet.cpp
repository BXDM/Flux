// 开发工具：把界面图标（src/res/ui/*.svg）排成一张预览图，检查各尺寸下的观感。
//   icon_sheet <out.png> <a.svg> <b.svg> ...
// 每个图标一列；上半深色底白色图标（视频上的控件就是这样），下半浅色底深色图标；
// 每行一个尺寸：16 / 20 / 24 / 32 / 48 像素（150% 缩放下控件约 30 像素）。
#include <shlwapi.h>
#include <wincodec.h>

#include <cmath>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "svgicon.h"

using namespace fx;

namespace {
std::string readFile(const wchar_t* p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}
}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: icon_sheet <out.png> <a.svg> ...\n");
        return 2;
    }
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const float sizes[] = {16, 20, 24, 32, 48};
    const int n = argc - 2, rows = 5;
    const float cell = 64, pad = 8;
    const UINT W = UINT(pad * 2 + cell * float(n)), H = UINT(2 * (pad * 2 + cell * rows));
    int rc = 1;
    {
        ComPtr<ID2D1Factory1> f;
        ComPtr<IWICImagingFactory> wic;
        ComPtr<IWICBitmap> bmp;
        D2D1_FACTORY_OPTIONS fo{};
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), &fo,
                                     reinterpret_cast<void**>(f.GetAddressOf()))) ||
            FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) ||
            FAILED(wic->CreateBitmap(W, H, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp)))
            return 1;
        ComPtr<ID2D1RenderTarget> rt;
        ComPtr<ID2D1DeviceContext5> dc;
        auto rp = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
                                               D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                                               96, 96);
        if (FAILED(f->CreateWicBitmapRenderTarget(bmp.Get(), &rp, &rt)) || FAILED(rt.As(&dc))) return 1;
        ComPtr<ID2D1SolidColorBrush> br;
        dc->CreateSolidColorBrush(D2D1::ColorF(0.11f, 0.11f, 0.12f), &br);
        dc->BeginDraw();
        dc->FillRectangle(D2D1::RectF(0, 0, float(W), float(H) / 2), br.Get());
        br->SetColor(D2D1::ColorF(0.96f, 0.96f, 0.97f));
        dc->FillRectangle(D2D1::RectF(0, float(H) / 2, float(W), float(H)), br.Get());
        for (int half = 0; half < 2; ++half) {
            for (int i = 0; i < n; ++i) {
                std::string svg = readFile(argv[i + 2]);
                auto doc = loadSvg(dc.Get(), svg, half == 0 ? "#FFFFFF" : "#2B2F36");
                if (!doc) {
                    fwprintf(stderr, L"cannot load %ls\n", argv[i + 2]);
                    continue;
                }
                for (int r = 0; r < rows; ++r) {
                    float s = sizes[r];
                    float cx = pad + cell * float(i) + cell / 2;
                    float cy = float(half) * float(H) / 2 + pad + cell * float(r) + cell / 2;
                    float x = std::round(cx - s / 2), y = std::round(cy - s / 2);
                    drawSvg(dc.Get(), doc.Get(), D2D1::RectF(x, y, x + s, y + s));
                }
            }
        }
        if (FAILED(dc->EndDraw())) return 1;
        ComPtr<IWICStream> st;
        ComPtr<IWICBitmapEncoder> enc;
        ComPtr<IWICBitmapFrameEncode> fr;
        WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
        if (SUCCEEDED(wic->CreateStream(&st)) && SUCCEEDED(st->InitializeFromFilename(argv[1], GENERIC_WRITE)) &&
            SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) &&
            SUCCEEDED(enc->Initialize(st.Get(), WICBitmapEncoderNoCache)) &&
            SUCCEEDED(enc->CreateNewFrame(&fr, nullptr)) && SUCCEEDED(fr->Initialize(nullptr)) &&
            SUCCEEDED(fr->SetSize(W, H)) && SUCCEEDED(fr->SetPixelFormat(&pf)) &&
            SUCCEEDED(fr->WriteSource(bmp.Get(), nullptr)) && SUCCEEDED(fr->Commit()) && SUCCEEDED(enc->Commit())) {
            wprintf(L"wrote %ls (%d icons)\n", argv[1], n);
            rc = 0;
        }
    }
    CoUninitialize();
    return rc;
}

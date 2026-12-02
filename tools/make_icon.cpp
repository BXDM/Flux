// 开发工具（只在 Windows 上运行，不随产物分发）：把 SVG 渲染成多尺寸 .ico（16–256，PNG 压缩）。
//   make_icon <out.ico> <预览.png|-> <a.svg>                     全部尺寸用 a.svg
//   make_icon <out.ico> <预览.png|-> <小.svg> <大.svg> <分界>     小于分界像素的尺寸用小图，其余用大图
// 软件图标：app-icon-small.svg（<48）+ app-icon.svg → app.ico；视频文件类型图标：filetype-small.svg + filetype-large.svg → filetype.ico
//
// Direct2D 的 SVG 不支持 <filter>（阴影的高斯模糊 + 偏移），所以逐个顶层元素分别画：
// 带 filter 的元素先画进命令列表，再用 D2D 高斯模糊效果 + 偏移合成，其余元素直接画，按原顺序叠加。
// 约定：SVG 里 <defs> 之后每个顶层元素各占一行；跨行的只能是没有 filter 的 <g> 包裹组。
#include <shlwapi.h>
#include <wincodec.h>
#include <d2d1_3.h>
#include <d2d1effects.h>
#include <wrl/client.h>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

std::string readFile(const wchar_t* p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

std::string attr(const std::string& s, const char* name) {
    std::string key = std::string(" ") + name + "=\"";
    size_t a = s.find(key);
    if (a == std::string::npos) return "";
    a += key.size();
    return s.substr(a, s.find('"', a) - a);
}

struct Shadow {
    float std = 0, dx = 0, dy = 0;
};

struct Element {
    std::string xml;  // 已去掉 filter 属性
    bool shadow = false;
    Shadow sh;
};

struct Icon {
    std::string header, defs;  // defs 不含 <filter>
    float unit = 1;            // 一个 SVG 用户单位 = 多少个 512 画布像素（viewBox 裁小了图标就放大）
    std::vector<Element> elems;
};

bool parse(const std::string& svg, Icon& out) {
    std::istringstream in(svg);
    std::string line;
    std::map<std::string, Shadow> filters;
    std::vector<std::string> wrap;  // 当前所在的跨行 <g ...> 包裹组（不支持在包裹组上加 filter）
    enum { Head, Defs, Body } st = Head;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        if (st == Head) {
            if (line.rfind("<svg", 0) == 0) {
                out.header = line;
                float x, y, w, h;
                if (sscanf(attr(line, "viewBox").c_str(), "%f %f %f %f", &x, &y, &w, &h) == 4 && w > 0) out.unit = 512.0f / w;
            }
            else if (line == "<defs>") st = Defs;
        } else if (st == Defs) {
            if (line == "</defs>") {
                st = Body;
            } else if (line.rfind("<filter", 0) == 0) {
                Shadow s;
                s.std = float(atof(attr(line, "stdDeviation").c_str()));
                s.dx = float(atof(attr(line, "dx").c_str()));
                s.dy = float(atof(attr(line, "dy").c_str()));
                filters[attr(line, "id")] = s;
            } else {
                out.defs += line + "\n";
            }
        } else if (line == "</g>") {  // 跨行包裹组结束
            if (!wrap.empty()) wrap.pop_back();
        } else if (line.rfind("<g", 0) == 0 && line.find("</g>") == std::string::npos) {  // 跨行包裹组开始（如整体平移）
            wrap.push_back(line);
        } else if (line != "</svg>") {
            Element e;
            e.xml = line;
            std::string f = attr(line, "filter");  // url(#g)
            if (!f.empty()) {
                std::string id = f.substr(5, f.size() - 6);
                e.shadow = true;
                e.sh = filters[id];
                size_t a = e.xml.find(" filter=\"");
                e.xml.erase(a, e.xml.find('"', a + 9) - a + 1);
            }
            for (auto it = wrap.rbegin(); it != wrap.rend(); ++it) e.xml = *it + e.xml + "</g>";
            out.elems.push_back(e);
        }
    }
    return !out.header.empty() && !out.elems.empty();
}

HRESULT loadSvg(ID2D1DeviceContext5* dc, const std::string& text, ID2D1SvgDocument** doc) {
    ComPtr<IStream> s;
    s.Attach(SHCreateMemStream(reinterpret_cast<const BYTE*>(text.data()), UINT(text.size())));
    if (!s) return E_OUTOFMEMORY;
    return dc->CreateSvgDocument(s.Get(), D2D1::SizeF(512, 512), doc);
}

// 渲染一个尺寸，返回 PBGRA 的 WIC 位图
HRESULT render(ID2D1Factory1* f, IWICImagingFactory* wic, const Icon& icon, UINT size, ComPtr<IWICBitmap>& bmp) {
    HRESULT hr = wic->CreateBitmap(size, size, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp);
    if (FAILED(hr)) return hr;
    ComPtr<ID2D1RenderTarget> rt;
    auto rp = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
                                           D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                                           96, 96);
    if (FAILED(hr = f->CreateWicBitmapRenderTarget(bmp.Get(), &rp, &rt))) return hr;
    ComPtr<ID2D1DeviceContext5> dc;
    if (FAILED(hr = rt.As(&dc))) return hr;
    ComPtr<ID2D1Effect> blur;
    if (FAILED(hr = dc->CreateEffect(CLSID_D2D1GaussianBlur, &blur))) return hr;
    blur->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, D2D1_BORDER_MODE_SOFT);
    ComPtr<ID2D1Image> target;
    dc->GetTarget(&target);

    float k = float(size) / 512.0f;
    auto scale = D2D1::Matrix3x2F::Scale(k, k);
    dc->BeginDraw();
    dc->Clear(D2D1::ColorF(0, 0, 0, 0));
    if (FAILED(hr = dc->EndDraw())) return hr;

    for (const Element& e : icon.elems) {
        std::string svg = icon.header + "\n<defs>\n" + icon.defs + "</defs>\n" + e.xml + "\n</svg>\n";
        ComPtr<ID2D1SvgDocument> doc;
        if (FAILED(hr = loadSvg(dc.Get(), svg, &doc))) {
            fprintf(stderr, "svg element failed (0x%08lx): %s\n", static_cast<unsigned long>(hr), e.xml.c_str());
            return hr;
        }
        if (!e.shadow) {
            dc->BeginDraw();
            dc->SetTransform(scale);
            dc->DrawSvgDocument(doc.Get());
            if (FAILED(hr = dc->EndDraw())) return hr;
            continue;
        }
        ComPtr<ID2D1CommandList> cl;
        if (FAILED(hr = dc->CreateCommandList(&cl))) return hr;
        dc->SetTarget(cl.Get());
        dc->BeginDraw();
        dc->SetTransform(scale);
        dc->DrawSvgDocument(doc.Get());
        hr = dc->EndDraw();
        dc->SetTarget(target.Get());
        if (FAILED(hr) || FAILED(hr = cl->Close())) return hr;
        blur->SetInput(0, cl.Get());
        blur->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, e.sh.std * k * icon.unit);
        dc->BeginDraw();
        dc->SetTransform(D2D1::Matrix3x2F::Identity());
        dc->DrawImage(blur.Get(), D2D1::Point2F(e.sh.dx * k * icon.unit, e.sh.dy * k * icon.unit));
        if (FAILED(hr = dc->EndDraw())) return hr;
        blur->SetInput(0, nullptr);
    }
    return S_OK;
}

HRESULT encodePng(IWICImagingFactory* wic, IWICBitmap* bmp, std::vector<BYTE>& out) {
    ComPtr<IStream> s;
    HRESULT hr = CreateStreamOnHGlobal(nullptr, TRUE, &s);
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> fr;
    if (FAILED(hr) || FAILED(hr = wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) ||
        FAILED(hr = enc->Initialize(s.Get(), WICBitmapEncoderNoCache)) ||
        FAILED(hr = enc->CreateNewFrame(&fr, nullptr)) || FAILED(hr = fr->Initialize(nullptr)))
        return hr;
    // ICO 里的 PNG 用非预乘 BGRA：WriteSource 会自动从 PBGRA 转换
    WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
    UINT w, h;
    bmp->GetSize(&w, &h);
    if (FAILED(hr = fr->SetSize(w, h)) || FAILED(hr = fr->SetPixelFormat(&pf)) ||
        FAILED(hr = fr->WriteSource(bmp, nullptr)) || FAILED(hr = fr->Commit()) || FAILED(hr = enc->Commit()))
        return hr;
    STATSTG stat;
    s->Stat(&stat, STATFLAG_NONAME);
    out.resize(size_t(stat.cbSize.QuadPart));
    LARGE_INTEGER zero{};
    s->Seek(zero, STREAM_SEEK_SET, nullptr);
    ULONG got = 0;
    return s->Read(out.data(), ULONG(out.size()), &got);
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc != 4 && argc != 6) {
        fprintf(stderr, "usage: make_icon <out.ico> <preview.png|-> <a.svg> [<large.svg> <switch-size>]\n");
        return 2;
    }
    const wchar_t* outIco = argv[1];
    const wchar_t* preview = wcscmp(argv[2], L"-") == 0 ? nullptr : argv[2];
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    Icon small, large;
    if (!parse(readFile(argv[3]), small) || (argc == 6 && !parse(readFile(argv[4]), large))) {
        fprintf(stderr, "cannot parse svg\n");
        return 1;
    }
    UINT cut = argc == 6 ? UINT(_wtoi(argv[5])) : 100000;
    ComPtr<ID2D1Factory1> f;
    ComPtr<IWICImagingFactory> wic;
    D2D1_FACTORY_OPTIONS fo{};
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), &fo,
                                 reinterpret_cast<void**>(f.GetAddressOf()))) ||
        FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))))
        return 1;

    const UINT sizes[] = {16, 20, 24, 32, 40, 48, 64, 96, 128, 256};
    std::vector<std::vector<BYTE>> pngs;
    std::vector<ComPtr<IWICBitmap>> bmps;
    for (UINT s : sizes) {
        ComPtr<IWICBitmap> bmp;
        HRESULT hr = render(f.Get(), wic.Get(), s < cut ? small : large, s, bmp);
        std::vector<BYTE> png;
        if (FAILED(hr) || FAILED(hr = encodePng(wic.Get(), bmp.Get(), png))) {
            fprintf(stderr, "size %u failed: 0x%08lx\n", s, static_cast<unsigned long>(hr));
            return 1;
        }
        pngs.push_back(std::move(png));
        bmps.push_back(bmp);
    }

    // ICO：ICONDIR + 每个尺寸一个 ICONDIRENTRY，图像数据全部是 PNG（Vista 起支持）
    std::ofstream o(outIco, std::ios::binary);
    auto u16 = [&](unsigned v) { o.put(char(v & 0xFF)).put(char(v >> 8)); };
    auto u32 = [&](unsigned v) { u16(v & 0xFFFF); u16(v >> 16); };
    u16(0);
    u16(1);
    u16(unsigned(pngs.size()));
    unsigned offset = 6 + 16 * unsigned(pngs.size());
    for (size_t i = 0; i < pngs.size(); ++i) {
        o.put(char(sizes[i] >= 256 ? 0 : sizes[i])).put(char(sizes[i] >= 256 ? 0 : sizes[i]));
        o.put(0).put(0);
        u16(1);
        u16(32);
        u32(unsigned(pngs[i].size()));
        u32(offset);
        offset += unsigned(pngs[i].size());
    }
    for (auto& p : pngs) o.write(reinterpret_cast<const char*>(p.data()), std::streamsize(p.size()));
    o.close();
    printf("wrote %zu sizes to %ls\n", pngs.size(), outIco);

    if (preview) {  // 预览：各尺寸并排，放在浅色和深色底上各一行
        UINT W = 0;
        for (UINT s : sizes) W += s + 16;
        UINT H = 2 * (256 + 32);
        ComPtr<IWICBitmap> prev;
        HRESULT hr = wic->CreateBitmap(W + 16, H, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &prev);
        if (FAILED(hr)) { fprintf(stderr, "preview bitmap 0x%08lx\n", static_cast<unsigned long>(hr)); return 1; }
        ComPtr<ID2D1RenderTarget> rt;
        auto rp = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
                                               D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
        hr = f->CreateWicBitmapRenderTarget(prev.Get(), &rp, &rt);
        if (FAILED(hr)) { fprintf(stderr, "preview rt 0x%08lx\n", static_cast<unsigned long>(hr)); return 1; }
        ComPtr<ID2D1SolidColorBrush> br;
        rt->CreateSolidColorBrush(D2D1::ColorF(0.95f, 0.95f, 0.95f), &br);
        rt->BeginDraw();
        rt->FillRectangle(D2D1::RectF(0, 0, float(W + 16), float(H) / 2), br.Get());
        br->SetColor(D2D1::ColorF(0.13f, 0.13f, 0.14f));
        rt->FillRectangle(D2D1::RectF(0, float(H) / 2, float(W + 16), float(H)), br.Get());
        for (int row = 0; row < 2; ++row) {
            float x = 16;
            for (size_t i = 0; i < bmps.size(); ++i) {
                ComPtr<ID2D1Bitmap> b;
                hr = rt->CreateBitmapFromWicBitmap(bmps[i].Get(), &b);
                if (FAILED(hr)) { fprintf(stderr, "preview bmp %zu 0x%08lx\n", i, static_cast<unsigned long>(hr)); continue; }
                float y = float(row) * float(H) / 2 + 16 + (256 - float(sizes[i])) / 2;
                rt->DrawBitmap(b.Get(), D2D1::RectF(x, y, x + float(sizes[i]), y + float(sizes[i])));
                x += float(sizes[i]) + 16;
            }
        }
        rt->EndDraw();
        std::vector<BYTE> png;
        encodePng(wic.Get(), prev.Get(), png);
        std::ofstream p(preview, std::ios::binary);
        p.write(reinterpret_cast<const char*>(png.data()), std::streamsize(png.size()));
        printf("preview %ls\n", preview);
    }
    bmps.clear();  // COM 对象要在 CoUninitialize 之前释放
    wic.Reset();
    f.Reset();
    CoUninitialize();
    return 0;
}

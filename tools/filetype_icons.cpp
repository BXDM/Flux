// 开发工具（只在 Windows 上运行，不随产物分发）：视频文件类型图标，带格式名标签。
//   filetype_icons preview <out.png>          审阅图：A 统一蓝 / B 按格式分色，各格式 256 px + 尺寸阶梯
//   filetype_icons ico <A|B> <outdir>         每种格式一个 ft_<ext>.ico（16–256，PNG 压缩）
//   filetype_icons app <app.ico> [预览.png]    软件图标：同一个胶片造型（蓝），不挂格式名标签
//
// 造型沿用 Flux 现在的视频文件图标（折角文档 + 左下白色圆角标签 + 柔和投影），
// 借鉴暴风影音：格式名直接写在标签上（5.75 的做法），可按格式分色（5.30 的做法）。
// 标签文字要用 DirectWrite 画（D2D 的 SVG 不支持 <text>），所以整个图标用 D2D 几何直接画，同 Flick 的工具。
// ≤ 32 px 字看不清，用简化版：文档 + 大播放三角，不写字。
#include <d2d1_3.h>
#include <d2d1effects.h>
#include <dwrite.h>
#include <shlwapi.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cwchar>
#include <fstream>
#include <initializer_list>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

struct Palette {
    UINT32 top, mid, bottom;  // 文档渐变（浅 → 深）
    UINT32 ink;               // 标签文字
    UINT32 shadow;            // 投影色
};

struct Fmt {
    const wchar_t* label;
    const wchar_t* ext;
    Palette pal;  // 方案 B 用；方案 A 全部用蓝色
};

int gHoles = 4;
// 软件图标模式：同一个胶片造型，不挂格式名标签，底边 4 个孔画全，卡片稍大、上下居中
bool gApp = false;
struct Ctx;
// 标签字体（审阅图里对比几种）
// 定稿：Arial Black（DirectWrite 里是 Arial 家族的 Black 字重），不描边
const wchar_t* gFace = L"Arial";
DWRITE_FONT_WEIGHT gWeight = DWRITE_FONT_WEIGHT_BLACK;

  // 横胶片每排齿孔数（审阅图里对比 4 和 3）

const Palette kBlue{0x8FDBFF, 0x3EA6F7, 0x1D6FE3, 0x2478E8, 0x1A5BB8};
const Palette kIndigo{0xB4C1FF, 0x6476F2, 0x3E4ED6, 0x4757DE, 0x2D3A9E};
const Palette kGold{0xFFE38F, 0xF6B52C, 0xD98C08, 0xC77F05, 0x8F5C00};
// 与 src/register.cpp 的扩展名列表、src/res/resource.h 的 IDI_FT_* 顺序一致
const Fmt kFmts[] = {
    {L"MP4", L"mp4", kBlue},
    {L"M4V", L"m4v", kBlue},
    {L"MKV", L"mkv", {0xD3B8FF, 0x9466F2, 0x6A33D6, 0x7440E0, 0x4E2AA0}},
    {L"MOV", L"mov", {0xC3CEE0, 0x7B8DAA, 0x55667F, 0x5D708C, 0x3E4C60}},
    {L"WEBM", L"webm", {0x96EBB8, 0x2CBF7E, 0x0E9159, 0x139A60, 0x0B6B42}},
    {L"AVI", L"avi", {0xFFD19A, 0xFF9447, 0xE8661F, 0xE56A1E, 0xB24A10}},
    {L"WMV", L"wmv", {0x9AE8FF, 0x2BB3E8, 0x0B82C6, 0x0E8ACF, 0x08608F}},
    {L"FLV", L"flv", {0xFFA8A8, 0xF2575F, 0xCF2B3B, 0xD8313F, 0x9C1E2B}},
    {L"TS", L"ts", kIndigo},
    {L"M2TS", L"m2ts", kIndigo},
    {L"MTS", L"mts", kIndigo},
    {L"3GP", L"3gp", {0xA0F0E2, 0x2EC4A6, 0x0E9680, 0x0F9A84, 0x0A6B5A}},
    {L"MPG", L"mpg", kGold},
    {L"MPEG", L"mpeg", kGold},
    {L"OGV", L"ogv", {0xFFB8DA, 0xF0629F, 0xCC2F78, 0xD23580, 0x951F55}},
};

struct Ctx {
    ComPtr<ID2D1Factory1> f;
    ComPtr<IWICImagingFactory> wic;
    ComPtr<IDWriteFactory> dw;
};

// 在 r 里居中写 text。用字形轮廓画：填充后再沿轮廓描一圈同色边（gBolden × 字号），
// 字体本身最粗只有 Bold 时也能再加粗，边缘仍然干净。字高（实际字形外框）约占框高 gTextH，太宽就缩到框宽 84%
float gBolden = 0.0f;
float gTextH = 0.56f * 0.85f;  // 字号再缩到 0.85（标签大小不变）
void drawLabel(Ctx& c, ID2D1DeviceContext* dc, const wchar_t* text, D2D1_RECT_F r, ID2D1Brush* br) {
    ComPtr<IDWriteFontCollection> fc;
    c.dw->GetSystemFontCollection(&fc);
    UINT32 idx = 0;
    BOOL exists = FALSE;
    fc->FindFamilyName(gFace, &idx, &exists);
    if (!exists) return;
    ComPtr<IDWriteFontFamily> fam;
    ComPtr<IDWriteFont> font;
    ComPtr<IDWriteFontFace> face;
    fc->GetFontFamily(idx, &fam);
    fam->GetFirstMatchingFont(gWeight, DWRITE_FONT_STRETCH_NORMAL, DWRITE_FONT_STYLE_NORMAL, &font);
    font->CreateFontFace(&face);
    const UINT32 n = UINT32(wcslen(text));
    std::vector<UINT32> cps(text, text + n);
    std::vector<UINT16> gi(n);
    face->GetGlyphIndices(cps.data(), n, gi.data());
    std::vector<DWRITE_GLYPH_METRICS> gm(n);
    face->GetDesignGlyphMetrics(gi.data(), n, gm.data());
    DWRITE_FONT_METRICS fm;
    face->GetMetrics(&fm);
    const float em = 100;
    std::vector<float> adv(n);
    for (UINT32 i = 0; i < n; ++i) adv[i] = float(gm[i].advanceWidth) * em / float(fm.designUnitsPerEm);
    ComPtr<ID2D1PathGeometry> g;
    ComPtr<ID2D1GeometrySink> sink;
    c.f->CreatePathGeometry(&g);
    g->Open(&sink);
    face->GetGlyphRunOutline(em, gi.data(), adv.data(), nullptr, n, FALSE, FALSE, sink.Get());
    sink->Close();
    D2D1_RECT_F bb;
    g->GetBounds(nullptr, &bb);
    const float gw = bb.right - bb.left, gh = bb.bottom - bb.top;
    const float bw = r.right - r.left, bh = r.bottom - r.top;
    float scale = bh * gTextH / gh;
    if (gw * scale > bw * 0.84f * 0.85f) scale = bw * 0.84f * 0.85f / gw;
    D2D1_MATRIX_3X2_F old;
    dc->GetTransform(&old);
    const float cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
    dc->SetTransform(D2D1::Matrix3x2F::Translation(-(bb.left + bb.right) / 2, -(bb.top + bb.bottom) / 2) *
                     D2D1::Matrix3x2F::Scale(scale, scale) * D2D1::Matrix3x2F::Translation(cx, cy) * old);
    dc->FillGeometry(g.Get(), br);
    if (gBolden > 0) {
        D2D1_STROKE_STYLE_PROPERTIES sp{};
        sp.lineJoin = D2D1_LINE_JOIN_ROUND;
        ComPtr<ID2D1StrokeStyle> st;
        c.f->CreateStrokeStyle(sp, nullptr, 0, &st);
        dc->DrawGeometry(g.Get(), br, em * gBolden, st.Get());
    }
    dc->SetTransform(old);
}


D2D1_COLOR_F rgb(UINT32 c, float a = 1) { return D2D1::ColorF(c, a); }

ComPtr<ID2D1LinearGradientBrush> grad(ID2D1DeviceContext* dc, std::initializer_list<D2D1_GRADIENT_STOP> st,
                                      D2D1_POINT_2F a, D2D1_POINT_2F b) {
    ComPtr<ID2D1GradientStopCollection> c;
    dc->CreateGradientStopCollection(st.begin(), UINT32(st.size()), &c);
    ComPtr<ID2D1LinearGradientBrush> br;
    dc->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(a, b), c.Get(), &br);
    return br;
}

// 512 网格里的文档外形（左边 x0，宽 408，上 20 下 492）：三个圆角 50，右上折角 133
ComPtr<ID2D1PathGeometry> docPath(ID2D1Factory1* f, float x0) {
    ComPtr<ID2D1PathGeometry> g;
    ComPtr<ID2D1GeometrySink> s;
    f->CreatePathGeometry(&g);
    g->Open(&s);
    const float L = x0, R = x0 + 408, T = 20, B = 492, r = 50, fold = 133;
    s->BeginFigure(D2D1::Point2F(L + r, T), D2D1_FIGURE_BEGIN_FILLED);
    s->AddLine(D2D1::Point2F(R - fold, T));
    s->AddLine(D2D1::Point2F(R, T + fold));
    s->AddLine(D2D1::Point2F(R, B - r));
    s->AddQuadraticBezier(D2D1::QuadraticBezierSegment(D2D1::Point2F(R, B), D2D1::Point2F(R - r, B)));
    s->AddLine(D2D1::Point2F(L + r, B));
    s->AddQuadraticBezier(D2D1::QuadraticBezierSegment(D2D1::Point2F(L, B), D2D1::Point2F(L, B - r)));
    s->AddLine(D2D1::Point2F(L, T + r));
    s->AddQuadraticBezier(D2D1::QuadraticBezierSegment(D2D1::Point2F(L, T), D2D1::Point2F(L + r, T)));
    s->EndFigure(D2D1_FIGURE_END_CLOSED);
    s->Close();
    return g;
}

// 折角（三角形翻页）
ComPtr<ID2D1PathGeometry> foldPath(ID2D1Factory1* f, float x0) {
    ComPtr<ID2D1PathGeometry> g;
    ComPtr<ID2D1GeometrySink> s;
    f->CreatePathGeometry(&g);
    g->Open(&s);
    const float R = x0 + 408, fx = R - 133;
    s->BeginFigure(D2D1::Point2F(fx, 20), D2D1_FIGURE_BEGIN_FILLED);
    s->AddLine(D2D1::Point2F(fx, 113));
    s->AddQuadraticBezier(D2D1::QuadraticBezierSegment(D2D1::Point2F(fx, 153), D2D1::Point2F(fx + 40, 153)));
    s->AddLine(D2D1::Point2F(R, 153));
    s->EndFigure(D2D1_FIGURE_END_CLOSED);
    s->Close();
    return g;
}

// 圆角播放三角（重心 cx, cy，高 h）：填充 + 同色粗圆角描边，角就圆了
void playTriangle(ID2D1DeviceContext* dc, ID2D1Factory1* f, float cx, float cy, float h, float round, ID2D1Brush* br) {
    ComPtr<ID2D1PathGeometry> g;
    ComPtr<ID2D1GeometrySink> s;
    f->CreatePathGeometry(&g);
    g->Open(&s);
    const float w = h * 0.87f;
    s->BeginFigure(D2D1::Point2F(cx - w / 3, cy - h / 2), D2D1_FIGURE_BEGIN_FILLED);
    s->AddLine(D2D1::Point2F(cx - w / 3, cy + h / 2));
    s->AddLine(D2D1::Point2F(cx + w * 2 / 3, cy));
    s->EndFigure(D2D1_FIGURE_END_CLOSED);
    s->Close();
    D2D1_STROKE_STYLE_PROPERTIES sp{};
    sp.lineJoin = D2D1_LINE_JOIN_ROUND;
    ComPtr<ID2D1StrokeStyle> st;
    f->CreateStrokeStyle(sp, nullptr, 0, &st);
    dc->FillGeometry(g.Get(), br);
    dc->DrawGeometry(g.Get(), br, round, st.Get());
}

// 带模糊的投影：draw() 画进命令列表，高斯模糊后偏移叠上去（偏移、模糊半径都按 512 网格给）
template <class Fn>
void shadow(ID2D1DeviceContext* dc, float k, float blur, float dx, float dy, Fn&& draw) {
    ComPtr<ID2D1Image> target;
    dc->GetTarget(&target);
    ComPtr<ID2D1CommandList> cl;
    dc->CreateCommandList(&cl);
    dc->SetTarget(cl.Get());
    draw();
    dc->SetTarget(target.Get());
    cl->Close();
    ComPtr<ID2D1Effect> fx;
    dc->CreateEffect(CLSID_D2D1GaussianBlur, &fx);
    fx->SetInput(0, cl.Get());
    fx->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, blur * k);
    fx->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, D2D1_BORDER_MODE_SOFT);
    D2D1_MATRIX_3X2_F m;
    dc->GetTransform(&m);
    dc->SetTransform(D2D1::Matrix3x2F::Identity());
    dc->DrawImage(fx.Get(), D2D1::Point2F(dx * k, dy * k));
    dc->SetTransform(m);
}

// 画一个图标（dc 已清空，变换为单位矩阵），边长 size 像素
void drawIcon(Ctx& c, ID2D1DeviceContext* dc, const Fmt& fm, const Palette& p, float size) {
    const float k = size / 512.0f;
    const auto base = D2D1::Matrix3x2F::Scale(k, k);
    dc->SetTransform(base);
    ComPtr<ID2D1SolidColorBrush> sb;
    dc->CreateSolidColorBrush(rgb(0xFFFFFF), &sb);
    ID2D1Factory1* f = c.f.Get();

    if (size <= 32) {  // 简化版：文档稍窄居中，大播放三角，不写字、不画投影
        const float x0 = 52;
        auto doc = docPath(f, x0);
        auto g = grad(dc, {{0, rgb(p.top)}, {0.45f, rgb(p.mid)}, {1, rgb(p.bottom)}}, D2D1::Point2F(120, 20),
                      D2D1::Point2F(330, 492));
        dc->FillGeometry(doc.Get(), g.Get());
        auto fg = grad(dc, {{0, rgb(0xFFFFFF)}, {1, rgb(p.top)}}, D2D1::Point2F(330, 20), D2D1::Point2F(460, 150));
        dc->FillGeometry(foldPath(f, x0).Get(), fg.Get());
        sb->SetColor(rgb(0xFFFFFF, 0.97f));
        playTriangle(dc, f, 248, 310, 170, 48, sb.Get());
        return;
    }

    // 文档整体右移 36，给左下伸出去的标签留位置（和现在的 filetype-large.svg 一致）
    const float x0 = 68;
    auto doc = docPath(f, x0);
    shadow(dc, k, 14, 0, 12, [&] {  // 文档整体的柔和投影
        sb->SetColor(rgb(p.shadow, 0.35f));
        dc->FillGeometry(doc.Get(), sb.Get());
    });
    auto g = grad(dc, {{0, rgb(p.top)}, {0.55f, rgb(p.mid)}, {1, rgb(p.bottom)}}, D2D1::Point2F(150, 20),
                  D2D1::Point2F(330, 492));
    dc->FillGeometry(doc.Get(), g.Get());
    // 上半部高光
    auto hl = grad(dc, {{0, rgb(0xFFFFFF, 0.35f)}, {0.5f, rgb(0xFFFFFF, 0)}}, D2D1::Point2F(0, 20), D2D1::Point2F(0, 492));
    dc->FillGeometry(doc.Get(), hl.Get());
    // 折角：先一层模糊投影，再浅色翻页
    auto fold = foldPath(f, x0);
    shadow(dc, k, 9, -4, 8, [&] {
        sb->SetColor(rgb(p.shadow, 0.35f));
        dc->FillGeometry(fold.Get(), sb.Get());
    });
    auto fg = grad(dc, {{0, rgb(0xFFFFFF)}, {1, rgb(p.top)}}, D2D1::Point2F(343, 20), D2D1::Point2F(476, 153));
    dc->FillGeometry(fold.Get(), fg.Get());

    // 画面区：白色圆角播放三角（标签上方）
    sb->SetColor(rgb(0xFFFFFF, 0.95f));
    playTriangle(dc, f, 262, 178, 116, 30, sb.Get());

    // 左下白色圆角标签，写格式名
    const D2D1_ROUNDED_RECT tag = D2D1::RoundedRect(D2D1::RectF(36, 300, 394, 434), 32, 32);
    shadow(dc, k, 12, 0, 12, [&] {
        sb->SetColor(rgb(p.shadow, 0.35f));
        dc->FillRoundedRectangle(tag, sb.Get());
    });
    auto tg = grad(dc, {{0, rgb(0xFFFFFF)}, {1, rgb(0xEAF2FF)}}, D2D1::Point2F(0, 300), D2D1::Point2F(0, 434));
    dc->FillRoundedRectangle(tag, tg.Get());
    sb->SetColor(rgb(0xFFFFFF, 0.9f));
    dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(66, 302, 364, 305), 1.5f, 1.5f), sb.Get());  // 顶边一道亮线

    // 文字：粗体，按字数缩放，在标签里居中
    const size_t n = wcslen(fm.label);
    const float fsz = n >= 4 ? 84.0f : 100.0f;
    ComPtr<IDWriteTextFormat> tf;
    c.dw->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_BLACK, DWRITE_FONT_STYLE_NORMAL,
                           DWRITE_FONT_STRETCH_NORMAL, fsz, L"en-us", &tf);
    tf->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    tf->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    sb->SetColor(rgb(p.ink));
    dc->DrawText(fm.label, UINT32(n), tf.Get(), D2D1::RectF(36, 296, 394, 434), sb.Get());
}


// 胶片造型：横向长方形（aspect = 宽 / 高，4:3 或 5:4），上下两条深色片边带一排齿孔，中间画面区放播放三角，
// 格式名标签挂在底边正中。≤ 32 px 用简化版：上下片边各 3 个孔 + 播放三角，不写字
void drawFilm(Ctx& c, ID2D1DeviceContext* dc, const Fmt& fm, const Palette& p, float size, float aspect) {
    // 软件图标照 Flick 的卡片规格：宽占满画布 98%、5:4、不加外投影，任务栏里和 Flick 一样大
    if (gApp) aspect = 1.25f;
    const float k = size / 512.0f;
    dc->SetTransform(D2D1::Matrix3x2F::Scale(k, k));
    ComPtr<ID2D1SolidColorBrush> sb;
    dc->CreateSolidColorBrush(rgb(0xFFFFFF), &sb);
    ID2D1Factory1* f = c.f.Get();
    const bool small = size <= 32 && !gApp;  // 软件图标不分尺寸：任何大小都是同一个完整造型，只等比缩放

    const float W = small ? 492 : gApp ? 502 : 468;
    const float Hh = W / aspect;
    const float L = (512 - W) / 2, R = L + W;
    // 文件图标上移一点，给下面的标签留位置；软件图标没有标签，上下居中
    const float T = small || gApp ? (512 - Hh) / 2 : (480 - Hh) / 2, B = T + Hh;
    const float rad = small ? 60 : gApp ? W * 0.14f : 40;  // 软件图标圆角同 Flick（宽的 14%）
    const D2D1_ROUNDED_RECT frame = D2D1::RoundedRect(D2D1::RectF(L, T, R, B), rad, rad);

    if (!small && !gApp)
        shadow(dc, k, 14, 0, 12, [&] {
            sb->SetColor(rgb(p.shadow, 0.35f));
            dc->FillRoundedRectangle(frame, sb.Get());
        });
    auto g = grad(dc, {{0, rgb(p.top)}, {0.55f, rgb(p.mid)}, {1, rgb(p.bottom)}}, D2D1::Point2F(L + W * 0.3f, T),
                  D2D1::Point2F(L + W * 0.6f, B));
    dc->FillRoundedRectangle(frame, g.Get());

    if (small) {
        // 小尺寸也是胶片：上下两条深色片边、各 3 个白孔（4 个放不下），中间播放三角。
        // 标题栏（24 px）、任务栏（32 px）、资源管理器小图标用的都是这几档，不能只剩个三角
        const float sband = Hh * 0.22f, shs = sband * 0.56f, smargin = W * 0.15f;
        ComPtr<ID2D1RoundedRectangleGeometry> sclip;
        f->CreateRoundedRectangleGeometry(frame, &sclip);
        ComPtr<ID2D1Layer> slayer;
        dc->CreateLayer(&slayer);
        dc->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), sclip.Get()), slayer.Get());
        sb->SetColor(rgb(p.shadow, 0.6f));
        dc->FillRectangle(D2D1::RectF(L, T, R, T + sband), sb.Get());
        dc->FillRectangle(D2D1::RectF(L, B - sband, R, B), sb.Get());
        dc->PopLayer();
        sb->SetColor(rgb(0xFFFFFF, 0.95f));
        const float sstep = (W - 2 * smargin - shs) / 2;
        for (int i = 0; i < 3; ++i) {
            const float x = L + smargin + sstep * float(i);
            for (float cy : {T + sband / 2, B - sband / 2})
                dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x, cy - shs / 2, x + shs, cy + shs / 2), 12, 12),
                                         sb.Get());
        }
        sb->SetColor(rgb(0xFFFFFF, 0.97f));
        playTriangle(dc, f, 262, 256, (Hh - 2 * sband) * 0.66f, 36, sb.Get());
        return;
    }

    // 片边：上下两条压暗的带子，裁在圆角框里
    const float band = W * 0.16f;  // 片边宽度固定（不随比例变粗）；放得下暴风那样的大方孔
    ComPtr<ID2D1RoundedRectangleGeometry> clipGeo;
    f->CreateRoundedRectangleGeometry(frame, &clipGeo);
    ComPtr<ID2D1Layer> layer;
    dc->CreateLayer(&layer);
    dc->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), clipGeo.Get()), layer.Get());
    sb->SetColor(rgb(p.shadow, 0.55f));
    dc->FillRectangle(D2D1::RectF(L, T, R, T + band), sb.Get());
    dc->FillRectangle(D2D1::RectF(L, B - band, R, B), sb.Get());
    // 画面区高光
    auto hl = grad(dc, {{0, rgb(0xFFFFFF, 0.30f)}, {1, rgb(0xFFFFFF, 0)}}, D2D1::Point2F(0, T + band),
                   D2D1::Point2F(0, B - band));
    dc->FillRectangle(D2D1::RectF(L, T + band, R, B - band), hl.Get());
    dc->PopLayer();

    // 齿孔：上下各一排圆角小方孔，两端留边
    // 照暴风影音：正方形大孔、数量少（8 / 6 / 5 个都嫌密）
    const int holes = gHoles;
    const float hw = band * 0.66f, hh = hw, margin = 58;
    const float step = (W - 2 * margin - hw) / float(holes - 1);
    sb->SetColor(rgb(0xFFFFFF, 0.88f));
    for (int i = 0; i < holes; ++i) {
        const float x = L + margin + step * float(i);
        for (float cy : {T + band / 2, B - band / 2}) {
            // 底边被格式名标签挡住的孔不画（只露半截看着乱）
            const float tagHalf = (wcslen(fm.label) >= 4 ? 272.0f : 236.0f) / 2 + 2;  // 真被标签盖住才不画
            if (!gApp && cy > (T + B) / 2 && x + hw > 256 - tagHalf && x < 256 + tagHalf) continue;
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x, cy - hh / 2, x + hw, cy + hh / 2), 11, 11), sb.Get());
        }
    }

    // 画面区正中的播放三角
    sb->SetColor(rgb(0xFFFFFF, 0.96f));
    playTriangle(dc, f, 262, (T + B) / 2 - (gApp ? 0 : 8), std::min(gApp ? 150.0f : 130.0f, (Hh - 2 * band) * 0.5f), 26,
                 sb.Get());
    if (gApp) return;  // 软件图标不挂格式名标签

    // 标签：挂在底边正中，一半压在片边上
    const size_t n = wcslen(fm.label);
    const float tw = n >= 4 ? 272 : 236, th = 112;
    const float tx = 256 - tw / 2, ty = B - th * 0.42f;
    const D2D1_ROUNDED_RECT tag = D2D1::RoundedRect(D2D1::RectF(tx, ty, tx + tw, ty + th), 28, 28);
    shadow(dc, k, 10, 0, 10, [&] {
        sb->SetColor(rgb(p.shadow, 0.4f));
        dc->FillRoundedRectangle(tag, sb.Get());
    });
    auto tg = grad(dc, {{0, rgb(0xFFFFFF)}, {1, rgb(0xEEF3FB)}}, D2D1::Point2F(0, ty), D2D1::Point2F(0, ty + th));
    dc->FillRoundedRectangle(tag, tg.Get());
    sb->SetColor(rgb(p.ink));
    drawLabel(c, dc, fm.label, D2D1::RectF(tx, ty, tx + tw, ty + th), sb.Get());
}


// 竖胶片（照暴风影音 5.30 的结构）：接近正方形，左边一列片边只有 3 个大方孔，右边画面区放播放三角，
// 格式名标签挂在右上角、伸出右边缘，下面带一个折角，像一条绕过去的彩带。≤ 32 px：方块 + 播放三角
void drawStrip(Ctx& c, ID2D1DeviceContext* dc, const Fmt& fm, const Palette& p, float size) {
    const float k = size / 512.0f;
    dc->SetTransform(D2D1::Matrix3x2F::Scale(k, k));
    ComPtr<ID2D1SolidColorBrush> sb;
    dc->CreateSolidColorBrush(rgb(0xFFFFFF), &sb);
    ID2D1Factory1* f = c.f.Get();
    const bool small = size <= 32;

    const float L = small ? 40 : 44, R = small ? 472 : 448, T = small ? 52 : 52, B = small ? 460 : 468;
    const float rad = small ? 56 : 40;
    const D2D1_ROUNDED_RECT frame = D2D1::RoundedRect(D2D1::RectF(L, T, R, B), rad, rad);
    if (!small)
        shadow(dc, k, 14, 0, 12, [&] {
            sb->SetColor(rgb(p.shadow, 0.35f));
            dc->FillRoundedRectangle(frame, sb.Get());
        });
    auto g = grad(dc, {{0, rgb(p.top)}, {0.55f, rgb(p.mid)}, {1, rgb(p.bottom)}}, D2D1::Point2F(L + 80, T),
                  D2D1::Point2F(R - 60, B));
    dc->FillRoundedRectangle(frame, g.Get());

    const float stripW = small ? 0 : 104;
    if (small) {
        sb->SetColor(rgb(0xFFFFFF, 0.97f));
        playTriangle(dc, f, 262, 256, 200, 44, sb.Get());
        return;
    }

    // 左侧片边（裁在圆角框里）+ 画面区高光
    ComPtr<ID2D1RoundedRectangleGeometry> clipGeo;
    f->CreateRoundedRectangleGeometry(frame, &clipGeo);
    ComPtr<ID2D1Layer> layer;
    dc->CreateLayer(&layer);
    dc->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), clipGeo.Get()), layer.Get());
    sb->SetColor(rgb(p.shadow, 0.5f));
    dc->FillRectangle(D2D1::RectF(L, T, L + stripW, B), sb.Get());
    auto hl = grad(dc, {{0, rgb(0xFFFFFF, 0.32f)}, {0.6f, rgb(0xFFFFFF, 0)}}, D2D1::Point2F(0, T), D2D1::Point2F(0, B));
    dc->FillRectangle(D2D1::RectF(L + stripW, T, R, B), hl.Get());
    dc->PopLayer();

    // 3 个大方孔
    const float hs = 54, hx = L + (stripW - hs) / 2;
    sb->SetColor(rgb(0xFFFFFF, 0.9f));
    for (float fy : {0.2f, 0.5f, 0.8f}) {
        const float cy = T + (B - T) * fy;
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(hx, cy - hs / 2, hx + hs, cy + hs / 2), 12, 12), sb.Get());
    }

    // 画面区的播放三角（在标签下方居中）
    sb->SetColor(rgb(0xFFFFFF, 0.96f));
    playTriangle(dc, f, (L + stripW + R) / 2 + 4, 318, 128, 30, sb.Get());

    // 右上角标签：伸出右边缘 30，下面一个深色折角
    const size_t n = wcslen(fm.label);
    const float over = 30, tr = R + over, th = 100, ty = T + 40;
    const float tl = L + stripW + (n >= 4 ? 12 : 44);
    const D2D1_ROUNDED_RECT tag = D2D1::RoundedRect(D2D1::RectF(tl, ty, tr, ty + th), 24, 24);
    ComPtr<ID2D1PathGeometry> foldG;
    ComPtr<ID2D1GeometrySink> fs;
    f->CreatePathGeometry(&foldG);
    foldG->Open(&fs);
    fs->BeginFigure(D2D1::Point2F(R - 2, ty + th - 24), D2D1_FIGURE_BEGIN_FILLED);
    fs->AddLine(D2D1::Point2F(tr - 6, ty + th - 24));
    fs->AddLine(D2D1::Point2F(R - 2, ty + th + 26));
    fs->EndFigure(D2D1_FIGURE_END_CLOSED);
    fs->Close();
    sb->SetColor(rgb(p.shadow, 0.9f));
    dc->FillGeometry(foldG.Get(), sb.Get());
    shadow(dc, k, 10, 0, 10, [&] {
        sb->SetColor(rgb(p.shadow, 0.4f));
        dc->FillRoundedRectangle(tag, sb.Get());
    });
    auto tg = grad(dc, {{0, rgb(0xFFFFFF)}, {1, rgb(0xEEF3FB)}}, D2D1::Point2F(0, ty), D2D1::Point2F(0, ty + th));
    dc->FillRoundedRectangle(tag, tg.Get());
    ComPtr<IDWriteTextFormat> tf;
    c.dw->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_BLACK, DWRITE_FONT_STYLE_NORMAL,
                           DWRITE_FONT_STRETCH_NORMAL, n >= 4 ? 66.0f : 76.0f, L"en-us", &tf);
    tf->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    tf->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    sb->SetColor(rgb(p.ink));
    dc->DrawText(fm.label, UINT32(n), tf.Get(), D2D1::RectF(tl, ty - 3, tr, ty + th), sb.Get());
}

// shape：0 = 折角文档，1 = 胶片 4:3，2 = 胶片 5:4，3 = 竖胶片（暴风 5.30 结构）
ComPtr<IWICBitmap> render(Ctx& c, const Fmt& fm, const Palette& p, UINT size, int shape = 1) {
    ComPtr<IWICBitmap> bmp;
    c.wic->CreateBitmap(size, size, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp);
    ComPtr<ID2D1RenderTarget> rt;
    auto rp = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
                                           D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                                           96, 96);
    c.f->CreateWicBitmapRenderTarget(bmp.Get(), &rp, &rt);
    ComPtr<ID2D1DeviceContext> dc;
    rt.As(&dc);
    dc->BeginDraw();
    dc->Clear(D2D1::ColorF(0, 0, 0, 0));
    if (shape == 0) drawIcon(c, dc.Get(), fm, p, float(size));
    else if (shape == 3) drawStrip(c, dc.Get(), fm, p, float(size));
    else drawFilm(c, dc.Get(), fm, p, float(size), shape == 2 ? 5.0f / 4.0f : 4.0f / 3.0f);
    dc->EndDraw();
    return bmp;
}

bool savePng(Ctx& c, IWICBitmapSource* src, const wchar_t* path) {
    ComPtr<IWICStream> st;
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> fr;
    UINT w, h;
    src->GetSize(&w, &h);
    WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
    return SUCCEEDED(c.wic->CreateStream(&st)) && SUCCEEDED(st->InitializeFromFilename(path, GENERIC_WRITE)) &&
           SUCCEEDED(c.wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) &&
           SUCCEEDED(enc->Initialize(st.Get(), WICBitmapEncoderNoCache)) && SUCCEEDED(enc->CreateNewFrame(&fr, nullptr)) &&
           SUCCEEDED(fr->Initialize(nullptr)) && SUCCEEDED(fr->SetSize(w, h)) && SUCCEEDED(fr->SetPixelFormat(&pf)) &&
           SUCCEEDED(fr->WriteSource(src, nullptr)) && SUCCEEDED(fr->Commit()) && SUCCEEDED(enc->Commit());
}

std::vector<BYTE> pngBytes(Ctx& c, IWICBitmapSource* src) {
    ComPtr<IStream> s;
    CreateStreamOnHGlobal(nullptr, TRUE, &s);
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> fr;
    UINT w, h;
    src->GetSize(&w, &h);
    WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
    c.wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc);
    enc->Initialize(s.Get(), WICBitmapEncoderNoCache);
    enc->CreateNewFrame(&fr, nullptr);
    fr->Initialize(nullptr);
    fr->SetSize(w, h);
    fr->SetPixelFormat(&pf);
    fr->WriteSource(src, nullptr);
    fr->Commit();
    enc->Commit();
    STATSTG stat;
    s->Stat(&stat, STATFLAG_NONAME);
    std::vector<BYTE> out(size_t(stat.cbSize.QuadPart));
    LARGE_INTEGER zero{};
    s->Seek(zero, STREAM_SEEK_SET, nullptr);
    ULONG got = 0;
    s->Read(out.data(), ULONG(out.size()), &got);
    return out;
}

// 审阅图：两行大图（A 统一蓝 / B 按格式分色），每行 8 种格式 256 px；底下两行各一组尺寸阶梯
int preview(Ctx& c, const wchar_t* out) {
    struct Font {
        const wchar_t* face;
        DWRITE_FONT_WEIGHT w;
        const wchar_t* name;
    };
    const Font fonts[] = {
        {L"Arial", DWRITE_FONT_WEIGHT_BLACK, L"Arial Black · 每排 4 孔 · 统一蓝"},
        {L"Arial", DWRITE_FONT_WEIGHT_BLACK, L"Arial Black · 每排 4 孔 · 按格式分色"},
        {L"Arial", DWRITE_FONT_WEIGHT_BLACK, L"Arial Black · 每排 3 孔 · 统一蓝"},
    };
    const int n = int(std::size(kFmts)), nf = int(std::size(fonts));
    const float cell = 280, pad = 40, labelH = 56, smallH = 150;
    const UINT smalls[] = {48, 64, 96};
    const float W = pad * 2 + cell * float(n);
    const float H = pad + float(nf) * (labelH + cell) + 2 * (labelH + smallH) + pad;
    ComPtr<IWICBitmap> sheet;
    c.wic->CreateBitmap(UINT(W), UINT(H), GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &sheet);
    ComPtr<ID2D1RenderTarget> rt;
    auto rp = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
                                           D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                                           96, 96);
    c.f->CreateWicBitmapRenderTarget(sheet.Get(), &rp, &rt);
    ComPtr<IDWriteTextFormat> tf;
    c.dw->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL,
                           DWRITE_FONT_STRETCH_NORMAL, 26, L"zh-cn", &tf);
    ComPtr<IDWriteTextFormat> small;
    c.dw->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                           DWRITE_FONT_STRETCH_NORMAL, 20, L"zh-cn", &small);
    ComPtr<ID2D1SolidColorBrush> br;
    rt->CreateSolidColorBrush(D2D1::ColorF(0x2B2F36), &br);
    rt->BeginDraw();
    rt->Clear(D2D1::ColorF(0xF3F4F6));
    const float darkTop = pad + float(nf) * (labelH + cell) + labelH + smallH + 10;
    br->SetColor(D2D1::ColorF(0x202124));
    rt->FillRectangle(D2D1::RectF(0, darkTop, W, H), br.Get());
    auto put = [&](IWICBitmap* b, float x, float y) {
        ComPtr<ID2D1Bitmap> d;
        rt->CreateBitmapFromWicBitmap(b, &d);
        D2D1_SIZE_F s = d->GetSize();
        rt->DrawBitmap(d.Get(), D2D1::RectF(x, y, x + s.width, y + s.height));
    };
    auto title = [&](const wchar_t* t, float y, bool dark, IDWriteTextFormat* f, float x = 40, float w = 2000) {
        br->SetColor(D2D1::ColorF(dark ? 0xE8EAED : 0x2B2F36));
        rt->DrawText(t, UINT32(wcslen(t)), f, D2D1::RectF(x, y, x + w, y + labelH), br.Get());
    };
    gHoles = 4;
    float y = pad;
    for (int fi = 0; fi < nf; ++fi) {
        gFace = fonts[fi].face;
        gWeight = fonts[fi].w;
        gBolden = 0;
        gHoles = fi == 2 ? 3 : 4;
        wchar_t t[160];
        swprintf(t, 160, L"%c. %ls", L'A' + fi, fonts[fi].name);
        title(t, y, false, tf.Get());
        y += labelH;
        for (int i = 0; i < n; ++i)
            put(render(c, kFmts[i], fi == 1 ? kFmts[i].pal : kBlue, 256, 1).Get(), pad + cell * float(i) + 12, y);
        y += cell;
    }
    // 小尺寸对比：每种字体 48 / 64 / 96，浅色底一行、深色底一行
    for (int v = 0; v < 2; ++v) {
        const bool dark = v == 1;
        if (dark) y += 10;
        title(dark ? L"小尺寸（深色背景）：48 / 64 / 96 px" : L"小尺寸（浅色背景）：48 / 64 / 96 px，资源管理器里常用的几档",
              y, dark, tf.Get());
        y += labelH;
        float x = pad;
        for (int fi = 0; fi < nf; ++fi) {
            gFace = fonts[fi].face;
            gWeight = fonts[fi].w;
            gBolden = 0;
            gHoles = fi == 2 ? 3 : 4;
            wchar_t t[8];
            swprintf(t, 8, L"%c", L'A' + fi);
            title(t, y + 30, dark, small.Get(), x, 30);
            float xx = x + 30;
            for (UINT s : smalls) {
                put(render(c, kFmts[v == 0 ? 0 : 4], fi == 1 ? kFmts[v == 0 ? 0 : 4].pal : kBlue, s, 1).Get(), xx,
                    y + (96 - float(s)) / 2 + 10);
                xx += float(s) + 18;
            }
            x = xx + 60;
        }
        y += smallH;
    }
    rt->EndDraw();
    bool ok = savePng(c, sheet.Get(), out);
    wprintf(L"%ls %ls\n", ok ? L"wrote" : L"FAILED", out);
    return ok ? 0 : 1;
}

void writeIco(Ctx& c, const std::wstring& path, const Fmt& fm, const Palette& p) {
    const UINT sizes[] = {16, 20, 24, 32, 40, 48, 64, 96, 128, 256};
    std::vector<std::vector<BYTE>> pngs;
    for (UINT s : sizes) pngs.push_back(pngBytes(c, render(c, fm, p, s).Get()));
    std::ofstream o(path.c_str(), std::ios::binary);
    auto u16 = [&](unsigned v) { o.put(char(v & 0xFF)).put(char(v >> 8)); };
    auto u32 = [&](unsigned v) { u16(v & 0xFFFF); u16(v >> 16); };
    u16(0);
    u16(1);
    u16(unsigned(pngs.size()));
    unsigned off = 6 + 16 * unsigned(pngs.size());
    for (size_t i = 0; i < pngs.size(); ++i) {
        o.put(char(sizes[i] >= 256 ? 0 : sizes[i])).put(char(sizes[i] >= 256 ? 0 : sizes[i]));
        o.put(0).put(0);
        u16(1);
        u16(32);
        u32(unsigned(pngs[i].size()));
        u32(off);
        off += unsigned(pngs[i].size());
    }
    for (auto& png : pngs) o.write(reinterpret_cast<const char*>(png.data()), std::streamsize(png.size()));
}

// 软件图标：和 MP4 文件图标同一个胶片造型（蓝），不挂标签
int makeApp(Ctx& c, const std::wstring& ico, const wchar_t* previewPng) {
    gApp = true;
    gHoles = 4;
    writeIco(c, ico, kFmts[0], kBlue);
    wprintf(L"wrote %ls\n", ico.c_str());
    if (previewPng) savePng(c, render(c, kFmts[0], kBlue, 256, 1).Get(), previewPng);
    gApp = false;
    return 0;
}

int makeIcos(Ctx& c, bool perFormat, const std::wstring& dir) {
    for (const Fmt& fm : kFmts) {
        writeIco(c, dir + L"\\ft_" + fm.ext + L".ico", fm, perFormat ? fm.pal : kBlue);
        wprintf(L"wrote ft_%ls.ico\n", fm.ext);
    }
    return 0;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    int rc = 2;
    {
        Ctx c;
        D2D1_FACTORY_OPTIONS fo{};
        D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), &fo,
                          reinterpret_cast<void**>(c.f.GetAddressOf()));
        CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&c.wic));
        DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                            reinterpret_cast<IUnknown**>(c.dw.GetAddressOf()));
        std::wstring mode = argc > 1 ? argv[1] : L"";
        if (mode == L"preview" && argc == 3) rc = preview(c, argv[2]);
        else if (mode == L"ico" && argc == 4) rc = makeIcos(c, std::wstring(argv[2]) == L"B", argv[3]);
        else if (mode == L"app" && argc >= 3) rc = makeApp(c, argv[2], argc > 3 ? argv[3] : nullptr);
        else fwprintf(stderr, L"usage: filetype_icons preview <out.png> | ico <A|B> <outdir> | app <app.ico> [preview.png]\n");
    }
    CoUninitialize();
    return rc;
}

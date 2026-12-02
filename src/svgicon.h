// SVG 图标（24×24 viewBox）：用 Direct2D 的 SVG 渲染（Win10 1703+），矢量、抗锯齿、任意 DPI。
// 图标源文件在 src/res/ui/，以 RCDATA 资源嵌进 exe（见 res/resource.h）。与 Folio 同款。
#pragma once

#include <d2d1_3.h>

#include <string_view>

#include "common.h"

namespace fx {

// 读取嵌在 exe 里的 RCDATA 资源（SVG 文本）
std::string_view resourceText(int id);

// 把 SVG 里的 currentColor 换成 color（如 "#FFFFFF"）后建文档
ComPtr<ID2D1SvgDocument> loadSvg(ID2D1DeviceContext5* dc, std::string_view svg, const char* color = nullptr);

// 把 24×24 的图标画进矩形 r
void drawSvg(ID2D1DeviceContext5* dc, ID2D1SvgDocument* doc, D2D1_RECT_F r);

}  // namespace fx

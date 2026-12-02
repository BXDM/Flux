#include "svgicon.h"

#include <shlwapi.h>

#include <string>

namespace fx {

std::string_view resourceText(int id) {
    HRSRC r = FindResourceW(nullptr, MAKEINTRESOURCEW(id), MAKEINTRESOURCEW(10) /* RT_RCDATA */);
    if (!r) return {};
    HGLOBAL g = LoadResource(nullptr, r);
    const void* p = g ? LockResource(g) : nullptr;
    return p ? std::string_view(static_cast<const char*>(p), SizeofResource(nullptr, r)) : std::string_view();
}

ComPtr<ID2D1SvgDocument> loadSvg(ID2D1DeviceContext5* dc, std::string_view svg, const char* color) {
    if (!dc || svg.empty()) return nullptr;
    std::string s(svg);
    if (color)
        for (size_t p; (p = s.find("currentColor")) != std::string::npos;) s.replace(p, 12, color);
    ComPtr<IStream> st;
    st.Attach(SHCreateMemStream(reinterpret_cast<const BYTE*>(s.data()), UINT(s.size())));
    ComPtr<ID2D1SvgDocument> doc;
    if (!st || FAILED(dc->CreateSvgDocument(st.Get(), D2D1::SizeF(24, 24), &doc))) return nullptr;
    return doc;
}

void drawSvg(ID2D1DeviceContext5* dc, ID2D1SvgDocument* doc, D2D1_RECT_F r) {
    if (!doc) return;
    D2D1_MATRIX_3X2_F old;
    dc->GetTransform(&old);
    float sx = (r.right - r.left) / 24.0f, sy = (r.bottom - r.top) / 24.0f;
    dc->SetTransform(D2D1::Matrix3x2F::Scale(sx, sy) * D2D1::Matrix3x2F::Translation(r.left, r.top) * old);
    dc->DrawSvgDocument(doc);
    dc->SetTransform(old);
}

}  // namespace fx

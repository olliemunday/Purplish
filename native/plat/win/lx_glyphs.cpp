// Text and icons for the window's button bar (host/panel_sdl.h), drawn by GDI with the fonts Windows has.
#include "plat/win/lx_int.h"

#include "plat/win/glyphs.h"

namespace win {

bool text_mask(const wchar_t* text, const wchar_t* font, int px, bool bold, std::vector<uint8_t>& alpha, int& w, int& h) {
    HDC dc = CreateCompatibleDC(nullptr);
    if (!dc) return false;
    HFONT f = CreateFontW(-px, 0, 0, 0, bold ? FW_SEMIBOLD : FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS,
                          CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, font);
    HGDIOBJ old_font = SelectObject(dc, f);
    const int n = (int)wcslen(text);
    SIZE s{};
    GetTextExtentPoint32W(dc, text, n, &s);
    bool ok = false;
    if (s.cx > 0 && s.cy > 0) {
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof bi.bmiHeader, bi.bmiHeader.biWidth = s.cx, bi.bmiHeader.biHeight = -s.cy;
        bi.bmiHeader.biPlanes = 1, bi.bmiHeader.biBitCount = 32;
        void* bits = nullptr;
        if (HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0)) {
            HGDIOBJ old_bmp = SelectObject(dc, bmp);
            SetTextColor(dc, RGB(255, 255, 255));
            SetBkColor(dc, RGB(0, 0, 0));
            ok = TextOutW(dc, 0, 0, text, n) && GdiFlush();
            w = s.cx, h = s.cy;
            alpha.resize((size_t)w * h);
            for (size_t i = 0; i < alpha.size(); i++) alpha[i] = ((const uint8_t*)bits)[i * 4 + 1];
            SelectObject(dc, old_bmp);
            DeleteObject(bmp);
        }
    }
    SelectObject(dc, old_font);
    DeleteObject(f);
    DeleteDC(dc);
    return ok;
}

}  // namespace win

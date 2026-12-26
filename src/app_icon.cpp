#include "app_icon.h"
#include <windows.h>
#include <algorithm>

std::vector<uint32_t> appIcon(const std::wstring& exe, int size) {
    HICON icon = nullptr;
    if (size <= 0 || exe.size() >= MAX_PATH) return {};
    const UINT n = PrivateExtractIconsW(exe.c_str(), 0, size, size, &icon, nullptr, 1, LR_DEFAULTCOLOR);
    if (n == 0 || n == UINT(-1) || !icon) return {};
    std::vector<uint32_t> out;
    ICONINFO ii{};
    if (GetIconInfo(icon, &ii)) {
        BITMAPINFO bi{};
        bi.bmiHeader = {sizeof bi.bmiHeader, size, -size, 1, 32, BI_RGB, 0, 0, 0, 0, 0};
        const HDC dc = CreateCompatibleDC(nullptr);
        const auto read = [&](HBITMAP bmp) {
            std::vector<uint32_t> px(size_t(size) * size);
            if (!bmp || GetDIBits(dc, bmp, 0, UINT(size), px.data(), &bi, DIB_RGB_COLORS) != size) px.clear();
            return px;
        };
        out = read(ii.hbmColor);
        // Old icons have a mask in place of alpha: white is see-through.
        if (!out.empty() && std::none_of(out.begin(), out.end(), [](uint32_t p) { return p >> 24; })) {
            const auto mask = read(ii.hbmMask);
            for (size_t i = 0; i < out.size(); ++i)
                out[i] = mask.empty() || !(mask[i] & 0xFFFFFF) ? out[i] | 0xFF000000 : 0;
        }
        DeleteDC(dc);
        if (ii.hbmColor) DeleteObject(ii.hbmColor);
        if (ii.hbmMask) DeleteObject(ii.hbmMask);
    }
    DestroyIcon(icon);
    return out;
}

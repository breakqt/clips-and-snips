#include "pointer.h"

PointerShape decodePointer(const DXGI_OUTDUPL_POINTER_SHAPE_INFO& info, const std::vector<uint8_t>& data) {
    PointerShape s;
    const bool mono = info.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME;
    const bool masked = info.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR;
    const UINT w = info.Width, h = mono ? info.Height / 2 : info.Height, pitch = info.Pitch;
    if (w == 0 || h == 0 || w > 1024 || h > 1024 || pitch < (mono ? (w + 7) / 8 : w * 4) ||
        data.size() < size_t(pitch) * h * (mono ? 2 : 1))
        return s;
    s.width = int(w);
    s.height = int(h);
    s.color.resize(size_t(w) * h);
    s.flip.resize(s.color.size());
    for (UINT y = 0; y < h; ++y)
        for (UINT x = 0; x < w; ++x) {
            uint32_t &color = s.color[size_t(y) * w + x], &flip = s.flip[size_t(y) * w + x];
            if (mono) {  // the AND mask, then below it the XOR mask
                const uint8_t bit = uint8_t(0x80 >> (x % 8));
                const bool keep = data[size_t(y) * pitch + x / 8] & bit;
                const bool on = data[size_t(y + h) * pitch + x / 8] & bit;
                if (!keep) color = on ? 0xFFFFFFFF : 0xFF000000;
                else if (on) flip = 0x00FFFFFF;
            } else {
                uint32_t p;
                memcpy(&p, &data[size_t(y) * pitch + size_t(x) * 4], 4);
                if (!masked) color = p;
                else if (p >> 24) flip = p & 0x00FFFFFF;
                else color = p | 0xFF000000;
            }
        }
    return s;
}

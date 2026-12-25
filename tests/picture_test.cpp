// Pointer, HDR and scaling tests on textures in GPU memory. Opens no window.
#include "../src/converter.h"
#include "../src/displays.h"
#include "../src/sleep_watch.h"
#include <cmath>
#include <functional>

static int g_failed = 0;
#define CHECK(x) \
    do { if (!(x)) { printf("FAILED line %d: %s\n", __LINE__, #x); ++g_failed; } } while (0)

static com_ptr<ID3D11Device> g_dev;
static com_ptr<ID3D11DeviceContext> g_ctx;

static com_ptr<ID3D11Texture2D> texture(int w, int h, DXGI_FORMAT f, const void* data, UINT pitch, UINT bind) {
    D3D11_TEXTURE2D_DESC td{};
    td.Width = UINT(w);
    td.Height = UINT(h);
    td.MipLevels = td.ArraySize = 1;
    td.Format = f;
    td.SampleDesc.Count = 1;
    td.BindFlags = bind;
    const D3D11_SUBRESOURCE_DATA init{data, pitch, 0};
    com_ptr<ID3D11Texture2D> t;
    check(g_dev->CreateTexture2D(&td, data ? &init : nullptr, t.put()), "test texture");
    return t;
}

struct Pixels {
    int w = 0, h = 0;
    std::vector<uint8_t> bytes;  // rows without padding; for NV12 the brightness plane only
    uint32_t bgr(int x, int y) const {
        uint32_t p;
        memcpy(&p, &bytes[(size_t(y) * w + x) * 4], 4);
        return p & 0xFFFFFF;
    }
};

static Pixels read(ID3D11Texture2D* t) {
    D3D11_TEXTURE2D_DESC td;
    t->GetDesc(&td);
    const size_t row = td.Width * (td.Format == DXGI_FORMAT_NV12 ? 1 : 4);
    td.BindFlags = 0;
    td.Usage = D3D11_USAGE_STAGING;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    com_ptr<ID3D11Texture2D> s;
    check(g_dev->CreateTexture2D(&td, nullptr, s.put()), "staging texture");
    g_ctx->CopyResource(s.get(), t);
    D3D11_MAPPED_SUBRESOURCE m;
    check(g_ctx->Map(s.get(), 0, D3D11_MAP_READ, 0, &m), "map");
    Pixels p{int(td.Width), int(td.Height), std::vector<uint8_t>(row * td.Height)};
    for (UINT y = 0; y < td.Height; ++y)
        memcpy(&p.bytes[y * row], static_cast<const uint8_t*>(m.pData) + size_t(y) * m.RowPitch, row);
    g_ctx->Unmap(s.get(), 0);
    return p;
}

static com_ptr<ID3D11Texture2D> sdr(int w, int h, const std::function<uint32_t(int, int)>& at) {
    std::vector<uint32_t> px(size_t(w) * h);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) px[size_t(y) * w + x] = at(x, y) | 0xFF000000;
    return texture(w, h, DXGI_FORMAT_B8G8R8A8_UNORM, px.data(), UINT(w) * 4, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
}

static uint32_t pattern(int x, int y) { return uint32_t(x * 3 % 256) << 16 | uint32_t(y * 5 % 256) << 8 | uint32_t((x + y) % 256); }

static void shapes() {
    DXGI_OUTDUPL_POINTER_SHAPE_INFO i{};
    i.Type = DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME;
    i.Width = 8;
    i.Height = 2;
    i.Pitch = 1;
    const auto m = decodePointer(i, {0b00110000, 0b01010000});  // black, white, nothing, flip
    CHECK(m.width == 8 && m.height == 1);
    CHECK(m.color[0] == 0xFF000000 && m.color[1] == 0xFFFFFFFF && m.color[2] == 0 && m.color[3] == 0);
    CHECK(m.flip[0] == 0 && m.flip[1] == 0 && m.flip[2] == 0 && m.flip[3] == 0xFFFFFF);

    i.Type = DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR;
    i.Width = 2;
    i.Height = 1;
    i.Pitch = 8;
    const auto c = decodePointer(i, {1, 2, 3, 0, 4, 5, 6, 255});
    CHECK(c.color[0] == 0xFF030201 && c.flip[0] == 0 && c.color[1] == 0 && c.flip[1] == 0x060504);
    i.Type = DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR;
    CHECK(decodePointer(i, {1, 2, 3, 128, 0, 0, 0, 0}).color[0] == 0x80030201);
    CHECK(decodePointer(i, {1, 2, 3}).color.empty());  // cut off
}

static void pointer() {
    Converter conv(g_dev.get(), 640, 360, 60);
    Pointer p;
    p.visible = true;
    p.version = 1;
    p.shape.width = p.shape.height = 4;
    p.shape.color.assign(16, 0xFF1020F0);
    p.shape.flip.assign(16, 0);
    p.shape.color[1] = 0;           // see-through
    p.shape.color[2] = 0;           // flips what is below
    p.shape.flip[2] = 0xFFFFFF;
    p.shape.color[3] = 0x80FFFFFF;  // half white

    SourceFrame move;
    move.pointer = &p;
    CHECK(!conv.setInput(move));  // no picture yet

    const auto screen = sdr(640, 360, pattern);
    const auto differs = [&](const Pixels& now) {
        int n = 0;
        for (int y = 0; y < 360; ++y)
            for (int x = 0; x < 640; ++x) n += now.bgr(x, y) != pattern(x, y);
        return n;
    };
    SourceFrame f{screen.get(), {0, 0, 640, 360}, &p};
    p.at = {100, 50};
    CHECK(conv.setInput(f));
    Pixels now = read(conv.picture());
    CHECK(differs(now) == 15);
    CHECK(now.bgr(100, 50) == 0x1020F0 && now.bgr(103, 53) == 0x1020F0);
    CHECK(now.bgr(101, 50) == pattern(101, 50));
    CHECK(now.bgr(102, 50) == (pattern(102, 50) ^ 0xFFFFFF));
    const int half = int(now.bgr(103, 50) & 0xFF), was = int(pattern(103, 50) & 0xFF);
    CHECK(std::abs(half - (was + 255) / 2) <= 2);

    p.at = {-2, -3};  // moved, no new picture: half off the corner, nothing left behind
    CHECK(conv.setInput(move));
    now = read(conv.picture());
    CHECK(now.bgr(0, 0) == 0x1020F0 && now.bgr(1, 0) == 0x1020F0 && differs(now) == 2);
    p.at = {638, 358};
    conv.setInput(move);
    CHECK(differs(read(conv.picture())) == 3);
    p.at = {5000, 10};
    conv.setInput(move);
    CHECK(differs(read(conv.picture())) == 0);

    p.at = {10, 10};
    conv.setInput(move);
    p.shape.width = p.shape.height = 2;  // a new, smaller shape
    p.shape.color.assign(4, 0xFFFFFFFF);
    p.shape.flip.assign(4, 0);
    ++p.version;
    conv.setInput(move);
    now = read(conv.picture());
    CHECK(now.bgr(11, 11) == 0xFFFFFF && differs(now) == 4);
    p.visible = false;
    conv.setInput(move);
    CHECK(differs(read(conv.picture())) == 0);
}

static uint16_t toHalf(float v) {
    if (v == 0) return 0;
    int e;
    const float m = std::frexp(std::abs(v), &e);
    return uint16_t((v < 0 ? 0x8000 : 0) | (e + 14) << 10 | (std::lround(m * 2048) - 1024));
}

static int srgb(double c) { return int(std::lround(255 * (c <= 0.0031308 ? c * 12.92 : 1.055 * std::pow(c, 1 / 2.4) - 0.055))); }

static void hdr() {
    // In multiples of SDR white at 200 nits, on a 1000 nit display.
    const float white = 200, peak = 1000;
    const float in[8][3] = {{0, 0, 0}, {0.2f, 0.2f, 0.2f}, {0.75f, 0.1f, 0.4f}, {1, 1, 1},
                            {2, 2, 2}, {5, 5, 5}, {50, 50, 50}, {4, 2, -0.5f}};
    const int w = 160, h = 128;
    std::vector<uint16_t> px(size_t(w) * h * 4);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            for (int c = 0; c < 4; ++c) px[(size_t(y) * w + x) * 4 + c] = toHalf(c == 3 ? 1.f : in[x % 8][c] * white / 80);
    const auto t = texture(w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, px.data(), w * 8, D3D11_BIND_SHADER_RESOURCE);
    Converter conv(g_dev.get(), 160, 128, 60);
    SourceFrame f{t.get(), {8, 0, w, h}, nullptr, white, peak};  // cropped, as with a window's title bar
    CHECK(conv.setInput(f));
    const Pixels p = read(conv.picture());
    CHECK(p.w == 152);
    const auto red = [&](int i) { return int(p.bgr(i, 5) >> 16); };
    const auto near1 = [](int a, int b) { return std::abs(a - b) <= 1; };
    CHECK(p.bgr(0, 5) == 0);
    CHECK(near1(red(1), srgb(0.2)));
    CHECK(near1(red(2), srgb(0.75)) && near1(int(p.bgr(2, 5) >> 8 & 255), srgb(0.1)) && near1(int(p.bgr(2, 5) & 255), srgb(0.4)));
    CHECK(red(3) >= 240 && red(3) < red(4) && red(4) < 255);  // white stays white, brighter stays brighter
    CHECK(near1(red(5), 255) && red(6) == 255);
    const uint32_t c = p.bgr(7, 5);
    CHECK((c >> 16) > (c >> 8 & 255) && (c >> 8 & 255) > 150 && (c & 255) == 0);  // still orange, not washed out
    printf("  HDR: SDR white becomes %d, twice that %d, the display's peak %d\n", red(3), red(4), red(5));

    // Turning HDR off and on again mid-recording.
    const auto s = sdr(w, h, pattern);
    CHECK(conv.setInput({s.get(), {0, 0, w, h}}));
    CHECK(read(conv.picture()).bgr(9, 9) == pattern(9, 9));
    CHECK(conv.setInput(f) && near1(int(read(conv.picture()).bgr(1, 5) >> 16), srgb(0.2)));
}

static void resolutions() {
    Converter conv(g_dev.get(), 1280, 720, 60);
    const auto out = texture(1280, 720, DXGI_FORMAT_NV12, nullptr, 0, D3D11_BIND_RENDER_TARGET);
    for (const SIZE s : {SIZE{1280, 720}, SIZE{800, 600}, SIZE{641, 361}, SIZE{3440, 1440}, SIZE{720, 1280}, SIZE{1280, 720}}) {
        const auto t = sdr(s.cx, s.cy, [](int, int) { return 0xFFFFFF; });
        CHECK(conv.setInput({t.get(), {0, 0, s.cx, s.cy}}));
        conv.convert(out.get(), 0);
        const Pixels p = read(out.get());
        const auto at = [&](int x, int y) { return int(p.bytes[size_t(y) * 1280 + x]); };
        const double k = std::min(1280.0 / s.cx, 720.0 / s.cy);
        const int barX = int(1280 - s.cx * k) / 2, barY = int(720 - s.cy * k) / 2;
        CHECK(at(640, 360) >= 233);  // white, and centred
        CHECK(at(barX + 6, barY + 6) >= 233 && at(1273 - barX, 713 - barY) >= 233);
        if (barX > 8) CHECK(at(barX - 6, 360) <= 18 && at(1285 - barX, 360) <= 18);
        if (barY > 8) CHECK(at(640, barY - 6) <= 18 && at(640, 725 - barY) <= 18);
    }
}

static void sleep() {
    SleepWatch w;
    CHECK(!w.slept(5000, 100));                // the first look
    CHECK(!w.slept(5000.016, 100.016));
    CHECK(!w.slept(5008, 108));                // a long hitch is not sleep
    CHECK(w.slept(5011, 108.5));               // 2.5 s asleep
    CHECK(!w.slept(5011.016, 108.516));
    CHECK(w.slept(5111, 208.5));               // frozen by modern standby
    SleepWatch real;
    real.slept(nowSec(), awakeSec());
    Sleep(50);
    CHECK(!real.slept(nowSec(), awakeSec()));  // both clocks run alike
}

static void displays() {
    Displays d;
    const HMONITOR mon = MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
    CHECK(d.adapterFor(mon));
    const DisplayColor first = d.colorOf(mon);
    const double t = nowSec();
    for (int i = 0; i < 20; ++i) d.colorOf(mon);
    printf("  main monitor: HDR %s, white %.0f, peak %.0f nits; asking takes %.2f ms\n", first.hdr ? "on" : "off", first.white,
           first.peak, (nowSec() - t) * 50);
    CHECK(!d.adapterFor(nullptr) && !d.colorOf(nullptr).hdr);
}

int main() {
    try {
        winrt::init_apartment();
        check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr, 0,
                                D3D11_SDK_VERSION, g_dev.put(), nullptr, g_ctx.put()), "D3D11CreateDevice");
        shapes();
        pointer();
        hdr();
        resolutions();
        sleep();
        displays();
    } catch (const std::exception& e) {
        printf("FAILED: %s\n", e.what());
        ++g_failed;
    }
    puts(g_failed ? "picture tests FAILED" : "picture tests passed");
    return g_failed != 0;
}

// Drives the preview player without a window, muted: player_test <clip.mp4>
#include "../src/player.h"
#include <cmath>
#include <cstdio>

static int g_failed = 0;
#define CHECK(x) \
    do { if (!(x)) { printf("FAILED line %d: %s\n", __LINE__, #x); ++g_failed; } } while (0)

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) return puts("player_test <clip.mp4>"), 2;
    try {
        av_log_set_level(AV_LOG_QUIET);
        winrt::init_apartment();
        com_ptr<ID3D11Device> dev;
        check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                                nullptr, 0, D3D11_SDK_VERSION, dev.put(), nullptr, nullptr), "device");
        dev.as<ID3D11Multithread>()->SetMultithreadProtected(TRUE);
        Player p(dev.get(), argv[1], [] {});
        for (auto& t : p.tracks()) t.muted = true;
        printf("%.2f s, %zu keyframes, %zu tracks:", p.duration(), p.keyframes().size(), p.tracks().size());
        for (auto& t : p.tracks()) printf(" [%s]", t.title.c_str());
        puts("");
        // Until the picture covering t shows; returns how long that took.
        const auto settle = [&](double t) {
            const double began = nowSec();
            bool fresh = false;  // until then shownFrame() tells where it is going
            while (nowSec() - began < 3) {
                fresh |= p.update();
                const auto [from, to] = p.shownFrame();
                if (fresh && from <= t + 0.002 && to > t - 0.002) return (nowSec() - began) * 1000;
                Sleep(1);
            }
            printf("FAILED: no picture for %.3f s, showing %.3f\n", t, p.shownFrame().first);
            ++g_failed;
            return 0.0;
        };
        printf("first picture %.0f ms\n", settle(0));
        double worst = 0;
        for (const double at : {0.9, 0.1, 0.55, 0.56, 0.3, 0.999}) {
            p.seek(at * p.duration());
            worst = std::max(worst, settle(std::min(at * p.duration(), p.duration() - 0.01)));
        }
        printf("slowest seek %.0f ms\n", worst);

        const double mid = p.duration() / 2;
        p.seek(mid);
        settle(mid);
        for (int i = 0; i < 6; ++i) {
            const auto [from, to] = p.shownFrame();
            p.seek(to + 0.002);
            settle(to + 0.002);
            CHECK(std::abs(p.shownFrame().first - to) < 0.002);
        }
        const double back = p.shownFrame().first;
        p.seek(back - 0.002);
        settle(back - 0.003);
        CHECK(p.shownFrame().first < back - 0.002);

        const double from = p.shownFrame().first, began = nowSec();
        int pictures = 0;
        double lag = 0;
        p.play(from + 3);
        while (p.playing() && nowSec() - began < 6) {
            if (p.update()) ++pictures;
            if (nowSec() - began > 0.5) lag = std::max(lag, std::abs(p.position() - p.shownFrame().first));
            Sleep(4);
        }
        const double took = nowSec() - began;
        printf("played 3 s in %.2f s, %d pictures, at most %.0f ms off the clock\n", took, pictures, lag * 1000);
        CHECK(!p.playing() && std::abs(took - 3) < 0.25 && lag < 0.06);
        for (auto& t : p.tracks()) CHECK(t.ready > (p.duration() - 0.2) * 48000);
        for (size_t i = 0; i < p.tracks().size(); ++i) printf("track %zu at the middle: %.1f dB\n", i, p.level(int(i), mid));
        CHECK(p.level(-1, mid) == Player::kQuiet);  // all muted
        p.updatePeaks();
        for (size_t i = 0; i < p.tracks().size(); ++i) {
            auto& t = p.tracks()[i];
            CHECK(std::abs(double(t.peaks.size()) - p.duration() * Player::kPeakRate) < 0.2 * Player::kPeakRate);
            printf("track %zu peaks at %d of 255\n", i, t.peaks.empty() ? 0 : int(*std::max_element(t.peaks.begin(), t.peaks.end())));
            const float loud = p.level(int(i), mid);
            t.volume = 0.5f;
            CHECK(loud <= Player::kQuiet + 7 || std::abs(p.level(int(i), mid) - loud + 6.02f) < 0.1f);
            t.volume = 1;
        }
        for (auto& t : p.tracks()) t.muted = false;
        printf("together: %.1f dB\n", p.level(-1, mid));
        CHECK(p.error().empty());
        if (!p.error().empty()) puts(p.error().c_str());
    } catch (const std::exception& e) {
        printf("FAILED: %s\n", e.what());
        ++g_failed;
    }
    puts(g_failed ? "player test FAILED" : "player test passed");
    return g_failed != 0;
}

// Unit tests for audio timing and the fullscreen gate. No devices needed.
#include "../src/audio_timeline.h"
#include "../src/fullscreen_gate.h"
#include "../src/mic_balance.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <tuple>
#include <utility>
#include <vector>

static int g_failed = 0;
#define CHECK(x) \
    do { if (!(x)) { printf("FAILED line %d: %s\n", __LINE__, #x); ++g_failed; } } while (0)

// Records where loud samples land, in seconds.
struct Listener {
    std::vector<double> clicks;
    int64_t n = 0;
    double peak = 0;
    void operator()(const float* s, int frames) {
        for (int i = 0; i < frames; ++i, ++n) {
            peak = std::max(peak, double(std::abs(s[2 * i])));
            if (std::abs(s[2 * i]) > 0.2f && (clicks.empty() || n / 48000.0 - clicks.back() > 0.1))
                clicks.push_back(n / 48000.0);
        }
    }
};

// A device whose clock is off by ppm. It clicks at every whole `every` seconds of real time.
struct Device {
    AudioFormat f;
    double ppm, start, every;
    int64_t sent = 0;
    double rate() const { return f.rate * (1 + ppm * 1e-6); }
    double time() const { return start + double(sent) / rate(); }
    void feed(AudioTimeline& t, double until, double jitter = 0) {
        const int n = f.rate / 100;
        std::vector<float> d(size_t(n) * f.channels);
        for (int64_t k = 0; time() < until; ++k) {
            std::fill(d.begin(), d.end(), 0.f);
            for (int i = 0; i < n; ++i) {
                const double at = start + double(sent + i) / rate();
                if (std::fmod(at, every) < 0.001)
                    for (int c = 0; c < f.channels; ++c) d[size_t(i) * f.channels + c] = 0.8f;
            }
            t.push(d.data(), n, f, time() + jitter * double(k * 7919 % 200 - 100) / 100);
            sent += n;
        }
    }
};

static double worst(const Listener& l, double every) {
    double w = 0;
    for (double c : l.clicks) w = std::max(w, std::abs(c - std::round(c / every) * every));
    return w;
}

static void hourOfDrift(AudioFormat f, double ppm) {
    Listener l;
    AudioTimeline t(std::ref(l));
    Device d{f, ppm, 0.013, 30};
    d.feed(t, 3599.5, 0.002);
    printf("%d Hz, %d ch, %+.0f ppm for an hour: worst %.2f ms (uncorrected %.0f ms)\n", f.rate, f.channels, ppm,
           1000 * worst(l, 30), std::abs(ppm) * 3.6);
    CHECK(l.clicks.size() == 119);
    CHECK(worst(l, 30) < 0.005);
    CHECK(std::abs(double(t.position()) / 48000 - 3599.5) < 0.03);
}

// Headset pulled out, silence, then a different device with another format and clock.
static void swap() {
    Listener l;
    AudioTimeline t(std::ref(l));
    Device a{{48000, 2, 3}, 80, 0, 1}, b{{44100, 1, 0}, -200, 13.37, 1}, c{{96000, 8, 0x63F}, 0, 20.001, 1};
    a.feed(t, 10.5);
    t.restart();
    t.padTo(13.0);
    b.feed(t, 20.3);  // overlaps c a little
    t.restart();
    c.feed(t, 30.5);
    CHECK(std::abs(double(t.position()) / 48000 - 30.5) < 0.02);
    CHECK(worst(l, 1) < 0.002);
    // 1-10, then 14-20, then 21-30. Zero is a click too.
    CHECK(l.clicks.size() == 11 + 7 + 10);
    CHECK(l.peak > 0.7);
    CHECK(t.silence() > 2.8 && t.silence() < 2.9);
}

// Loopback sends nothing while nothing plays, then resumes at the right place.
static void gapsAndOverlap() {
    Listener l;
    AudioTimeline t(std::ref(l));
    Device a{{}, 0, 0.5, 1};
    a.feed(t, 2.5);
    t.padTo(2.0);  // already past: nothing happens
    CHECK(std::abs(double(t.position()) / 48000 - 2.5) < 0.02);
    Device b{{}, 0, 4.25, 1};
    b.feed(t, 6.5);
    t.padTo(8);
    Device late{{}, 0, 7.5, 1};  // half a second of it is before what is already written
    late.feed(t, 9.5);
    CHECK(l.clicks.size() == 2 + 2 + 2);
    CHECK(worst(l, 1) < 0.002);
    const int64_t before = t.position();
    t.push(nullptr, 480, {}, double(before) / 48000);
    CHECK(t.position() >= before + 440);
}

static void gate() {
    FullscreenGate g;
    int opens = 0;
    bool was = false;
    // Covered for 0.2 s every 2 s, for two minutes.
    for (double t = 0; t < 120; t += 1 / 60.0) {
        const bool fills = std::fmod(t, 2.0) >= 0.2;
        const bool on = g.update(fills, t);
        CHECK(fills || !on);  // leaves at once, always
        opens += on && !was;
        was = on;
    }
    CHECK(opens == 3);
    printf("flapping for 2 minutes: %d switches to DDA instead of 60\n", opens);
    double back = 0;
    for (double t = 120; t < 130 && back == 0; t += 1 / 60.0)
        if (g.update(true, t)) back = t - 120;
    CHECK(back > 0 && back < 3.1);
    // One ordinary alt-tab comes back fast.
    for (double t = 160; t < 162; t += 1 / 60.0) g.update(false, t);
    CHECK(!g.update(true, 162) && g.update(true, 162.26));
}

// Loudest left and right output over `seconds` of tone, skipping the first 50 ms.
static std::pair<float, float> balanced(MicBalance& m, float left, float right, double seconds) {
    float pl = 0, pr = 0;
    for (int i = 0; i < int(seconds * 48000); ++i) {
        const float s = float(std::sin(i * 0.05));
        float l = left * s, r = right * s;
        m.process(l, r);
        if (i > 2400) pl = std::max(pl, std::abs(l)), pr = std::max(pr, std::abs(r));
    }
    return {pl, pr};
}

static void oneSidedMic() {
    const auto near = [](float a, float b) { return std::abs(a - b) < 0.01f * b; };
    MicBalance m;
    auto [l, r] = balanced(m, 0.1f, 0.00003f, 1);  // left only, like many interfaces
    CHECK(near(l, 0.1f) && near(r, 0.1f));
    std::tie(l, r) = balanced(m, 0.0002f, 0.00003f, 2);  // a pause keeps the choice
    CHECK(near(l, 0.0002f) && near(r, 0.0002f));
    m.reset();
    std::tie(l, r) = balanced(m, 0, 0.1f, 1);  // right only
    CHECK(near(l, 0.1f) && near(r, 0.1f));
    std::tie(l, r) = balanced(m, 0.1f, 0.05f, 2);  // the other side comes alive
    std::tie(l, r) = balanced(m, 0.1f, 0.05f, 1);
    CHECK(near(l, 0.1f) && near(r, 0.05f));
    m.reset();
    std::tie(l, r) = balanced(m, 0.1f, 0.02f, 1);  // real stereo, off centre
    CHECK(near(l, 0.1f) && near(r, 0.02f));
}

int main() {
    oneSidedMic();
    hourOfDrift({48000, 2, 3}, 300);
    hourOfDrift({44100, 1, 0}, -150);
    swap();
    gapsAndOverlap();
    gate();
    puts(g_failed ? "FAILED" : "all audio tests passed");
    return g_failed != 0;
}

// Two AAC tracks mixed into one: both are heard, and at the right time.
// Also the loudness of the mix, the volume of a track, and its place on the clock around a pause.
#include "../src/audio_mix.h"
#include "../src/audio_track.h"
#include "../src/pause_clock.h"
#include "../src/track_volume.h"
#include <cmath>
#include <cstdio>

static int g_failed = 0;
#define CHECK(x) \
    do { if (!(x)) { printf("FAILED line %d: %s\n", __LINE__, #x); ++g_failed; } } while (0)

static constexpr int kRate = 48000;
static constexpr int64_t kFrom = 1024 * 5000;  // well into a recording

static FfPtr<AVCodecContext> encoder(int64_t bitrate) {
    const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_AAC);
    FfPtr<AVCodecContext> c(avcodec_alloc_context3(codec));
    c->sample_rate = kRate;
    c->sample_fmt = AV_SAMPLE_FMT_FLTP;
    c->time_base = {1, kRate};
    c->bit_rate = bitrate;
    c->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    av_channel_layout_default(&c->ch_layout, 2);
    ffcheck(avcodec_open2(c.get(), codec, nullptr), "open");
    return c;
}

// A beep at `at` seconds after kFrom, `frames` AAC frames in all.
static MixInput beep(AVCodecContext* c, double hz, double at, float level, int frames, double seconds = 0.1) {
    MixInput in{c, {}};
    FfPtr<AVPacket> p(av_packet_alloc());
    for (int k = 0; k <= frames; ++k) {
        FfPtr<AVFrame> f(av_frame_alloc());
        f->format = c->sample_fmt;
        f->nb_samples = c->frame_size;
        f->sample_rate = kRate;
        av_channel_layout_copy(&f->ch_layout, &c->ch_layout);
        ffcheck(av_frame_get_buffer(f.get(), 0), "frame");
        f->pts = kFrom + int64_t(k) * c->frame_size;
        for (int i = 0; i < c->frame_size; ++i) {
            const double t = double(int64_t(k) * c->frame_size + i) / kRate;
            const float s = t >= at && t < at + seconds ? level * float(std::sin(6.283185307 * hz * t)) : 0.f;
            for (int ch = 0; ch < 2; ++ch) reinterpret_cast<float*>(f->data[ch])[i] = s;
        }
        ffcheck(avcodec_send_frame(c, k < frames ? f.get() : nullptr), "send");
        while (avcodec_receive_packet(c, p.get()) == 0) {
            p->dts = p->pts;
            if (p->pts >= kFrom) in.packets.emplace_back(av_packet_clone(p.get()));
            av_packet_unref(p.get());
        }
    }
    return in;
}

static std::vector<float> decode(const AVCodecContext* c, const std::vector<FfPtr<AVPacket>>& packets) {
    FfPtr<AVCodecContext> d(avcodec_alloc_context3(avcodec_find_decoder(AV_CODEC_ID_AAC)));
    FfPtr<AVCodecParameters> par(avcodec_parameters_alloc());
    avcodec_parameters_from_context(par.get(), c);
    avcodec_parameters_to_context(d.get(), par.get());
    d->pkt_timebase = c->time_base;
    ffcheck(avcodec_open2(d.get(), nullptr, nullptr), "decoder");
    std::vector<float> out;
    FfPtr<AVFrame> f(av_frame_alloc());
    for (size_t k = 0; k <= packets.size(); ++k) {
        ffcheck(avcodec_send_packet(d.get(), k < packets.size() ? packets[k].get() : nullptr), "send");
        while (avcodec_receive_frame(d.get(), f.get()) == 0) {
            const size_t at = size_t(f->pts - kFrom);
            out.resize(at + f->nb_samples);
            std::copy_n(reinterpret_cast<float*>(f->data[1]), f->nb_samples, out.begin() + at);
        }
    }
    return out;
}

static double level(const std::vector<float>& s, double hz, double from, double to) {
    double a = 0, b = 0;
    const size_t i0 = size_t(from * kRate), i1 = std::min(s.size(), size_t(to * kRate));
    for (size_t i = i0; i < i1; ++i) {
        a += s[i] * std::sin(6.283185307 * hz * double(i) / kRate);
        b += s[i] * std::cos(6.283185307 * hz * double(i) / kRate);
    }
    return 2 * std::hypot(a, b) / double(i1 - i0);
}

static double onset(const std::vector<float>& s, double from, float over) {
    for (size_t i = size_t(from * kRate); i < s.size(); ++i)
        if (std::abs(s[i]) > over) return double(i) / kRate;
    return -1;
}

static void volume() {
    TrackVolume v;
    const auto play = [&](float s, int n) {
        float l = 0, r = 0, step = 0;
        for (int i = 0; i < n; ++i) {
            const float before = l;
            l = s;
            r = -s;
            v.process(l, r);
            if (i) step = std::max(step, std::abs(l - before));
        }
        v.publish();
        return std::pair(l, step);
    };
    CHECK(play(0.5f, 10).first == 0.5f && v.takePeak() == 0.5f && v.takePeak() == 0);
    play(0.7f, 10);
    play(0.1f, 10);
    CHECK(v.takePeak() == 0.7f);  // the loudest of all the blocks since the last look
    v.set(0.5f);
    const auto [quiet, step] = play(0.8f, 480);
    CHECK(std::abs(quiet - 0.4f) < 1e-3f && step < 0.01f);  // no jump, so no click
    v.set(0);
    play(1, 480);
    v.takePeak();
    CHECK(play(1, 480).first == 0 && v.takePeak() == 0);
    v.set(2);
    play(0.2f, 960);
    CHECK(std::abs(play(0.2f, 1).first - 0.4f) < 1e-3f);
    const float loud = play(0.9f, 1).first;
    CHECK(loud > 0.9f && loud <= 1);  // bent, not clipped
    TrackVolume muted;
    muted.set(0);
    float l = 1, r = 1;
    muted.process(l, r);
    CHECK(l == 0 && r == 0);  // from the very first sample
}

static void pauses() {
    const auto isAt = [](std::optional<double> a, double b) { return a && std::abs(*a - b) < 1e-9; };
    PauseClock c;
    c.start(100);
    CHECK(isAt(c.at(103), 3) && isAt(c.at(99), -1) && isAt(c.elapsed(103), 3));
    c.resume(104);  // not paused, so nothing happens
    CHECK(isAt(c.at(105), 5));
    c.pause(110);
    c.pause(111);
    CHECK(isAt(c.at(109.9), 9.9) && !c.at(110) && !c.at(5000) && isAt(c.elapsed(5000), 10));
    c.resume(170);
    CHECK(isAt(c.at(109.9), 9.9));  // sound that arrives late
    CHECK(!c.at(169.9) && isAt(c.at(170), 10) && isAt(c.at(171), 11) && isAt(c.elapsed(150), 10));
    c.pause(180);
    c.resume(200);
    CHECK(isAt(c.at(179), 19) && !c.at(190) && isAt(c.at(205), 25) && isAt(c.elapsed(205), 25));
}

// A PC without sound devices, so the track records silence and this needs no hardware.
struct NoDevices : AudioDevices {
    unsigned changes() const override { return 0; }
    AudioDevice defaultDevice(EDataFlow) const override { return {}; }
    std::vector<AudioDevice> microphones() const override { return {}; }
};

static void pausedTrack() {
    const NoDevices none;
    AudioTrack t({AudioSource::System}, none, 192000, [](const std::string&) {});
    t.keep(30);
    const double t0 = nowSec();
    t.start(t0);
    Sleep(600);
    const double from = nowSec();
    t.pause(from);
    Sleep(1000);
    CHECK(double(t.reached()) / kRate <= from - t0 + 0.03);  // stands still
    const double to = nowSec();
    t.resume(to);
    Sleep(600);
    const double again = nowSec(), length = from - t0 + again - to;
    t.pause(again);
    t.stop(length + 0.02);  // the video is up to a frame ahead; this must not wait forever
    CHECK(nowSec() - again < 1);
    PacketView p;
    int64_t want = INT64_MIN;
    CHECK(t.ring().beginRead());
    while (t.ring().next(p)) {
        CHECK(want == INT64_MIN || p.pts == want);  // no gap where the pause was
        want = p.pts + p.duration;
    }
    t.ring().endRead();
    printf("paused track ends at %.3f s, expected %.3f\n", double(want) / kRate, length);
    CHECK(double(want) / kRate >= length && double(want) / kRate < length + 0.1);
}

static void discordProcess() {
    // Windows' order is arbitrary, and Discord's updater is not Discord.
    CHECK(rootDiscord({{30, 20, L"Discord.exe"}, {20, 10, L"discord.exe"}, {10, 1, L"Update.exe"}, {40, 20, L"Discord.exe"}}) == 20);
    CHECK(rootDiscord({{7, 1, L"DiscordCanary.exe"}}) == 7 && rootDiscord({{8, 1, L"DiscordPTB.exe"}}) == 8);
    CHECK(rootDiscord({{5, 1, L"chrome.exe"}, {6, 5, L"NotDiscord.exe"}}) == 0 && rootDiscord({}) == 0);
}

// A process without a window or sound, standing in for Discord.
static std::atomic<DWORD> g_standIn{0};
struct StandIn {
    PROCESS_INFORMATION p{};
    StandIn() {
        STARTUPINFOW s{sizeof s};
        wchar_t cmd[] = L"ping.exe -n 60 127.0.0.1";
        if (CreateProcessW(nullptr, cmd, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &s, &p)) g_standIn = p.dwProcessId;
    }
    ~StandIn() {
        g_standIn = 0;
        TerminateProcess(p.hProcess, 0);
        CloseHandle(p.hThread);
        CloseHandle(p.hProcess);
    }
};

// Discord starts late, ends and comes back; the track has no gap. Needs per-app capture, so Windows 11 or a recent 10.
static void discordRestarts() {
    const NoDevices none;
    std::atomic<int> notices{0};
    AudioTrack t({AudioSource::Discord, 0, L"", [] { return g_standIn.load(); }}, none, 128000,
                 [](const std::string& s) { printf("  %s\n", s.c_str()); }, [&](const std::string&) { ++notices; });
    const auto opened = [&](int n) {
        for (const double until = nowSec() + 5; t.opens() < n && nowSec() < until;) Sleep(20);
        return t.opens() == n;
    };
    t.keep(30);
    const double t0 = nowSec();
    t.start(t0);
    Sleep(200);
    CHECK(t.opens() == 0);
    {
        StandIn first;
        CHECK(opened(1));
        Sleep(200);
    }
    Sleep(1300);
    CHECK(t.opens() == 1);  // gone, and nothing to go to
    {
        StandIn second;
        CHECK(opened(2));
    }
    const double length = nowSec() - t0;
    t.stop(length);
    CHECK(notices == 0);
    PacketView p;
    int64_t want = INT64_MIN;
    CHECK(t.ring().beginRead());
    while (t.ring().next(p)) {
        CHECK(want == INT64_MIN || p.pts == want);
        want = p.pts + p.duration;
    }
    t.ring().endRead();
    CHECK(double(want) / kRate >= length && double(want) / kRate < length + 0.1);
}

// A 1 kHz tone in both channels measures as many LUFS as its peak is dBFS, so -16 LUFS is a peak of 0.158.
static void loudnessOfMix() {
    const auto play = [](float peak, int frames, double seconds, bool normalize) {
        auto c = encoder(192000);
        std::vector<MixInput> in;
        in.push_back(beep(c.get(), 1000, 0, peak, frames, seconds));
        const auto m = mixAudio(in, 0, nullptr, normalize);
        return decode(m.codec.get(), m.packets);
    };
    const auto peakOf = [&](float peak, int frames, double seconds, bool normalize = true) {
        const double got = level(play(peak, frames, seconds, normalize), 1000, 0.05, std::min(seconds, frames * 1024. / kRate) - 0.05);
        printf("tone of %.3f for %.1f s, normalize %d: %.4f\n", peak, seconds, normalize, got);
        return got;
    };
    const double target = std::pow(10, -16 / 20.), most = std::pow(10, 12 / 20.);
    const auto close = [](double a, double b) { return std::abs(a / b - 1) < 0.03; };
    CHECK(close(peakOf(0.08f, 150, 9), target));        // quiet: up
    CHECK(close(peakOf(0.7f, 150, 9), target));         // loud: down
    CHECK(close(peakOf(0.01f, 150, 9), 0.01 * most));   // very quiet: up by 12 dB and no more
    CHECK(close(peakOf(0.08f, 400, 3), target));        // the silence after it doesn't count
    CHECK(close(peakOf(0.08f, 14, 9), 0.08));           // under 400 ms: as it is
    CHECK(close(peakOf(0.08f, 150, 9, false), 0.08));   // not asked for
    float silent = 0;
    const auto s = play(0, 150, 9, true);
    for (const float x : s) silent = std::max(silent, std::abs(x));
    CHECK(!s.empty() && silent == 0);
}

int main() {
    winrt::init_apartment();
    volume();
    pauses();
    loudnessOfMix();
    pausedTrack();
    discordProcess();
    discordRestarts();
    auto game = encoder(192000), mic = encoder(128000);
    std::vector<MixInput> in;
    in.push_back(beep(game.get(), 500, 0.5, 0.4f, 100));
    in.push_back(beep(mic.get(), 1000, 1.2, 0.3f, 100));
    const auto mix = mixAudio(in);
    CHECK(mix.codec && mix.codec->bit_rate == 192000);
    CHECK(mix.packets.size() == in[0].packets.size());
    CHECK(mix.packets.front()->pts == in[0].packets.front()->pts);
    CHECK(mix.packets.back()->pts == in[0].packets.back()->pts);
    const auto s = decode(mix.codec.get(), mix.packets);
    printf("game %.3f, mic %.3f, beeps at %.4f and %.4f s\n", level(s, 500, 0.51, 0.59), level(s, 1000, 1.21, 1.29),
           onset(s, 0.1, 0.1f), onset(s, 0.8, 0.1f));
    CHECK(std::abs(level(s, 500, 0.51, 0.59) - 0.4) < 0.03);
    CHECK(std::abs(level(s, 1000, 1.21, 1.29) - 0.3) < 0.03);
    CHECK(std::abs(onset(s, 0.1, 0.1f) - 0.5) < 0.003);
    CHECK(std::abs(onset(s, 0.8, 0.1f) - 1.2) < 0.003);

    // Two loud tracks at once stay below full scale.
    auto a = encoder(192000), b = encoder(192000);
    std::vector<MixInput> loud;
    loud.push_back(beep(a.get(), 500, 0.5, 0.9f, 60));
    loud.push_back(beep(b.get(), 500, 0.5, 0.9f, 60));
    const auto m = mixAudio(loud);
    float peak = 0;
    for (float x : decode(m.codec.get(), m.packets)) peak = std::max(peak, std::abs(x));
    printf("two loud tracks peak at %.2f\n", peak);
    CHECK(peak > 0.9f && peak < 1.15f);  // AAC itself overshoots a little

    // A track that holds nothing doesn't matter.
    auto c = encoder(192000);
    std::vector<MixInput> half;
    half.push_back(beep(c.get(), 500, 0.5, 0.4f, 60));
    half.push_back({mic.get(), {}});
    CHECK(mixAudio(half).packets.size() == half[0].packets.size());
    puts(g_failed ? "FAILED" : "all mix tests passed");
    return g_failed != 0;
}

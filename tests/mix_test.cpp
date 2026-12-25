// Two AAC tracks mixed into one: both are heard, and at the right time.
#include "../src/audio_mix.h"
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

// A 0.1 s beep at `at` seconds after kFrom, `frames` AAC frames in all.
static MixInput beep(AVCodecContext* c, double hz, double at, float level, int frames) {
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
            const float s = t >= at && t < at + 0.1 ? level * float(std::sin(6.283185307 * hz * t)) : 0.f;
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

int main() {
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

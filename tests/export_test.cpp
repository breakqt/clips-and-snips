// Lossless trims of a clip made here: the video is copied bit for bit from a
// keyframe, and the sound follows the mutes and stays in time.
// With two paths: trims a real clip from 3.4 to 9 s into the second one.
#include "../src/audio_mix.h"
#include "../src/exporter.h"
#include "../src/media_file.h"
#include "../src/muxer.h"
#include "../src/text.h"
#include <cmath>
#include <algorithm>
#include <cstdio>
#include <functional>

namespace fs = std::filesystem;

static int g_failed = 0;
#define CHECK(x) \
    do { if (!(x)) { printf("FAILED line %d: %s\n", __LINE__, #x); ++g_failed; } } while (0)

static constexpr int kSeconds = 6, kFps = 30, kRate = 48000;

static std::vector<FfPtr<AVPacket>> encode(AVCodecContext* c, int frames, const std::function<void(AVFrame*, int)>& paint) {
    std::vector<FfPtr<AVPacket>> out;
    FfPtr<AVPacket> p(av_packet_alloc());
    for (int k = 0; k <= frames; ++k) {
        FfPtr<AVFrame> f(av_frame_alloc());
        if (k < frames) {
            if (c->codec_type == AVMEDIA_TYPE_VIDEO) {
                f->format = c->pix_fmt;
                f->width = c->width;
                f->height = c->height;
                f->pts = k;
            } else {
                f->format = c->sample_fmt;
                f->nb_samples = c->frame_size;
                f->sample_rate = kRate;
                av_channel_layout_copy(&f->ch_layout, &c->ch_layout);
                f->pts = int64_t(k) * c->frame_size;
            }
            ffcheck(av_frame_get_buffer(f.get(), 0), "frame");
            paint(f.get(), k);
        }
        ffcheck(avcodec_send_frame(c, k < frames ? f.get() : nullptr), "send");
        while (avcodec_receive_packet(c, p.get()) == 0) {
            if (c->codec_type == AVMEDIA_TYPE_AUDIO) p->dts = p->pts;
            if (!p->duration) p->duration = 1;
            if (p->pts >= 0) out.emplace_back(av_packet_clone(p.get()));
            av_packet_unref(p.get());
        }
    }
    return out;
}

// A tone from second `from` on, for one second.
static std::pair<FfPtr<AVCodecContext>, std::vector<FfPtr<AVPacket>>> tone(double hz, double from) {
    const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_AAC);
    FfPtr<AVCodecContext> c(avcodec_alloc_context3(codec));
    c->sample_rate = kRate;
    c->sample_fmt = AV_SAMPLE_FMT_FLTP;
    c->time_base = {1, kRate};
    c->bit_rate = 160'000;
    c->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    av_channel_layout_default(&c->ch_layout, 2);
    ffcheck(avcodec_open2(c.get(), codec, nullptr), "open AAC");
    auto packets = encode(c.get(), kSeconds * kRate / c->frame_size, [&](AVFrame* f, int) {
        for (int i = 0; i < f->nb_samples; ++i) {
            const double t = double(f->pts + i) / kRate;
            const float s = t >= from && t < from + 1 ? 0.3f * float(std::sin(6.283185307 * hz * t)) : 0.f;
            for (int ch = 0; ch < 2; ++ch) reinterpret_cast<float*>(f->data[ch])[i] = s;
        }
    });
    return {std::move(c), std::move(packets)};
}

static void makeClip(const fs::path& file) {
    const AVCodec* codec = avcodec_find_encoder_by_name("libx264");
    FfPtr<AVCodecContext> v(avcodec_alloc_context3(codec));
    v->width = 320;
    v->height = 180;
    v->pix_fmt = AV_PIX_FMT_YUV420P;
    v->time_base = {1, kFps};
    v->framerate = {kFps, 1};
    v->gop_size = kFps;
    v->max_b_frames = 0;
    v->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    ffcheck(avcodec_open2(v.get(), codec, nullptr), "open x264");
    const auto video = encode(v.get(), kSeconds * kFps, [](AVFrame* f, int k) {
        for (int y = 0; y < f->height; ++y)
            for (int x = 0; x < f->width; ++x) f->data[0][y * f->linesize[0] + x] = uint8_t(x + y + k * 3);
        for (int p = 1; p < 3; ++p) memset(f->data[p], 128, size_t(f->linesize[p]) * f->height / 2);
    });
    const auto game = tone(500, 3), mic = tone(2000, 4);
    std::vector<MixInput> in;
    for (const auto* t : {&game, &mic}) {
        in.push_back({t->first.get(), {}});
        for (const auto& p : t->second) in.back().packets.emplace_back(av_packet_clone(p.get()));
    }
    const MixedAudio mix = mixAudio(in);
    Muxer mux(utf8(file.native()), v.get(), {{mix.codec.get(), kMixTitle}, {game.first.get(), "System audio"}, {mic.first.get(), "Microphone"}});
    // The muxer sorts by time itself.
    for (const auto& p : video) mux.write(p.get(), 0);
    for (const auto& p : mix.packets) mux.write(p.get(), 1);
    for (const auto& p : game.second) mux.write(p.get(), 2);
    for (const auto& p : mic.second) mux.write(p.get(), 3);
    mux.finish();
}

struct Read {
    std::vector<std::vector<uint8_t>> video;
    std::vector<double> videoTimes;
    std::vector<std::vector<float>> audio;  // left channel, by timestamp
    std::vector<std::string> titles;
};

static Read readAll(const fs::path& file) {
    MediaFile m(file);
    Read out;
    std::vector<int> streams{m.video()->index};
    if (m.mix() >= 0) {
        streams.push_back(m.mix());
        out.titles.push_back("mix");
    }
    for (const auto& a : m.audio()) {
        streams.push_back(a.stream);
        out.titles.push_back(a.title);
    }
    std::vector<FfPtr<AVCodecContext>> decs;
    for (size_t i = 1; i < streams.size(); ++i) {
        const auto* s = m.stream(streams[i]);
        FfPtr<AVCodecContext> d(avcodec_alloc_context3(avcodec_find_decoder(s->codecpar->codec_id)));
        avcodec_parameters_to_context(d.get(), s->codecpar);
        d->pkt_timebase = s->time_base;
        ffcheck(avcodec_open2(d.get(), nullptr, nullptr), "decoder");
        decs.push_back(std::move(d));
        out.audio.emplace_back(size_t((kSeconds + 1) * kRate));
    }
    m.select(streams);
    FfPtr<AVPacket> p(av_packet_alloc());
    FfPtr<AVFrame> f(av_frame_alloc());
    while (m.read(p.get())) {
        if (p->stream_index == streams[0]) {
            out.video.emplace_back(p->data, p->data + p->size);
            out.videoTimes.push_back(double(p->pts) * av_q2d(m.video()->time_base));
        } else {
            const size_t i = size_t(std::find(streams.begin(), streams.end(), p->stream_index) - streams.begin()) - 1;
            ffcheck(avcodec_send_packet(decs[i].get(), p.get()), "decode");
            while (avcodec_receive_frame(decs[i].get(), f.get()) == 0)
                for (int k = 0; k < f->nb_samples; ++k)
                    if (f->pts + k >= 0 && size_t(f->pts + k) < out.audio[i].size())
                        out.audio[i][size_t(f->pts + k)] = reinterpret_cast<float*>(f->data[0])[k];
        }
        av_packet_unref(p.get());
    }
    return out;
}

// How strong one tone is between two times.
static double level(const std::vector<float>& a, double hz, double from, double to) {
    double s = 0, c = 0;
    const size_t b = size_t(from * kRate), e = size_t(to * kRate);
    for (size_t i = b; i < e; ++i) {
        const double w = 6.283185307 * hz * double(i) / kRate;
        s += a[i] * std::sin(w);
        c += a[i] * std::cos(w);
    }
    return 2 * std::hypot(s, c) / double(e - b);
}

int wmain(int argc, wchar_t** argv) {
    av_log_set_level(AV_LOG_ERROR);
    if (argc == 3) {
        std::atomic<float> progress{0};
        const auto r = exportTrim({argv[1], argv[2], 3.4, 9, {}, false}, progress);
        const Read all = readAll(argv[1]), t = readAll(argv[2]);
        const size_t at = size_t(std::find(all.video.begin(), all.video.end(), t.video.at(0)) - all.video.begin());
        const bool same = at + t.video.size() <= all.video.size() && std::equal(t.video.begin(), t.video.end(), all.video.begin() + at);
        printf("from %.3f s, %.3f s long, %zu frames, %zu audio track(s), video %s\n", r.start, r.seconds, t.video.size(),
               t.audio.size(), same ? "identical" : "DIFFERENT");
        return !same;
    }
    const fs::path dir = fs::temp_directory_path() / L"clipper export t\u00e9st";
    fs::remove_all(dir);
    fs::create_directories(dir);
    try {
        const fs::path clip = dir / L"clip.mp4", to = dir / L"trim.mp4";
        makeClip(clip);
        const Read all = readAll(clip);
        CHECK(all.video.size() == size_t(kSeconds * kFps) && all.audio.size() == 3);
        CHECK(snapToKeyframe({0, 1, 2}, 1.9) == 1 && snapToKeyframe({0, 1, 2}, 2) == 2 && snapToKeyframe({}, 2) == 0);

        std::atomic<float> progress{0};
        // Start mark at 2.7 s: the copy begins at 2 s. Tones at 3-4 s and 4-5 s land at 1-2 s and 2-3 s.
        const auto trim = [&](std::vector<bool> muted, bool separate) {
            const auto r = exportTrim({clip, to, 2.7, 5.5, std::move(muted), separate}, progress);
            CHECK(std::abs(r.start - 2) < 0.001 && std::abs(r.seconds - 3.5) < 0.04 && progress == 1);
            Read t = readAll(to);
            CHECK(t.video.size() == 105);
            CHECK(std::equal(t.video.begin(), t.video.end(), all.video.begin() + 2 * kFps));
            CHECK(t.videoTimes[0] == 0 && std::abs(t.videoTimes.back() - 104.0 / kFps) < 0.001);
            return t;
        };
        const auto heard = [](const std::vector<float>& a, bool game, bool mic) {
            CHECK(std::abs(level(a, 500, 1.05, 1.95) - (game ? 0.3 : 0)) < 0.03);
            CHECK(std::abs(level(a, 2000, 2.05, 2.95) - (mic ? 0.3 : 0)) < 0.03);
            CHECK(level(a, 500, 0.05, 0.95) < 0.01 && level(a, 2000, 1.05, 1.95) < 0.01);  // in time
        };
        Read t = trim({false, false}, false);
        CHECK(t.audio.size() == 1);
        heard(t.audio[0], true, true);
        t = trim({false, false}, true);
        CHECK((t.titles == std::vector<std::string>{"mix", "System audio", "Microphone"}));
        heard(t.audio.at(0), true, true);
        heard(t.audio.at(1), true, false);
        heard(t.audio.at(2), false, true);
        t = trim({false, true}, true);
        CHECK(t.audio.size() == 1 && t.titles[0] == "System audio");
        heard(t.audio[0], true, false);
        t = trim({true, false}, false);
        CHECK(t.audio.size() == 1);
        heard(t.audio[0], false, true);
        CHECK(trim({true, true}, false).audio.empty());

        // A clip from before the mix existed: only separate tracks, so it is made here.
        const fs::path old = dir / L"old.mp4";
        {
            MediaFile m(clip);
            const auto ctx = [](const AVStream* s) {
                FfPtr<AVCodecContext> c(avcodec_alloc_context3(nullptr));
                avcodec_parameters_to_context(c.get(), s->codecpar);
                c->time_base = s->time_base;
                return c;
            };
            const auto v = ctx(m.video()), g = ctx(m.stream(m.audio()[0].stream)), k = ctx(m.stream(m.audio()[1].stream));
            Muxer mux(utf8(old.native()), v.get(), {{g.get(), "System audio"}, {k.get(), "Microphone"}});
            m.select({m.video()->index, m.audio()[0].stream, m.audio()[1].stream});
            FfPtr<AVPacket> p(av_packet_alloc());
            while (m.read(p.get())) {
                mux.write(p.get(), p->stream_index == m.video()->index ? 0 : p->stream_index == m.audio()[0].stream ? 1 : 2);
                av_packet_unref(p.get());
            }
            mux.finish();
        }
        exportTrim({old, to, 2.7, 5.5, {false, false}, false}, progress);
        t = readAll(to);
        CHECK(t.audio.size() == 1);
        heard(t.audio[0], true, true);

        bool threw = false;
        try { exportTrim({clip, to, 5, 4, {}, false}, progress); } catch (const std::exception&) { threw = true; }
        CHECK(threw);
        CHECK(!fs::exists(dir / L"trim.mp4.part"));
    } catch (const std::exception& e) {
        printf("FAILED: %s\n", e.what());
        ++g_failed;
    }
    fs::remove_all(dir);
    printf(g_failed ? "%d failed\n" : "all passed\n", g_failed);
    return g_failed != 0;
}

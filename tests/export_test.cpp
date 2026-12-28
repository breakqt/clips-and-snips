// Lossless trims of a clip made here: the video is copied bit for bit from a
// keyframe, and the sound follows the mutes and stays in time.
// Sized exports: under the limit, from the exact mark, and the sound in time.
// With two paths: trims a real clip from 3.4 to 9 s into the second one.
// With two paths, start, end and megabytes: a sized export of a real clip.
#include "../src/audio_mix.h"
#include "../src/exporter.h"
#include "../src/media_file.h"
#include "../src/muxer.h"
#include "../src/sized_export.h"
#include "../src/text.h"
#include "../src/thumbnails.h"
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

static void makeClip(const fs::path& file, int width = 320, int height = 180, int fps = kFps) {
    const AVCodec* codec = avcodec_find_encoder_by_name("libx264");
    FfPtr<AVCodecContext> v(avcodec_alloc_context3(codec));
    v->width = width;
    v->height = height;
    v->pix_fmt = AV_PIX_FMT_YUV420P;
    v->time_base = {1, fps};
    v->framerate = {fps, 1};
    v->gop_size = fps;
    v->max_b_frames = 0;
    v->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    ffcheck(avcodec_open2(v.get(), codec, nullptr), "open x264");
    const auto video = encode(v.get(), kSeconds * fps, [](AVFrame* f, int k) {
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

// Brightness of one pixel in the first picture, and the size it decodes to, whatever the file says.
static int firstPixel(const fs::path& file, int x, int y, SIZE* size = nullptr) {
    MediaFile m(file);
    const AVStream* s = m.video();
    FfPtr<AVCodecContext> d(avcodec_alloc_context3(avcodec_find_decoder(s->codecpar->codec_id)));
    avcodec_parameters_to_context(d.get(), s->codecpar);
    ffcheck(avcodec_open2(d.get(), nullptr, nullptr), "decoder");
    m.select({s->index});
    FfPtr<AVPacket> p(av_packet_alloc());
    FfPtr<AVFrame> f(av_frame_alloc());
    const auto pixel = [&] {
        if (size) *size = {f->width, f->height};
        return int(f->data[0][y * f->linesize[0] + x]);
    };
    while (m.read(p.get())) {
        avcodec_send_packet(d.get(), p.get());
        av_packet_unref(p.get());
        if (avcodec_receive_frame(d.get(), f.get()) == 0) return pixel();
    }
    avcodec_send_packet(d.get(), nullptr);
    return avcodec_receive_frame(d.get(), f.get()) == 0 ? pixel() : -1;
}

static void plans() {
    const auto is = [](int w, int h, int fps, double s, int64_t limit, int lines, int rate, int64_t source = 0) {
        const auto p = planSized(w, h, fps, source, s, limit);
        const bool ok = p && p->height == lines && p->fps / p->every == rate;
        if (!ok) printf("%dx%d@%d, %.0f s: got %d lines at %d\n", w, h, fps, s, p ? p->height : 0, p ? p->fps / p->every : 0);
        return ok;
    };
    CHECK(is(1920, 1080, 60, 15, 20'000'000, 1080, 60));
    CHECK(is(1920, 1080, 60, 30, 20'000'000, 1080, 30));
    CHECK(is(1920, 1080, 60, 60, 20'000'000, 900, 30));
    CHECK(is(2560, 1440, 60, 8, 20'000'000, 1440, 60));   // short enough to keep it all
    CHECK(is(2560, 1440, 60, 15, 20'000'000, 1080, 60));
    CHECK(is(1920, 1080, 144, 15, 20'000'000, 1080, 48));  // whole steps only
    CHECK(is(1280, 720, 30, 5, 20'000'000, 720, 30));      // never scaled up
    CHECK(is(1920, 1080, 60, 60, 20'000'000, 900, 30, 30'000'000));   // busy
    CHECK(is(1920, 1080, 60, 60, 20'000'000, 1080, 60, 900'000));     // calm: fits as it is
    CHECK(!planSized(1920, 1080, 60, 0, 3600, 20'000'000));
    const auto av1 = planSized(1920, 1080, 60, 30'000'000, 60, 20'000'000, true);
    CHECK(av1 && av1->height == 1080 && av1->fps / av1->every == 30);  // H.264 gets 900 lines
}

// A picture for each second, in order, and closing it halfway doesn't wait for the rest.
static void youTubePlans() {
    const auto is = [](int w, int h, int fps, int toW, int toH, int64_t rate, int every = 1) {
        const auto p = planYouTube(w, h, fps);
        const bool ok = p.width == toW && p.height == toH && p.fps == fps && p.every == every && p.videoRate == rate;
        if (!ok) printf("%dx%d@%d: got %dx%d, 1 in %d, %lld bps\n", w, h, fps, p.width, p.height, p.every, p.videoRate);
        return ok;
    };
    CHECK(is(1920, 1080, 60, 2560, 1440, 24'000'000));
    CHECK(is(1920, 1080, 30, 2560, 1440, 24'000'000));
    CHECK(is(1080, 1920, 60, 1440, 2560, 24'000'000));
    CHECK(is(2560, 1440, 60, 2560, 1440, 24'000'000));  // already there: only encoded again
    CHECK(is(3840, 2160, 60, 3840, 2160, 54'000'000));
    CHECK(is(2560, 1080, 60, 3416, 1440, 32'025'000));  // 21:9: 3413 isn't a multiple of 8
    CHECK(is(3440, 1440, 60, 3440, 1440, 32'250'000));
    CHECK(is(1440, 1080, 60, 1920, 1440, 24'000'000));  // 4:3
    CHECK(is(1280, 1024, 60, 1800, 1440, 24'000'000));  // 5:4
    CHECK(is(1921, 1081, 60, 2560, 1440, 24'000'000));  // odd
    CHECK(is(1367, 769, 60, 2560, 1440, 24'000'000));
    // Over 60 fps: whole steps down.
    CHECK(is(1920, 1080, 75, 2560, 1440, 24'000'000, 2));
    CHECK(is(1920, 1080, 120, 2560, 1440, 24'000'000, 2));
    CHECK(is(1920, 1080, 144, 2560, 1440, 24'000'000, 3));
    CHECK(is(1920, 1080, 240, 2560, 1440, 24'000'000, 4));
    CHECK(is(1920, 1080, 61, 2560, 1440, 24'000'000));  // 60, but for how it was measured
}

// Nothing is read while paused, so the file can go; it is made after all once that is over.
static void pausedThumbnails(const fs::path& clip) {
    com_ptr<ID3D11Device> dev;
    check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, dev.put(), nullptr, nullptr), "device");
    Thumbnails thumbs(dev.get(), [] {});
    thumbs.want({{L"a", clip}});
    thumbs.pause(true);
    const bool early = thumbs.find(L"a") != nullptr;  // it may just have been quick enough
    const fs::path moved = clip.parent_path() / L"moved.mp4";
    CHECK(MoveFileW(clip.c_str(), moved.c_str()) && MoveFileW(moved.c_str(), clip.c_str()));
    Sleep(50);
    CHECK((thumbs.find(L"a") != nullptr) == early);
    thumbs.pause(false);
    for (const double t = nowSec(); !thumbs.find(L"a") && nowSec() - t < 10;) Sleep(5);
    CHECK(thumbs.find(L"a") && thumbs.find(L"a")->image);
}

// Beyond the limit the longest unused go, but never one that the current frame shows.
static void fewThumbnails() {
    com_ptr<ID3D11Device> dev;
    check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, dev.put(), nullptr, nullptr), "device");
    Thumbnails thumbs(dev.get(), [] {});
    constexpr int kMost = int(Thumbnails::kMost);
    const auto make = [&](int from, int to) {  // of files that don't exist, which count as well
        std::vector<std::pair<std::wstring, fs::path>> list;
        for (int i = from; i < to; ++i) list.emplace_back(std::to_wstring(i), L"Z:\\none\\none.mp4");
        thumbs.want(list);
        for (const double t = nowSec(); !thumbs.find(std::to_wstring(to - 1)) && nowSec() - t < 10;) Sleep(5);
    };
    make(0, kMost);
    thumbs.want({});
    CHECK(thumbs.find(L"0"));  // now newer than 1 to 299
    make(kMost, kMost + 10);
    thumbs.want({});
    int left = 0;
    for (int i = 0; i < kMost + 10; ++i) left += thumbs.find(std::to_wstring(i)) != nullptr;
    CHECK(left == kMost);
    CHECK(thumbs.find(L"0") && thumbs.find(std::to_wstring(kMost)));
    make(kMost + 10, kMost + 20);
    for (int i = 0; i < kMost + 20; ++i) thumbs.find(std::to_wstring(i));
    thumbs.want({});  // all on screen: all stay
    left = 0;
    for (int i = 0; i < kMost + 20; ++i) left += thumbs.find(std::to_wstring(i)) != nullptr;
    CHECK(left == kMost + 10);
}

static void filmstrip(const fs::path& clip) {
    com_ptr<ID3D11Device> dev;
    check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, dev.put(), nullptr, nullptr), "device");
    Filmstrip strip(dev.get(), clip, [] {});
    for (const double t = nowSec(); strip.pictures().size() < kSeconds && nowSec() - t < 10;) Sleep(5);
    const auto all = strip.pictures();
    CHECK(all.size() == kSeconds);
    for (size_t i = 0; i < all.size(); ++i) CHECK(std::abs(all[i].at - double(i)) < 0.001 && all[i].image);
    std::atomic<int> made{0};
    {
        Filmstrip cut(dev.get(), clip, [&] {
            ++made;
            Sleep(100);
        });
        while (!made) Sleep(1);
    }
    CHECK(made < kSeconds);
}

int wmain(int argc, wchar_t** argv) {
    av_log_set_level(AV_LOG_ERROR);
    if (argc == 3) {
        std::atomic<float> progress{0};
        const auto r = exportTrim({argv[1], argv[2], 3.4, 9, {}, false}, progress, false);
        const Read all = readAll(argv[1]), t = readAll(argv[2]);
        const size_t at = size_t(std::find(all.video.begin(), all.video.end(), t.video.at(0)) - all.video.begin());
        const bool same = at + t.video.size() <= all.video.size() && std::equal(t.video.begin(), t.video.end(), all.video.begin() + at);
        printf("from %.3f s, %.3f s long, %zu frames, %zu audio track(s), video %s\n", r.start, r.seconds, t.video.size(),
               t.audio.size(), same ? "identical" : "DIFFERENT");
        return !same;
    }
    if (argc == 6 || argc == 7) {  // a seventh word: AV1
        std::atomic<float> progress{0};
        const std::atomic<bool> cancel{false};
        const double t = nowSec();
        const auto r = exportSized({argv[1], argv[2], _wtof(argv[3]), _wtof(argv[4]), {}, false}, int64_t(_wtof(argv[5]) * 1e6), progress, cancel, argc == 7);
        printf("from %.3f s, %.3f s long, %lld bytes, took %.1f s\n", r.start, r.seconds, r.bytes, nowSec() - t);
        return 0;
    }
    plans();
    youTubePlans();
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
        const std::atomic<bool> go{false}, stop{true};
        // Start mark at 2.7 s: the copy begins at 2 s. Tones at 3-4 s and 4-5 s land at 1-2 s and 2-3 s.
        const auto trim = [&](std::vector<bool> muted, bool separate) {
            const auto r = exportTrim({clip, to, 2.7, 5.5, std::move(muted), separate}, progress, go);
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

        // Volumes: the ready mix no longer fits, so one is made. The separate tracks stay as recorded.
        const auto trimAt = [&](std::vector<bool> muted, bool separate, std::vector<float> volume) {
            exportTrim({clip, to, 2.7, 5.5, std::move(muted), separate, std::move(volume)}, progress, go);
            Read r = readAll(to);
            CHECK(r.video.size() == 105 && std::equal(r.video.begin(), r.video.end(), all.video.begin() + 2 * kFps));
            return r;
        };
        const auto levels = [](const std::vector<float>& a, double game, double mic) {
            CHECK(std::abs(level(a, 500, 1.05, 1.95) - game) < 0.03 && std::abs(level(a, 2000, 2.05, 2.95) - mic) < 0.03);
        };
        t = trimAt({false, false}, true, {0.5f, 2});
        CHECK((t.titles == std::vector<std::string>{"mix", "System audio", "Microphone"}));
        levels(t.audio.at(0), 0.15, 0.6);
        levels(t.audio.at(1), 0.3, 0);
        levels(t.audio.at(2), 0, 0.3);
        t = trimAt({false, true}, true, {0.5f, 2});
        CHECK(t.audio.size() == 1 && t.titles[0] == "System audio");
        levels(t.audio[0], 0.15, 0);
        // At 100% the sound is copied bit for bit.
        const auto sound = [&](const fs::path& file, int stream) {
            MediaFile m(file);
            m.select({stream});
            std::vector<std::vector<uint8_t>> out;
            FfPtr<AVPacket> p(av_packet_alloc());
            while (m.read(p.get())) {
                out.emplace_back(p->data, p->data + p->size);
                av_packet_unref(p.get());
            }
            return out;
        };
        const auto copied = [&](int from) {
            const auto a = sound(clip, from), b = sound(to, 1);
            return !b.empty() && std::search(a.begin(), a.end(), b.begin(), b.end()) != a.end();
        };
        trimAt({false, false}, false, {1, 1});
        CHECK(copied(1));
        trimAt({false, true}, false, {1, 0.5f});  // the muted track's volume doesn't matter
        CHECK(copied(2));
        trimAt({false, true}, false, {0.5f, 1});
        CHECK(!copied(2));

        filmstrip(clip);
        pausedThumbnails(clip);
        fewThumbnails();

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
        exportTrim({old, to, 2.7, 5.5, {false, false}, false}, progress, go);
        t = readAll(to);
        CHECK(t.audio.size() == 1);
        heard(t.audio[0], true, true);

        // From 2.7 s exactly: the tones land at 0.3-1.3 s and 1.3-2.3 s.
        for (const bool av1 : {false, true})
        for (const int64_t limit : {90'000, 150'000, 400'000}) {
            const auto r = exportSized({clip, to, 2.7, 5.5, {false, false}, true}, limit, progress, go, av1);
            CHECK(std::abs(r.start - 2.7) < 0.001 && std::abs(r.seconds - 2.8) < 0.001 && progress == 1);
            CHECK(r.bytes <= limit && r.bytes == int64_t(fs::file_size(to)));
            CHECK((MediaFile(to).video()->codecpar->codec_id == AV_CODEC_ID_AV1) == av1);
            t = readAll(to);
            double bits = 0;
            for (const auto& p : t.video) bits += double(p.size()) * 8;
            const double counted = double(MediaFile(to).videoRate(-1, 99)) * 100 * (av1 ? kAv1Rate : 1);  // from -1: B-frames start below 0
            if (std::abs(counted / bits - 1) >= 0.01) printf("av1 %d: %.0f bits counted, %.0f in the file\n", av1, counted, bits);
            CHECK(std::abs(counted / bits - 1) < 0.01);
            CHECK(t.video.size() == 84 && t.audio.size() == 1);
            const MediaFile file(to);
            const AVCodecParameters* made = file.video()->codecpar;
            CHECK(r.width == made->width && r.height == made->height && r.av1 == av1);
            CHECK(std::abs(r.fps - 30) < 0.001 && std::abs(double(r.videoRate) * r.seconds / bits - 1) < 0.01);
            CHECK(r.retries ? r.lastTarget < r.firstTarget : r.lastTarget == r.firstTarget);
            printf("av1 %d, limit %lld: %dx%d, %lld bps, %d retries, target %lld to %lld\n", av1, limit, r.width, r.height, r.videoRate,
                   r.retries, r.firstTarget, r.lastTarget);
            CHECK(std::abs(*std::min_element(t.videoTimes.begin(), t.videoTimes.end())) < 0.001);
            // Turned down from 0.3 to -16 LUFS, both tones alike.
            const double low = level(t.audio[0], 500, 0.35, 1.25), high = level(t.audio[0], 2000, 1.35, 2.25);
            CHECK(low > 0.12 && low < 0.2 && std::abs(high / low - 1) < 0.1);
            CHECK(level(t.audio[0], 500, 1.35, 2.25) < 0.01 && level(t.audio[0], 2000, 0.35, 1.25) < 0.01);
            CHECK(std::abs(firstPixel(to, 50, 50) - (50 + 50 + 81 * 3) % 256) < 12);  // frame 81 is the one at 2.7 s
        }
        {  // the last one is AV1; its first picture is a keyframe
            com_ptr<ID3D11Device> dev;
            check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, dev.put(), nullptr, nullptr), "device");
            Filmstrip strip(dev.get(), to, [] {});
            for (const double began = nowSec(); !strip.finished() && nowSec() - began < 10;) Sleep(5);
            CHECK(strip.finished() && !strip.pictures().empty());
        }
        exportSized({clip, to, 2.7, 5.5, {true, false}, false}, 400'000, progress, go);
        t = readAll(to);
        CHECK(t.audio.size() == 1 && t.titles[0] == "Microphone" && level(t.audio[0], 500, 0.35, 1.25) < 0.01);
        exportSized({clip, to, 2.7, 5.5, {false, false}, false, {0.5f, 2}}, 400'000, progress, go);
        t = readAll(to);
        CHECK(std::abs(level(t.audio.at(0), 2000, 1.35, 2.25) / level(t.audio.at(0), 500, 0.35, 1.25) - 4) < 0.4);  // the balance stays
        exportSized({clip, to, 2.7, 5.5, {true, true}, false}, 400'000, progress, go);
        CHECK(readAll(to).audio.empty());
        {  // for YouTube: scaled up, by the GPU where there is one
            std::string said;
            const auto r = exportYouTube({clip, to, 2.7, 5.5, {false, false}, false}, progress, go, [&](const std::string& s) { said += s + "\n"; });
            printf("%s", said.c_str());
            CHECK(said.find("encoder: ") != said.npos && said.find("WARNING") == said.npos);
            const MediaFile file(to);
            const MediaFile source(clip);
            const AVCodecParameters *made = file.video()->codecpar, *from = source.video()->codecpar;
            const auto p = planYouTube(from->width, from->height, kFps);
            printf("YouTube: %dx%d %s, %lld bps\n", r.width, r.height, avcodec_get_name(made->codec_id), r.videoRate);
            CHECK(made->width == p.width && made->height == p.height && r.width == p.width && r.height == p.height);
            CHECK(r.av1 == (made->codec_id == AV_CODEC_ID_AV1) && r.hevc == (made->codec_id == AV_CODEC_ID_HEVC));
            CHECK(std::abs(r.start - 2.7) < 0.001 && std::abs(r.seconds - 2.8) < 0.001 && r.bytes == int64_t(fs::file_size(to)));
            CHECK(file.frameRate() == kFps && progress == 1);
            t = readAll(to);
            CHECK(t.video.size() == 84 && t.audio.size() == 1);
            CHECK(std::abs(*std::min_element(t.videoTimes.begin(), t.videoTimes.end())) < 0.001);
            CHECK(std::abs(level(t.audio.at(0), 500, 0.35, 1.25) - 0.3) < 0.03 && std::abs(level(t.audio.at(0), 2000, 1.35, 2.25) - 0.3) < 0.03);
            CHECK(level(t.audio.at(0), 500, 1.35, 2.25) < 0.01 && level(t.audio.at(0), 2000, 0.35, 1.25) < 0.01);
            const int at = 50 * p.width / from->width;
            CHECK(std::abs(firstPixel(to, at, at) - (50 + 50 + 81 * 3) % 256) < 12);  // the same picture as above
        }
        // The file has the size and rate that were promised, also for shapes that don't come out even, and at 75 fps.
        for (const auto [w, h] : {std::pair{640, 270}, {270, 640}}) {
            const fs::path odd = dir / L"odd.mp4";
            makeClip(odd, w, h, 75);
            const auto r = exportYouTube({odd, to, 2, 4, {false, false}, false}, progress, go);
            const MediaFile file(to);
            const AVCodecParameters* made = file.video()->codecpar;
            const auto p = planYouTube(w, h, 75);
            SIZE shown{};
            firstPixel(to, 0, 0, &shown);
            printf("YouTube from %dx%d: planned %dx%d, got %dx%d, decoded %ldx%ld, %s at %.4g fps\n", w, h, p.width, p.height, made->width,
                   made->height, shown.cx, shown.cy, avcodec_get_name(made->codec_id), r.fps);
            CHECK(shown.cx == p.width && shown.cy == p.height);
            CHECK(made->width == p.width && made->height == p.height && r.width == p.width && r.height == p.height);
            CHECK(p.every == 2 && std::abs(r.fps - 37.5) < 0.001 && std::abs(r.seconds - 2) < 0.001);
            t = readAll(to);
            CHECK(t.video.size() == 75 && std::abs(t.videoTimes.back() - 74 / 37.5) < 0.002);
            CHECK(std::abs(level(t.audio.at(0), 500, 1.05, 1.95) - 0.3) < 0.03);
        }
        {
            fs::remove(to);
            bool stoppedToo = false;
            try { exportYouTube({clip, to, 0, 6, {}, false}, progress, stop); } catch (const std::exception&) { stoppedToo = true; }
            CHECK(stoppedToo && !fs::exists(to) && !fs::exists(dir / L"trim.mp4.part"));
        }
        fs::remove(to);
        for (const std::vector<float>& volume : {std::vector<float>{}, {0.5f, 1}}) {  // copied, and mixed again
            bool stoppedToo = false;
            try { exportTrim({clip, to, 0, 6, {}, false, volume}, progress, stop); } catch (const std::exception&) { stoppedToo = true; }
            CHECK(stoppedToo && !fs::exists(to) && !fs::exists(dir / L"trim.mp4.part"));
        }
        bool stopped = false;
        try { exportSized({clip, to, 0, 6, {}, false}, 400'000, progress, stop); } catch (const std::exception&) { stopped = true; }
        CHECK(stopped && !fs::exists(to) && !fs::exists(dir / L"trim.mp4.part"));
        for (const auto& e : fs::directory_iterator(fs::temp_directory_path()))
            CHECK(!e.path().filename().native().starts_with(L"ClipsAndSnips-export-" + std::to_wstring(GetCurrentProcessId())));

        bool threw = false;
        try { exportTrim({clip, to, 5, 4, {}, false}, progress, go); } catch (const std::exception&) { threw = true; }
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

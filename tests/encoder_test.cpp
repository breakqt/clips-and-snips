// The GPU's recording encoders through the real replay buffer, clip saver and
// lossless trim. Uses textures in GPU memory; opens no window.
// With a path: keeps the AV1 clip there.
#include "../src/clip_saver.h"
#include "../src/encoder.h"
#include "../src/ff_log.h"
#include "../src/exporter.h"
#include "../src/media_file.h"
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace fs = std::filesystem;

static int g_failed = 0;
#define CHECK(x) \
    do { if (!(x)) { printf("FAILED line %d: %s\n", __LINE__, #x); ++g_failed; } } while (0)

static constexpr int kW = 1920, kH = 1080, kFps = 60, kKeep = 4, kFrames = 9 * kFps + 30;

static com_ptr<ID3D11Device> g_dev;
static void logLine(const std::string& s) { printf("  %s\n", s.c_str()); }

// Blocks of noise, larger than the picture, to scroll across.
static com_ptr<ID3D11Texture2D> scenery() {
    const int w = kW + 512, h = kH + 512;
    std::vector<uint32_t> px(size_t(w) * h);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            uint32_t v = uint32_t(x / 6) * 73856093u ^ uint32_t(y / 6) * 19349663u;
            v = (v ^ v >> 13) * 1274126177u;
            px[size_t(y) * w + x] = v | 0xFF000000;
        }
    D3D11_TEXTURE2D_DESC td{UINT(w), UINT(h), 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
    const D3D11_SUBRESOURCE_DATA init{px.data(), UINT(w) * 4, 0};
    com_ptr<ID3D11Texture2D> t;
    check(g_dev->CreateTexture2D(&td, &init, t.put()), "test texture");
    return t;
}

struct Clip {
    std::vector<std::vector<uint8_t>> packets;
    std::vector<bool> keys;
    int decoded = 0;
};

// Every packet, and how many pictures decode without an error.
static Clip load(const fs::path& file) {
    MediaFile m(file);
    const AVStream* s = m.video();
    Clip out;
    FfPtr<AVCodecContext> d(avcodec_alloc_context3(avcodec_find_decoder(s->codecpar->codec_id)));
    ffcheck(avcodec_parameters_to_context(d.get(), s->codecpar), "parameters");
    d->thread_count = 4;
    d->err_recognition = AV_EF_EXPLODE;
    ffcheck(avcodec_open2(d.get(), nullptr, nullptr), "decoder");
    FfPtr<AVPacket> p(av_packet_alloc());
    FfPtr<AVFrame> f(av_frame_alloc());
    m.select({s->index});
    const auto drain = [&] {
        while (avcodec_receive_frame(d.get(), f.get()) == 0) {
            CHECK(f->width == kW && f->height == kH && !(f->flags & AV_FRAME_FLAG_CORRUPT));
            ++out.decoded;
        }
    };
    while (m.read(p.get())) {
        out.packets.emplace_back(p->data, p->data + p->size);
        out.keys.push_back((p->flags & AV_PKT_FLAG_KEY) != 0);
        int r;
        while ((r = avcodec_send_packet(d.get(), p.get())) == AVERROR(EAGAIN)) drain();
        ffcheck(r, "decode");
        drain();
        av_packet_unref(p.get());
    }
    avcodec_send_packet(d.get(), nullptr);
    drain();
    return out;
}

static void replay(Encoder& enc, AVCodecID id, const fs::path& dir, const wchar_t* keepAt) {
    Converter conv(g_dev.get(), enc.width(), enc.height(), kFps);
    const auto pic = scenery();
    // As in session.cpp.
    RingBuffer ring(ringSizeFor(enc.codec()->bit_rate, kKeep).bytes, int64_t(kKeep + 2) * kFps);
    AudioTracks none;
    fs::path saved;
    ClipSaver saver(ring, enc.codec(), none, int64_t(kKeep) * kFps, logLine, [&](const fs::path& p) { saved = p; });

    int64_t bytes = 0, count = 0;
    const Encoder::Sink sink = [&](AVPacket* p) {
        const bool key = (p->flags & AV_PKT_FLAG_KEY) != 0;
        CHECK(p->pts == count && p->dts <= p->pts);  // one packet a frame, in order
        CHECK(key == (p->pts % kFps == 0));          // a keyframe each second, and no others
        CHECK(ring.push({p->data, size_t(p->size), p->pts, p->dts, p->duration, key}));
        bytes += p->size;
        ++count;
    };
    for (int i = 0; i < kFrames; ++i) {
        const LONG x = i * 5 % 512, y = i * 3 % 512;
        const bool fresh = i % 4 != 3;  // some frames repeat, as in a slow game
        if (fresh) CHECK(conv.setInput({pic.get(), {x, y, x + kW, y + kH}}));
        enc.encode(conv, fresh, i, sink);
    }
    enc.flush(sink);
    CHECK(count == kFrames && ring.stats().dropped == 0 && ring.stats().squeezed == 0);
    printf("  %.1f Mbps\n", double(bytes) * 8 * kFps / kFrames / 1e6);

    // The last 4 s start at 5.5 s, so the clip starts on the keyframe at 5 s.
    const fs::path clip = dir / L"clip.mp4", to = dir / L"trim.mp4";
    saver.start([&] { return clip; }, kFrames);
    saver.wait();
    CHECK(saved == clip && saver.saved() == 1);
    const Clip all = load(clip);
    CHECK(all.packets.size() == 270 && all.decoded == 270 && all.keys[0]);
    {
        MediaFile m(clip);
        CHECK(m.video()->codecpar->codec_id == id && m.frameRate() == kFps);
        const auto keys = m.keyframes();
        CHECK(keys.size() == 5);
        for (size_t i = 0; i < keys.size(); ++i) CHECK(std::abs(keys[i] - double(i)) < 0.001);
    }

    // From 1.7 to 3.5 s: starts on the keyframe at 1 s, bit for bit the same.
    std::atomic<float> progress{0};
    const auto r = exportTrim({clip, to, 1.7, 3.5, {}, false}, progress, false);
    CHECK(std::abs(r.start - 1) < 0.001 && std::abs(r.seconds - 2.5) < 0.02);
    const Clip t = load(to);
    CHECK(t.packets.size() == 150 && t.decoded == 150 && t.keys[0]);
    CHECK(t.packets.size() + kFps <= all.packets.size() && std::equal(t.packets.begin(), t.packets.end(), all.packets.begin() + kFps));
    CHECK(MediaFile(to).video()->codecpar->codec_id == id);
    if (keepAt) fs::copy_file(clip, keepAt, fs::copy_options::overwrite_existing);
}

// What FFmpeg says and which options it ignored must reach the log.
static void messages() {
    FfErrors outer;
    {
        FfErrors inner;
        av_log(nullptr, AV_LOG_ERROR, "Required: %d.%d Found: %d.%d\n", 13, 1, 13, 0);
        av_log(nullptr, AV_LOG_WARNING, "not an error\n");
        av_log(nullptr, AV_LOG_ERROR, "second\n");
        CHECK(inner.take() == "Required: 13.1 Found: 13.0; second" && inner.take().empty());
    }
    av_log(nullptr, AV_LOG_ERROR, "outer\n");
    CHECK(outer.take() == "outer");

    const AVCodec* codec = avcodec_find_encoder_by_name("libx264");
    FfPtr<AVCodecContext> x(avcodec_alloc_context3(codec));
    x->width = x->height = 128;
    x->pix_fmt = AV_PIX_FMT_YUV420P;
    x->time_base = {1, 60};
    AVDictionary* o = nullptr;
    av_dict_set(&o, "preset", "veryfast", 0);
    av_dict_set(&o, "renamed", "1", 0);
    ffcheck(avcodec_open2(x.get(), codec, &o), "open x264");
    CHECK(unusedOptions("libx264", o) == "WARNING: libx264 ignored unknown options: renamed=1");
    av_dict_free(&o);
    CHECK(unusedOptions("libx264", o).empty());
}

int wmain(int argc, wchar_t** argv) {
    av_log_set_level(AV_LOG_ERROR);
    const fs::path dir = fs::temp_directory_path() / L"clipper encoder t\u00e9st";
    fs::remove_all(dir);
    fs::create_directories(dir);
    try {
        winrt::init_apartment();
        messages();
        check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr, 0,
                                D3D11_SDK_VERSION, g_dev.put(), nullptr, nullptr), "D3D11CreateDevice");
        g_dev.as<ID3D11Multithread>()->SetMultithreadProtected(TRUE);
        EncoderConfig cfg;
        cfg.width = kW;
        cfg.height = kH;

        const auto usual = Encoder::open(g_dev.get(), cfg, logLine);
        const std::string normal = usual->codec()->codec->name;
        CHECK(usual->codec()->codec_id == AV_CODEC_ID_H264);  // AV1 only when asked

        // A preferred encoder that doesn't work: the same one as without it.
        cfg.prefer = "broken";
        const auto back = Encoder::open(g_dev.get(), cfg, logLine);
        CHECK(back->codec()->codec->name == normal && back->codec()->bit_rate == usual->codec()->bit_rate);
        replay(*back, AV_CODEC_ID_H264, dir, nullptr);

        // Encoders that failed while recording are passed over, down to x264, which never is.
        EncoderConfig next = cfg;
        next.prefer = "av1";
        for (int i = 0; i < 10; ++i) {
            const std::string name = Encoder::open(g_dev.get(), next, logLine)->codec()->codec->name;
            CHECK(name == "libx264" || std::find(next.skip.begin(), next.skip.end(), name) == next.skip.end());
            next.skip.push_back(name);
        }
        CHECK(next.skip.back() == "libx264");
        next.force = normal;  // one chosen by hand is used anyway
        CHECK(Encoder::open(g_dev.get(), next, logLine)->codec()->codec->name == normal);

        cfg.prefer = "av1";
        const auto av1 = Encoder::open(g_dev.get(), cfg, logLine);
        if (av1->codec()->codec_id == AV_CODEC_ID_AV1) {
            CHECK(std::abs(double(av1->codec()->bit_rate) / double(usual->codec()->bit_rate) - kAv1Rate) < 0.001);
            cfg.bitrate = 12'000'000;  // one set by hand is used as it is
            CHECK(Encoder::open(g_dev.get(), cfg, logLine)->codec()->bit_rate == 12'000'000);
            replay(*av1, AV_CODEC_ID_AV1, dir, argc > 1 ? argv[1] : nullptr);
        } else {
            CHECK(av1->codec()->codec->name == normal && av1->codec()->bit_rate == usual->codec()->bit_rate);
            puts("  SKIPPED: this GPU has no AV1 encoder, so only the fallback was tested");
        }
    } catch (const std::exception& e) {
        printf("FAILED: %s\n", e.what());
        ++g_failed;
    }
    fs::remove_all(dir);
    puts(g_failed ? "encoder tests FAILED" : "encoder tests passed");
    return g_failed != 0;
}

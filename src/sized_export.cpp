#include "sized_export.h"
#include "encoder.h"
#include "ff_log.h"
#include "muxer.h"
#include "text.h"
#include <algorithm>
#include <cmath>
#include <functional>

namespace fs = std::filesystem;

// Which frames to keep for at most so many a second. Whole steps only: every other frame is smooth, two out of three is not.
static int stepFor(int fps, int most) { return std::max(1, int(std::ceil(double(fps) / most - 0.05))); }

std::optional<SizedPlan> planSized(int width, int height, int fps, int64_t sourceRate, double seconds, int64_t limit, bool av1) {
    if (width < 2 || height < 2 || fps < 1 || seconds <= 0) return {};
    const double total = double(limit) * 8 * 0.98 / seconds;
    SizedPlan p;
    p.fps = fps;
    p.audioRate = std::clamp(int64_t(total * 0.05) / 1000 * 1000, int64_t(64'000), int64_t(160'000));
    const double rate = total - double(p.audioRate);
    if (rate < 100'000) return {};

    // Bits per pixel a picture needs: 0.055 for a busy game, less if the recorder needed little itself.
    double need = 0.055;
    if (sourceRate > 0) need = std::min(need, 0.6 * double(sourceRate) / (double(width) * height * fps));

    if (av1) need *= kAv1Rate;

    const auto use = [&](int lines, int most) {
        const double k = std::min({1.0, double(lines) / std::min(width, height), 3840.0 / std::max(width, height)});
        p.width = std::max(2, int(std::lround(width * k / 2)) * 2);
        p.height = std::max(2, int(std::lround(height * k / 2)) * 2);
        p.every = stepFor(fps, most);
        p.videoRate = int64_t(rate);
        p.quality = rate * p.every / (double(p.width) * p.height * fps) / need;
        return p.quality >= 1;
    };
    const bool fits = use(2160, 60) || use(1440, 60) || use(1080, 60) || use(1080, 30) || use(900, 30) || use(720, 30) ||
                      use(540, 30) || use(360, 30);
    (void)fits;  // if not even the last one does, it is still the best there is
    // More than this can't be seen, so a short or calm clip comes out smaller than the limit.
    if (sourceRate > 0) p.videoRate = std::min(p.videoRate, std::max(sourceRate * 3 / 2, int64_t(100'000)));
    p.videoRate = std::min(p.videoRate, int64_t(0.25 * p.width * p.height * p.fps / p.every));
    return p;
}

SizedPlan planYouTube(int width, int height, int fps) {
    SizedPlan p;
    p.fps = std::max(1, fps);
    p.every = stepFor(p.fps, 60);
    const double k = std::max(1.0, 1440.0 / std::max(1, std::min(width, height)));
    // av1_amf only writes widths that are a multiple of 8, whatever it is asked for.
    p.width = std::max(8, int(std::lround(width * k / 8)) * 8);
    p.height = std::max(2, int(std::lround(height * k / 2)) * 2);
    // YouTube asks for 24 Mbps at 1440p60. More for more pixels, which gives 54 at 4K60 (it asks for 53 to 68).
    p.videoRate = int64_t(24e6 * std::max(1.0, double(p.width) * p.height / (2560.0 * 1440.0)));
    p.audioRate = 192'000;  // as recorded. YouTube asks for 384, but FFmpeg's AAC encoder can hang at that.
    p.quality = 1;
    return p;
}

const char* sizedEncoder(bool av1) { return av1 ? "libsvtav1" : "libx264"; }

namespace {

// x264's notes from the first pass, gone when this is.
struct TempFolder {
    fs::path path;
    TempFolder() {
        path = fs::temp_directory_path() / (L"ClipsAndSnips-export-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
        fs::create_directories(path);
    }
    ~TempFolder() {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
};

constexpr int kOnGpu = 0;  // instead of a pass of x264 or SVT-AV1: the only pass, by the GPU's encoder

class SizedVideo {
public:
    using Sink = std::function<void(const AVPacket*)>;

    SizedVideo(const TrimJob& job, const SizedPlan& plan, bool av1, const std::atomic<bool>& cancel, const ExportLog& log)
        : src_(job.from), in_(job.in), out_(job.out), plan_(plan), av1_(av1), cancel_(cancel), log_(log) {}

    double start() const { return start_; }     // of the first frame kept; known after a pass
    int64_t frames() const { return frames_; }  // length in output frames

    // One pass over the whole trim. ready is called before the first packet.
    void run(int pass, int64_t rate, const std::string& stats, const std::function<void(const AVCodecContext*)>& ready,
             const Sink& sink, const std::function<void(float)>& progress) {
        const AVStream* v = src_.video();
        const AVCodec* codec = avcodec_find_decoder(v->codecpar->codec_id);
        if (!codec) throw std::runtime_error("no decoder for this clip");
        FfPtr<AVCodecContext> dec(avcodec_alloc_context3(codec));
        FfPtr<AVPacket> pkt(av_packet_alloc());
        FfPtr<AVFrame> f(av_frame_alloc());
        if (!dec || !pkt || !f) throw std::bad_alloc();
        ffcheck(avcodec_parameters_to_context(dec.get(), v->codecpar), "video parameters");
        dec->pkt_timebase = v->time_base;
        dec->thread_count = 0;
        ffcheck(avcodec_open2(dec.get(), codec, nullptr), "open video decoder");
        if (pass == kOnGpu) openGpu(rate);
        else openEncoder(pass, rate, stats);
        if (ready) ready(gpu_ ? gpu_->codec() : enc_.get());

        const double tb = av_q2d(v->time_base), half = 0.5 / plan_.fps;
        int64_t last = -1;
        start_ = -1;
        bool past = false;
        const auto receive = [&] {
            for (;;) {
                const int r = avcodec_receive_frame(dec.get(), f.get());
                if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) return;
                ffcheck(r, "decode video");
                const double at = double(f->best_effort_timestamp) * tb;
                if (at >= out_ - 0.001) past = true;
                if (past || at < in_ - half) continue;
                if (start_ < 0) start_ = at;
                // Counted from the clip's clock, so a frame it is missing stays a gap and the sound stays in time.
                const int64_t n = std::llround((at - start_) * plan_.fps) / plan_.every;
                if (n <= last) continue;
                last = n;
                encode(scaled(f.get()).get(), n, sink);
                progress(std::clamp(float((at - in_) / (out_ - in_)), 0.f, 1.f));
            }
        };
        src_.select({v->index});
        src_.seek(v->index, std::max(0.0, in_ - half));
        while (!past && src_.read(pkt.get())) {
            if (cancel_) throw std::runtime_error("cancelled");
            // Damaged packets cost a picture, not the export.
            const int r = avcodec_send_packet(dec.get(), pkt.get());
            av_packet_unref(pkt.get());
            if (r != AVERROR_INVALIDDATA) ffcheck(r, "decode video");
            receive();
        }
        if (!past) {
            ffcheck(avcodec_send_packet(dec.get(), nullptr), "decode video");
            receive();
        }
        if (last < 0) throw std::runtime_error("nothing to export there");
        frames_ = last + 1;
        encode(nullptr, 0, sink);
        enc_.reset();  // completes the notes for the next pass
        gpu_.reset();
    }

private:
    void openGpu(int64_t rate) {
        com_ptr<ID3D11Device> dev;  // only says which GPU to try first
        for (const auto type : {D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP})
            if (!dev) D3D11CreateDevice(nullptr, type, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, dev.put(), nullptr, nullptr);
        if (!dev) throw std::runtime_error("no graphics device");
        EncoderConfig cfg;
        cfg.width = plan_.width;
        cfg.height = plan_.height;
        cfg.fps = plan_.fps;
        cfg.every = plan_.every;
        cfg.bitrate = rate;
        cfg.prefer = "av1";
        cfg.fromMemory = true;
        gpu_ = Encoder::open(dev.get(), cfg, [this](const std::string& s) { if (log_) log_(s); });
    }

    void openEncoder(int pass, int64_t rate, const std::string& stats) {
        const AVCodec* codec = avcodec_find_encoder_by_name(sizedEncoder(av1_));
        if (!codec) throw std::runtime_error(av1_ ? "no AV1 encoder in this FFmpeg build" : "no x264 in this FFmpeg build");
        enc_.reset(avcodec_alloc_context3(codec));
        if (!enc_) throw std::bad_alloc();
        AVCodecContext* x = enc_.get();
        const AVCodecParameters* from = src_.video()->codecpar;
        x->width = plan_.width;
        x->height = plan_.height;
        x->pix_fmt = AV_PIX_FMT_YUV420P;
        x->framerate = av_make_q(plan_.fps, plan_.every);
        x->time_base = av_inv_q(x->framerate);
        x->bit_rate = rate;
        x->gop_size = 5 * plan_.fps / plan_.every;
        x->color_range = from->color_range;
        x->colorspace = from->color_space;
        x->color_primaries = from->color_primaries;
        x->color_trc = from->color_trc;
        x->chroma_sample_location = from->chroma_location;
        x->flags |= AV_CODEC_FLAG_GLOBAL_HEADER | (pass == 1 ? AV_CODEC_FLAG_PASS1 : AV_CODEC_FLAG_PASS2);
        AVDictionary* o = nullptr;
        av_dict_set(&o, "preset", av1_ ? "6" : "slow", 0);
        if (!av1_) av_dict_set(&o, "stats", stats.c_str(), 0);
        else if (pass == 1) notes_.clear();
        else x->stats_in = notes_.data();  // stays ours; the encoder only reads it
        const int r = avcodec_open2(x, codec, &o);
        const std::string unused = unusedOptions(codec->name, o);
        av_dict_free(&o);
        if (log_ && !unused.empty()) log_(unused);
        ffcheck(r, av1_ ? "open AV1 encoder" : "open x264");
    }

    FfPtr<AVFrame> scaled(const AVFrame* f) {
        const AVPixelFormat format = gpu_ ? AV_PIX_FMT_NV12 : AV_PIX_FMT_YUV420P;
        if (f->width == plan_.width && f->height == plan_.height && f->format == format) {
            FfPtr<AVFrame> same(av_frame_clone(f));
            if (!same) throw std::bad_alloc();
            return same;
        }
        if (!sws_) {
            sws_.reset(sws_alloc_context());
            if (!sws_) throw std::bad_alloc();
            sws_->flags = SWS_LANCZOS | SWS_ACCURATE_RND;
            sws_->threads = 0;
        }
        FfPtr<AVFrame> out(av_frame_alloc());
        if (!out) throw std::bad_alloc();
        out->format = format;
        out->width = plan_.width;
        out->height = plan_.height;
        // The same colours on both sides, so only the size changes.
        out->color_range = f->color_range;
        out->colorspace = f->colorspace;
        out->color_primaries = f->color_primaries;
        out->color_trc = f->color_trc;
        out->chroma_location = f->chroma_location;
        ffcheck(av_frame_get_buffer(out.get(), 0), "picture");
        ffcheck(sws_scale_frame(sws_.get(), out.get(), f), "scale picture");
        return out;
    }

    void encode(AVFrame* f, int64_t pts, const Sink& sink) {
        if (f) {
            f->pts = pts;
            f->duration = 1;
            f->pict_type = AV_PICTURE_TYPE_NONE;  // or x264 repeats the clip's keyframes
            f->flags &= ~AV_FRAME_FLAG_KEY;
        }
        if (gpu_) return gpu_->encode(f, [&](AVPacket* p) { if (sink) sink(p); });
        ffcheck(avcodec_send_frame(enc_.get(), f), "encode video");
        FfPtr<AVPacket> p(av_packet_alloc());
        if (!p) throw std::bad_alloc();
        for (;;) {
            const int r = avcodec_receive_packet(enc_.get(), p.get());
            // AV1 hands its notes over here, the last of them at the end; x264 writes its own file.
            if (av1_ && (r >= 0 || r == AVERROR_EOF) && (enc_->flags & AV_CODEC_FLAG_PASS1) && enc_->stats_out) notes_ += enc_->stats_out;
            if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) return;
            ffcheck(r, "encode video");
            if (p->duration <= 0) p->duration = 1;
            if (sink) sink(p.get());
            av_packet_unref(p.get());
        }
    }

    MediaFile src_;
    double in_, out_;
    SizedPlan plan_;
    bool av1_;
    std::string notes_;  // AV1 only: from the first pass, for the second
    const std::atomic<bool>& cancel_;
    ExportLog log_;
    FfPtr<AVCodecContext> enc_;
    std::unique_ptr<Encoder> gpu_;  // or this one
    FfPtr<SwsContext> sws_;
    double start_ = -1;
    int64_t frames_ = 0;
};

// The unmuted tracks as one.
ExportAudio oneTrack(const TrimJob& job, MediaFile& sound, double start, int64_t rate, const std::atomic<bool>& cancel,
                     bool normalize = false) {
    ExportAudio audio = loadAudio(sound, wantedAudio(sound, job.muted), start, job.out, job.volume, &cancel);
    auto& tracks = audio.tracks;
    const AVCodecContext* only = tracks.size() == 1 ? tracks[0].in.codec : nullptr;
    // A lone track in some other format is copied as it is.
    if (tracks.size() > 1 || volumeChanged(job, sound) || (only && only->codec_id == AV_CODEC_ID_AAC && only->sample_rate == 48000 && only->ch_layout.nb_channels == 2)) {
        MixedAudio mix = mixAudio(audio.copies(), rate, &cancel, normalize);
        const std::string title = tracks.size() > 1 ? kMixTitle : tracks[0].title;
        tracks.clear();
        audio.codecs.push_back(std::move(mix.codec));
        tracks.push_back({{audio.codecs.back().get(), std::move(mix.packets)}, title});
    }
    return audio;
}

// One encode of the trim into a file. rate and pass are SizedVideo::run's.
void writeFile(const fs::path& to, SizedVideo& video, const SizedPlan& plan, int pass, int64_t rate, const std::string& stats,
               std::vector<ExportTrack>& tracks, TrimResult& result, const std::function<void(float)>& progress) {
    std::unique_ptr<Muxer> mux;
    std::vector<AudioStreamInfo> info;
    for (auto& t : tracks) {
        info.push_back({t.in.codec, t.title});
        t.next = 0;
    }
    const double tick = double(plan.every) / plan.fps;
    const auto writeAudio = [&](double until) {  // seconds into the export
        for (size_t i = 0; i < tracks.size(); ++i) {
            ExportTrack& t = tracks[i];
            const AVRational tb = t.in.codec->time_base;
            const int64_t zero = std::llround(video.start() / av_q2d(tb));
            for (; t.next < t.in.packets.size(); ++t.next) {
                const AVPacket* p = t.in.packets[t.next].get();
                if (double(p->pts - zero) * av_q2d(tb) > until) break;
                if (p->pts < zero) continue;
                FfPtr<AVPacket> q(av_packet_clone(p));  // the next try needs the original
                if (!q) throw std::bad_alloc();
                q->pts = q->dts = p->pts - zero;
                mux->write(q.get(), i + 1);
            }
        }
    };
    int64_t videoBytes = 0;
    video.run(
        pass, rate, stats,
        [&](const AVCodecContext* c) {
            result.width = c->width;
            result.height = c->height;
            result.fps = av_q2d(c->framerate);
            result.av1 = c->codec_id == AV_CODEC_ID_AV1;
            result.hevc = c->codec_id == AV_CODEC_ID_HEVC;
            mux = std::make_unique<Muxer>(utf8(to.native()), c, info, true);
        },
        [&](const AVPacket* p) {
            videoBytes += p->size;
            writeAudio(double(p->dts) * tick);
            mux->write(p, 0);
        },
        progress);
    result.start = video.start();
    result.seconds = double(video.frames()) * tick;
    writeAudio(result.seconds);
    mux->finish();
    result.videoRate = std::llround(double(videoBytes) * 8 / result.seconds);
}

}  // namespace

TrimResult exportSized(const TrimJob& job, int64_t limit, std::atomic<float>& progress, const std::atomic<bool>& cancel,
                       bool av1, const ExportLog& log) {
    if (job.out <= job.in) throw std::runtime_error("the end is before the start");
    MediaFile sound(job.from);
    const AVCodecParameters* par = sound.video()->codecpar;
    const auto plan = planSized(par->width, par->height, sound.frameRate(), sound.videoRate(job.in, job.out), job.out - job.in, limit, av1);
    if (!plan) throw std::runtime_error("too long for this size; trim it first");

    const TempFolder temp;
    const std::string stats = utf8((temp.path / L"pass").native());
    SizedVideo video(job, *plan, av1, cancel, log);
    video.run(1, plan->videoRate, stats, {}, {}, [&](float p) { progress = p * 0.3f; });
    const double start = video.start(), seconds = double(video.frames()) * plan->every / plan->fps;

    ExportAudio audio = oneTrack(job, sound, start, plan->audioRate, cancel, true);
    auto& tracks = audio.tracks;
    // What the video has to share the file with, the file's own tables included.
    int64_t rest = 6000 + video.frames() * 20;
    for (const auto& t : tracks)
        for (const auto& p : t.in.packets) rest += p->size + 12;
    const double room = double(limit - rest) * 8 / seconds;

    // Written under a temporary name, so a file called .mp4 is always complete.
    TrimResult result{start, seconds};
    fs::path part = job.to;
    part += L".part";
    try {
        // Going over costs a whole second pass, which is slow in AV1, so that leaves more room.
        double rate = std::min(double(plan->videoRate), room * (av1 ? 0.97 : 0.99));
        for (int tries = 0;; ++tries) {
            if (rate < 50'000) throw std::runtime_error("too long for this size; trim it first");
            result.retries = tries;
            result.lastTarget = int64_t(rate);
            if (tries == 0) result.firstTarget = result.lastTarget;
            writeFile(part, video, *plan, 2, int64_t(rate), stats, tracks, result, [&](float p) { progress = 0.3f + p * 0.69f; });
            const int64_t size = int64_t(fs::file_size(part));
            if (size <= limit) break;
            if (tries == 4) throw std::runtime_error("it won't fit in this size; trim it first");
            // Over: aim lower by what it missed by, and a little more.
            rate = std::min(rate * 0.97, rate - double(size - limit) * 8 / seconds * 1.1);
        }
        fs::rename(part, job.to);
    } catch (...) {
        std::error_code ignored;
        fs::remove(part, ignored);
        throw;
    }
    progress = 1;
    result.bytes = int64_t(fs::file_size(job.to));
    return result;
}

TrimResult exportYouTube(const TrimJob& job, std::atomic<float>& progress, const std::atomic<bool>& cancel, const ExportLog& log) {
    if (job.out <= job.in) throw std::runtime_error("the end is before the start");
    MediaFile sound(job.from);
    const AVCodecParameters* par = sound.video()->codecpar;
    const SizedPlan plan = planYouTube(par->width, par->height, sound.frameRate());
    SizedVideo video(job, plan, false, cancel, log);
    // The first picture can be half a frame before the mark.
    ExportAudio audio = oneTrack(job, sound, std::max(0.0, job.in - 0.5 / plan.fps), plan.audioRate, cancel);

    TrimResult result;
    fs::path part = job.to;
    part += L".part";
    try {
        writeFile(part, video, plan, kOnGpu, plan.videoRate, "", audio.tracks, result, [&](float p) { progress = p * 0.99f; });
        fs::rename(part, job.to);
    } catch (...) {
        std::error_code ignored;
        fs::remove(part, ignored);
        throw;
    }
    progress = 1;
    result.bytes = int64_t(fs::file_size(job.to));
    return result;
}

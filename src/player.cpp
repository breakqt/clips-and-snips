#include "player.h"
#include "audio_mix.h"
#include <algorithm>
#include <audioclient.h>
#include <mmdeviceapi.h>
#pragma warning(push, 0)
extern "C" {
#include <libavutil/pixdesc.h>
#include <libswresample/swresample.h>
}
#pragma warning(pop)

static constexpr size_t kAhead = 4;  // pictures decoded in advance
static constexpr double kEps = 0.001;
static constexpr int kRate = 48000;

Player::Player(ID3D11Device* dev, const std::filesystem::path& file, std::function<void()> wake)
    : file_(file), wake_(std::move(wake)), info_(file) {
    dev_.copy_from(dev);
    dev_->GetImmediateContext(ctx_.put());
    size_ = {info_.video()->codecpar->width, info_.video()->codecpar->height};
    keyframes_ = info_.keyframes();
    frameRate_ = info_.frameRate();
    for (const auto& a : info_.audio()) {
        Track& t = tracks_.emplace_back();
        t.title = a.title;
        t.length = int64_t(std::clamp(info_.duration(), 0.0, 3600.0) * kRate);
        t.pcm.reset(static_cast<int16_t*>(calloc(size_t(t.length) + 1, 2 * sizeof(int16_t))));
        if (!t.pcm) throw std::bad_alloc();
    }
    try {
        videoThread_ = std::thread([this] { guard(&Player::videoLoop); });
        loadThread_ = std::thread([this] { guard(&Player::loadAudio); });
        audioThread_ = std::thread([this] { guard(&Player::audioLoop); });
    } catch (...) {
        quit_ = true;
        video_.notify_all();
        for (auto* t : {&videoThread_, &loadThread_, &audioThread_})
            if (t->joinable()) t->join();
        throw;
    }
}

Player::~Player() {
    {
        const std::lock_guard lock(m_);
        quit_ = true;
    }
    video_.notify_all();
    audio_.notify_all();
    videoThread_.join();
    loadThread_.join();
    audioThread_.join();
}

void Player::guard(void (Player::*f)()) {
    std::string what;
    try {
        winrt::init_apartment();
        (this->*f)();
        return;
    } catch (const winrt::hresult_error& e) {
        what = winrt::to_string(e.message());
    } catch (const std::exception& e) {
        what = e.what();
    }
    {
        const std::lock_guard lock(m_);
        error_ = what;
    }
    wake_();
}

// ---- controls

double Player::now() const {
    if (!playing_ || clockAt_ == 0) return pos_;
    return std::min(pos_ + nowSec() - clockAt_, stopAt_);
}

void Player::play(double stopAt) {
    const std::lock_guard lock(m_);
    if (playing_) return;
    playing_ = true;
    stopAt_ = std::min(stopAt, duration());
    clockAt_ = 0;
    ++change_;
    audio_.notify_all();
}

void Player::pause() {
    const std::lock_guard lock(m_);
    if (!playing_) return;
    pos_ = now();
    // Stay on the picture that is showing.
    if (!seekWanted_ && !seeking_ && shown_ && std::abs(pos_ - shown_->from) < 0.25) pos_ = shown_->from;
    playing_ = false;
    ++change_;
    audio_.notify_all();
}

void Player::seek(double t) {
    const std::lock_guard lock(m_);
    t = std::clamp(t, 0.0, std::max(0.0, duration() - kEps));
    pos_ = t;
    clockAt_ = 0;
    ++change_;
    audio_.notify_all();
    if (!seekWanted_ && !seeking_ && shown_ && t >= shown_->from - kEps && (queue_.empty() || !queue_.front()->jump)) {
        // One step ahead is usually decoded already.
        if (t < shown_->to - kEps) return;
        while (!queue_.empty() && queue_.front()->to <= t + kEps) {
            free_.push_back(std::move(queue_.front()));
            queue_.pop_front();
        }
        if (!queue_.empty()) {
            queue_.front()->jump = true;
            video_.notify_all();
            return;
        }
    }
    target_ = t;
    seekWanted_ = true;
    video_.notify_all();
}

bool Player::playing() {
    const std::lock_guard lock(m_);
    return playing_;
}

double Player::position() {
    const std::lock_guard lock(m_);
    return now();
}

std::pair<double, double> Player::shownFrame() {
    const std::lock_guard lock(m_);
    if (!shown_ || seekWanted_ || seeking_) return {now(), now() + frameTime()};
    return {shown_->from, shown_->to};
}

std::string Player::error() {
    const std::lock_guard lock(m_);
    return error_;
}

bool Player::update() {
    const std::lock_guard lock(m_);
    const double t = now();
    bool changed = false;
    while (!queue_.empty() && (queue_.front()->jump || (playing_ && !seekWanted_ && queue_.front()->from <= t + kEps))) {
        if (shown_) free_.push_back(std::move(shown_));
        shown_ = std::move(queue_.front());
        shown_->jump = false;
        queue_.pop_front();
        changed = true;
    }
    if (changed) video_.notify_all();
    if (playing_ && t >= stopAt_ - kEps) {
        playing_ = false;
        pos_ = shown_ ? shown_->from : t;
        ++change_;
        audio_.notify_all();
        changed = true;
    }
    return changed;
}

double Player::untilNext() {
    const std::lock_guard lock(m_);
    return !playing_ || seekWanted_ || queue_.empty() ? 1e9 : std::max(0.0, queue_.front()->from - now());
}

// ---- video

static AVPixelFormat pickFormat(AVCodecContext*, const AVPixelFormat* f) {
    for (const auto* p = f; *p != AV_PIX_FMT_NONE; ++p)
        if (*p == AV_PIX_FMT_D3D11) return *p;
    // No hardware decoder for this one: the first format that isn't a GPU's.
    for (; *f != AV_PIX_FMT_NONE; ++f)
        if (!(av_pix_fmt_desc_get(*f)->flags & AV_PIX_FMT_FLAG_HWACCEL)) return *f;
    return AV_PIX_FMT_NONE;
}

void Player::copyPicture(const AVFrame* f, Frame& out) {
    const UINT w = UINT(size_.cx + 1) & ~1u, h = UINT(size_.cy + 1) & ~1u;
    if (!out.tex) {
        D3D11_TEXTURE2D_DESC d{};
        d.Width = w;
        d.Height = h;
        d.MipLevels = d.ArraySize = 1;
        d.Format = DXGI_FORMAT_NV12;
        d.SampleDesc.Count = 1;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        check(dev_->CreateTexture2D(&d, nullptr, out.tex.put()), "create picture");
    }
    if (f->width != size_.cx || f->height != size_.cy) throw std::runtime_error("the picture size changes within this clip");
    if (f->format == AV_PIX_FMT_D3D11) {
        const auto* fc = reinterpret_cast<const AVHWFramesContext*>(f->hw_frames_ctx->data);
        if (fc->sw_format != AV_PIX_FMT_NV12) throw std::runtime_error("no preview for this kind of video");
        const D3D11_BOX box{0, 0, 0, w, h, 1};
        ctx_->CopySubresourceRegion(out.tex.get(), 0, 0, 0, 0, reinterpret_cast<ID3D11Texture2D*>(f->data[0]),
                                    UINT(reinterpret_cast<intptr_t>(f->data[1])), &box);
        return;
    }
    const bool planar = f->format == AV_PIX_FMT_YUV420P || f->format == AV_PIX_FMT_YUVJ420P;
    if (!planar && f->format != AV_PIX_FMT_NV12) throw std::runtime_error("no preview for this kind of video");
    upload_.resize(size_t(w) * h * 3 / 2);
    for (UINT y = 0; y < h; ++y)
        memcpy(&upload_[size_t(y) * w], f->data[0] + ptrdiff_t(std::min<UINT>(y, f->height - 1)) * f->linesize[0], f->width);
    for (UINT y = 0; y < h / 2; ++y) {
        uint8_t* d = &upload_[size_t(h + y) * w];
        const uint8_t* u = f->data[1] + ptrdiff_t(y) * f->linesize[1];
        if (!planar) {
            memcpy(d, u, w);
            continue;
        }
        const uint8_t* v = f->data[2] + ptrdiff_t(y) * f->linesize[2];
        for (UINT x = 0; x < w / 2; ++x) {
            d[2 * x] = u[x];
            d[2 * x + 1] = v[x];
        }
    }
    ctx_->UpdateSubresource(out.tex.get(), 0, nullptr, upload_.data(), w, 0);
}

// On the GPU if there is a device for it, else on the processor.
static FfPtr<AVCodecContext> openDecoder(const AVStream* v, AVBufferRef* hw) {
    // For AV1 FFmpeg would pick libdav1d, which never uses the GPU. Its own decoder does, and can't do without.
    const AVCodec* codec = hw && v->codecpar->codec_id == AV_CODEC_ID_AV1 ? avcodec_find_decoder_by_name("av1") : nullptr;
    if (!codec) codec = avcodec_find_decoder(v->codecpar->codec_id);
    if (!codec) throw std::runtime_error("no decoder for this kind of video");
    FfPtr<AVCodecContext> dec(avcodec_alloc_context3(codec));
    if (!dec) throw std::bad_alloc();
    ffcheck(avcodec_parameters_to_context(dec.get(), v->codecpar), "video parameters");
    dec->pkt_timebase = v->time_base;
    if (hw) {
        dec->hw_device_ctx = av_buffer_ref(hw);
        dec->get_format = pickFormat;
        dec->extra_hw_frames = 2;
    }
    dec->thread_count = 4;  // for software decoding
    ffcheck(avcodec_open2(dec.get(), codec, nullptr), "open video decoder");
    return dec;
}

void Player::videoLoop() {
    MediaFile file(file_);
    const int stream = file.video()->index;
    file.select({stream});
    const double tb = av_q2d(file.video()->time_base);

    FfPtr<AVBufferRef> hw(av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA));
    if (!hw) throw std::bad_alloc();
    auto* d3d = static_cast<AVD3D11VADeviceContext*>(reinterpret_cast<AVHWDeviceContext*>(hw->data)->hwctx);
    d3d->device = dev_.get();
    dev_->AddRef();  // released by FFmpeg
    bool gpu = av_hwdevice_ctx_init(hw.get()) >= 0;
    FfPtr<AVCodecContext> dec;
    if (gpu) {
        try {
            dec = openDecoder(file.video(), hw.get());
        } catch (const std::exception&) {
            gpu = false;
        }
    }
    if (!dec) dec = openDecoder(file.video(), nullptr);

    FfPtr<AVFrame> f(av_frame_alloc()), held(av_frame_alloc());
    FfPtr<AVPacket> pkt(av_packet_alloc());
    if (!f || !held || !pkt) throw std::bad_alloc();
    int bad = 0;
    bool decoded = false;  // this decoder has given a picture
    const auto next = [&] {  // false at the end
        for (;;) {
            const int r = avcodec_receive_frame(dec.get(), f.get());
            if (r == 0) return decoded = true;
            if (r == AVERROR_EOF) return false;
            if (r != AVERROR(EAGAIN)) ffcheck(r, "decode video");
            if (!file.read(pkt.get())) {
                avcodec_send_packet(dec.get(), nullptr);
                continue;
            }
            const int s = avcodec_send_packet(dec.get(), pkt.get());
            av_packet_unref(pkt.get());
            // Damaged packets only cost a picture, but a GPU that can't decode this clip should give up at once.
            if (s < 0 && ((gpu && (s != AVERROR_INVALIDDATA || !decoded)) || ++bad > 100)) ffcheck(s, "decode video");
        }
    };
    const auto times = [&](const AVFrame* p) {
        const double from = double(p->best_effort_timestamp) * tb;
        return std::pair(from, from + (p->duration > 0 ? double(p->duration) * tb : file.frameTime()));
    };

    bool eof = false;
    double reached = 0;  // end of the last decoded picture
    // Decodes the next picture into out, or after a jump the one at target. False if there is none.
    const auto produce = [&](Frame& out, bool jump, double target, bool reposition) {
        const AVFrame* use = nullptr;
        if (jump || reposition) {
            if (reposition || eof || target < reached - kEps || target > reached + 0.5) {
                file.seek(stream, target);
                avcodec_flush_buffers(dec.get());
                eof = false;
            }
            av_frame_unref(held.get());
            while (!quit_ && !use) {
                if (!next()) {
                    eof = true;  // past the last picture: a jump shows that one
                    if (jump && held->buf[0]) use = held.get();
                    break;
                }
                if (times(f.get()).second > target + kEps) use = f.get();
                else {
                    av_frame_unref(held.get());
                    av_frame_move_ref(held.get(), f.get());
                }
            }
        } else if (next()) {
            use = f.get();
        } else {
            eof = true;
        }
        if (use) {
            copyPicture(use, out);
            std::tie(out.from, out.to) = times(use);
            out.jump = jump;
            reached = out.to;
        }
        av_frame_unref(f.get());
        return use != nullptr;
    };

    for (;;) {
        bool jump = false;
        double target = 0;
        std::unique_ptr<Frame> out;
        {
            std::unique_lock lock(m_);
            video_.wait(lock, [&] { return quit_ || seekWanted_ || (!eof && queue_.size() < kAhead); });
            if (quit_) return;
            if (seekWanted_) {
                jump = seeking_ = true;
                seekWanted_ = false;
                target = target_;
                // The picture of an earlier seek still shows first, so dragging
                // along the timeline keeps moving.
                const size_t keep = !queue_.empty() && queue_.front()->jump ? 1 : 0;
                while (queue_.size() > keep) {
                    free_.push_back(std::move(queue_.back()));
                    queue_.pop_back();
                }
            }
            if (!free_.empty()) {
                out = std::move(free_.back());
                free_.pop_back();
            }
        }
        if (!out) out = std::make_unique<Frame>();

        bool got = false;
        try {
            got = produce(*out, jump, target, false);
        } catch (const std::exception&) {
            if (!gpu) throw;
            // The GPU gave up: the processor takes over from the same picture, for the rest of the clip.
            gpu = false;
            av_frame_unref(f.get());
            av_frame_unref(held.get());
            av_packet_unref(pkt.get());
            dec = openDecoder(file.video(), nullptr);
            bad = 0;
            got = produce(*out, jump, jump ? target : reached, true);
        }
        {
            const std::lock_guard lock(m_);
            if (jump) seeking_ = false;
            if (got) queue_.push_back(std::move(out));
            else free_.push_back(std::move(out));
        }
        if (jump) wake_();
    }
}

// ---- audio

void Player::loadAudio() {
    if (tracks_.empty()) return;
    MediaFile file(file_);
    struct Dec {
        FfPtr<AVCodecContext> ctx;
        SwrContext* swr = nullptr;
        int64_t at = -1;
        ~Dec() { swr_free(&swr); }
    };
    std::deque<Dec> decs(tracks_.size());
    std::vector<int> streams;
    for (size_t i = 0; i < tracks_.size(); ++i) {
        const int s = file.audio()[i].stream;
        streams.push_back(s);
        const auto* par = file.stream(s)->codecpar;
        const AVCodec* codec = avcodec_find_decoder(par->codec_id);
        if (!codec) continue;  // that track stays silent
        FfPtr<AVCodecContext> c(avcodec_alloc_context3(codec));
        if (!c) throw std::bad_alloc();
        ffcheck(avcodec_parameters_to_context(c.get(), par), "audio parameters");
        c->pkt_timebase = file.stream(s)->time_base;
        ffcheck(avcodec_open2(c.get(), codec, nullptr), "open audio decoder");
        decs[i].ctx = std::move(c);
    }
    file.select(streams);
    FfPtr<AVPacket> pkt(av_packet_alloc());
    FfPtr<AVFrame> f(av_frame_alloc());
    if (!pkt || !f) throw std::bad_alloc();
    std::vector<int16_t> buf;
    while (!quit_ && file.read(pkt.get())) {
        const size_t i = size_t(std::find(streams.begin(), streams.end(), pkt->stream_index) - streams.begin());
        Dec& d = decs[i];
        Track& t = tracks_[i];
        if (d.ctx) avcodec_send_packet(d.ctx.get(), pkt.get());
        while (d.ctx && avcodec_receive_frame(d.ctx.get(), f.get()) == 0) {
            if (!d.swr) {
                AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
                ffcheck(swr_alloc_set_opts2(&d.swr, &stereo, AV_SAMPLE_FMT_S16, kRate, &f->ch_layout,
                                            AVSampleFormat(f->format), f->sample_rate, 0, nullptr), "audio converter");
                ffcheck(swr_init(d.swr), "audio converter");
            }
            // By timestamp, so a gap stays a gap; a resampled track just runs on.
            if (d.at < 0 || f->sample_rate == kRate)
                d.at = av_rescale_q(f->best_effort_timestamp, file.stream(streams[i])->time_base, {1, kRate});
            const int room = swr_get_out_samples(d.swr, f->nb_samples);
            buf.resize(size_t(std::max(room, 0)) * 2);
            uint8_t* o[] = {reinterpret_cast<uint8_t*>(buf.data())};
            const int n = ffcheck(swr_convert(d.swr, o, room, const_cast<const uint8_t**>(f->extended_data), f->nb_samples), "convert audio");
            const int64_t total = t.length;
            const int64_t from = std::clamp<int64_t>(d.at, 0, total), to = std::clamp<int64_t>(d.at + n, from, total);
            if (to > from) {
                memcpy(&t.pcm[size_t(from) * 2], &buf[size_t(from - d.at) * 2], size_t(to - from) * 4);
                t.ready = std::max<int64_t>(t.ready, to);
            }
            d.at += n;
        }
        av_packet_unref(pkt.get());
    }
    wake_();  // for the waveforms
}

void Player::updatePeaks() {
    constexpr size_t kBlock = size_t(kRate / kPeakRate) * 2;
    for (auto& t : tracks_)
        for (size_t n = size_t(t.ready.load()) * 2 / kBlock; t.peaks.size() < n;) {
            int peak = 0;
            const int16_t* s = &t.pcm[t.peaks.size() * kBlock];
            for (size_t i = 0; i < kBlock; ++i) peak = std::max(peak, std::abs(int(s[i])));
            t.peaks.push_back(uint8_t(std::min(peak / 128, 255)));
        }
}

namespace {
// The default output, in 48 kHz stereo float.
struct Output {
    com_ptr<IAudioClient> client;
    com_ptr<IAudioRenderClient> render;
    winrt::handle event{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
    UINT32 size = 0;

    Output() {
        com_ptr<IMMDeviceEnumerator> all;
        com_ptr<IMMDevice> dev;
        check(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(all.put())), "audio devices");
        check(all->GetDefaultAudioEndpoint(eRender, eConsole, dev.put()), "audio output");
        check(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, client.put_void()), "audio output");
        WAVEFORMATEX w{WAVE_FORMAT_IEEE_FLOAT, 2, kRate, kRate * 8, 8, 32, 0};
        check(client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                 AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                                     AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                 400'000, 0, &w, nullptr), "audio output");
        check(client->SetEventHandle(event.get()), "audio output");
        check(client->GetBufferSize(&size), "audio output");
        check(client->GetService(IID_PPV_ARGS(render.put())), "audio output");
    }
};
}  // namespace

float Player::level(size_t track, double t) const {
    const Track& k = tracks_[track];
    constexpr double kFall = 40;
    const int64_t at = std::llround(t * kRate), window = int64_t(-kQuiet / kFall * kRate), block = kRate / 100;
    float level = kQuiet;
    for (int64_t from = std::max<int64_t>(0, at - window); from < at; from += block) {
        const int64_t to = std::min(from + block, at);
        float peak = 0;
        for (int64_t i = from; i < std::min<int64_t>(to, k.ready); ++i)
            for (int c = 0; c < 2; ++c) peak = std::max(peak, std::abs(float(k.pcm[size_t(i) * 2 + c]) / 32768.f * k.volume));
        if (peak > 0) level = std::max(level, 20 * std::log10(peak) - float(double(at - to) / kRate * kFall));
    }
    return std::min(level, 0.f);
}

void Player::audioLoop() {
    std::unique_ptr<Output> out;
    for (;;) {
        uint64_t change;
        int64_t written, stop;
        {
            std::unique_lock lock(m_);
            if (!playing_ && out) {
                lock.unlock();
                out.reset();  // reopened on the next play, on whatever is the default then
                lock.lock();
            }
            audio_.wait(lock, [&] { return quit_ || playing_; });
            if (quit_) return;
            change = change_;
            written = std::llround(pos_ * kRate);
            stop = std::llround(stopAt_ * kRate);
        }
        const auto fill = [&](UINT32 n) {
            BYTE* raw = nullptr;
            check(out->render->GetBuffer(n, &raw), "audio buffer");
            auto* d = reinterpret_cast<float*>(raw);
            std::fill(d, d + size_t(n) * 2, 0.f);
            for (auto& t : tracks_) {
                if (t.muted) continue;
                const int64_t end = std::min({t.ready.load(), stop, written + n});
                const float volume = t.volume / 32768.f;
                for (int64_t i = written; i < end; ++i)
                    for (int c = 0; c < 2; ++c) d[(i - written) * 2 + c] += float(t.pcm[size_t(i) * 2 + c]) * volume;
            }
            const float gain = gain_;
            for (size_t i = 0; i < size_t(n) * 2; ++i) d[i] = soften(d[i]) * gain;
            check(out->render->ReleaseBuffer(n, 0), "audio buffer");
            written += n;
        };
        // Without a sound card, or once it is unplugged, the picture plays on by itself.
        try {
            if (out) check(out->client->Stop(), "audio output"), check(out->client->Reset(), "audio output");
            else out = std::make_unique<Output>();
            fill(out->size);
            check(out->client->Start(), "audio output");
        } catch (const std::exception&) {
            out.reset();
        }
        {
            const std::lock_guard lock(m_);
            if (change == change_) clockAt_ = nowSec();
        }
        for (;;) {
            if (out) WaitForSingleObject(out->event.get(), 100);
            else Sleep(10);
            {
                const std::lock_guard lock(m_);
                if (quit_) return;
                if (change != change_) break;
            }
            if (!out) continue;
            try {
                UINT32 waiting = 0;
                check(out->client->GetCurrentPadding(&waiting), "audio output");
                const double at = double(written - waiting) / kRate, t = nowSec();
                if (waiting < out->size) fill(out->size - waiting);
                const std::lock_guard lock(m_);
                // Small steps of the device's buffer aren't drift.
                if (change == change_ && std::abs(at - now()) > 0.02) {
                    pos_ = at;
                    clockAt_ = t;
                }
            } catch (const std::exception&) {
                out.reset();
            }
        }
    }
}

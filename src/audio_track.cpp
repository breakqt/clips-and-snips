#include "audio_track.h"
#include "sleep_watch.h"
#include <algorithm>
#include <avrt.h>
#include <cmath>

// With nothing arriving for this long, the track fills up with silence. Windows
// sends no packets at all while nothing plays, so this is the normal idle state.
static constexpr double kQuiet = 0.25;
static constexpr double kRetry = 1.0;
static constexpr int kAppFails = 3;  // then it isn't just a process that was starting or ending

static std::wstring lower(std::wstring s) {
    CharLowerBuffW(s.data(), DWORD(s.size()));
    return s;
}

// Windows numbers a USB device again in another port: "Mic (2- Yeti)" is "Mic (Yeti)".
static std::wstring plainName(std::wstring s) {
    const size_t open = s.find(L'(');
    if (open == std::wstring::npos) return s;
    size_t i = open + 1;
    while (i < s.size() && iswdigit(s[i])) ++i;
    if (i > open + 1 && s.compare(i, 2, L"- ") == 0) s.erase(open + 1, i + 2 - (open + 1));
    return s;
}

AudioTrack::AudioTrack(AudioSource src, const AudioDevices& devices, int64_t bitrate, Log log, Log notice)
    : src_(std::move(src)), devices_(devices), log_(std::move(log)), notice_(std::move(notice)),
      timeline_([this](const float* s, int n) { addSamples(s, n); }) {
    const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_AAC);
    if (!codec) throw std::runtime_error("no AAC encoder in this FFmpeg build");
    enc_.reset(avcodec_alloc_context3(codec));
    frame_.reset(av_frame_alloc());
    pkt_.reset(av_packet_alloc());
    if (!enc_ || !frame_ || !pkt_) throw std::bad_alloc();
    enc_->sample_rate = AudioTimeline::kRate;
    enc_->sample_fmt = AV_SAMPLE_FMT_FLTP;
    enc_->time_base = {1, AudioTimeline::kRate};
    enc_->bit_rate = bitrate;
    enc_->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    av_channel_layout_default(&enc_->ch_layout, 2);
    ffcheck(avcodec_open2(enc_.get(), codec, nullptr), "open AAC");
    frame_->format = enc_->sample_fmt;
    frame_->nb_samples = enc_->frame_size;
    frame_->sample_rate = enc_->sample_rate;
    ffcheck(av_channel_layout_copy(&frame_->ch_layout, &enc_->ch_layout), "AAC layout");
    ffcheck(av_frame_get_buffer(frame_.get(), 0), "AAC frame");
}

void AudioTrack::keep(int seconds) {
    // Twice the average rate: a save must never make this one drop packets.
    ring_.emplace(size_t(enc_->bit_rate / 8) * size_t(seconds) * 2, int64_t(seconds) * AudioTimeline::kRate);
}

void AudioTrack::start(double t0, Sink sink) {
    lastData_ = t0;
    clock_.start(t0);
    sink_ = std::move(sink);
    thread_ = std::thread([this] { run(); });
}

void AudioTrack::stop(double length) {
    end_ = length;
    clock_.resume(nowSec());  // while paused, the track would never get there
    if (thread_.joinable()) thread_.join();
}

std::string AudioTrack::status() const {
    char buf[160];
    snprintf(buf, sizeof buf, "%s: %s, sync %+.1f ms, %.1f s of silence filled, %d device open(s)", title().c_str(),
             live_ ? "live" : "NO DEVICE", 1000 * error_, silence_.load(), opens_.load());
    return buf;
}

void AudioTrack::run() {
    DWORD task = 0;
    HANDLE mm = nullptr;
    bool ok = false;
    try {
        winrt::init_apartment();
        mm = AvSetMmThreadCharacteristicsW(L"Audio", &task);
        loop();
        ok = true;
    } catch (const winrt::hresult_error& e) {
        log_("AUDIO TRACK STOPPED, " + title() + ": " + winrt::to_string(e.message()));
    } catch (const std::exception& e) {
        log_("AUDIO TRACK STOPPED, " + title() + ": " + e.what());
    }
    in_.reset();
    if (!ok) live_ = false;
    reached_ = INT64_MAX;  // saves must not wait for this track any more
    if (!ok && notice_)
        notice_(title() + " recording stopped after an error. Clips will be missing it until the next recording session. "
                "Details are in ClipsAndSnips.log.");
    if (mm) AvRevertMmThreadCharacteristics(mm);
}

void AudioTrack::loop() {
    seenChanges_ = devices_.changes() - 1;
    SleepWatch clock;
    for (;;) {
        const double now = nowSec(), end = end_;
        if (clock.slept(now, awakeSec())) {  // or it would now encode hours of silence
            slept_ = true;
            break;
        }
        // Windows doesn't promise an error when the captured process ends.
        if (in_ && process_ && WaitForSingleObject(process_.get(), 0) == WAIT_OBJECT_0) {
            closeInput("closed");
            nextOpen_ = now + kRetry;
        }
        const unsigned changes = devices_.changes();
        // A change only matters here if it moves this track to another device;
        // openInput works that out. A failed open is retried on a timer.
        if (changes != seenChanges_ || (!in_ && now >= nextOpen_)) {
            seenChanges_ = changes;
            openInput(now);
        }
        if (in_) {
            const HRESULT hr = in_->read([&](const float* d, int n, const AudioFormat& f, double time, bool exact) {
                const auto at = clock_.at(time);
                if (!at) return;
                lastData_ = nowSec();
                // Estimated times jitter with thread scheduling, so they get more slack.
                timeline_.push(d, n, f, *at, exact ? 0.03 : 0.1);
            });
            if (FAILED(hr)) {
                char why[64];
                snprintf(why, sizeof why, "device lost (0x%08lX)", static_cast<unsigned long>(hr));
                closeInput(why);
                nextOpen_ = 0;
            }
        }
        const double quietUntil = nowSec();
        if (quietUntil - lastData_ > kQuiet) timeline_.padTo(std::min(clock_.elapsed(quietUntil - kQuiet), end));
        error_ = timeline_.error();
        silence_ = timeline_.silence();

        if (double(timeline_.position()) / AudioTimeline::kRate >= end) break;
        if (clock_.elapsed(quietUntil) > end + kQuiet) {
            timeline_.padTo(end);
            break;
        }
        Sleep(10);
    }
    timeline_.restart();
    timeline_.padTo(double(timeline_.position() + enc_->frame_size) / AudioTimeline::kRate);  // fill the last frame
    encode(nullptr);
}

// The device this track should be on right now, or none.
AudioDevice AudioTrack::wanted() {
    if (src_.kind == AudioSource::System) return devices_.defaultDevice(eRender);
    if (src_.kind == AudioSource::DefaultMic) return devices_.defaultDevice(eCapture);
    const auto mics = devices_.microphones();
    if (pinnedId_.empty()) {
        for (const auto& m : mics) {
            if (lower(m.name).find(lower(src_.mic)) == std::wstring::npos) continue;
            pinnedId_ = m.id;
            pinnedName_ = plainName(m.name);
            return m;
        }
        return {};
    }
    // Once chosen, only the same mic will do.
    for (const auto& m : mics)
        if (m.id == pinnedId_) return m;
    for (const auto& m : mics)
        if (plainName(m.name) == pinnedName_) return m;
    return {};
}

void AudioTrack::closeInput(const std::string& why) {
    if (!in_) return;
    in_.reset();
    process_.close();
    openId_.clear();
    live_ = false;
    timeline_.restart();
    log_(title() + ": " + why + ", filling with silence");
}

void AudioTrack::openInput(double now) {
    bool app = false;  // got as far as asking Windows for a single app's sound
    try {
        std::string name;
        if (src_.kind == AudioSource::Game) {
            if (in_) return;  // follows the game itself, whichever device it plays on
            app = true;
            in_ = WasapiInput::process(src_.pid);
            name = "game audio only";
        } else if (src_.kind == AudioSource::Discord) {
            if (in_) return;
            const DWORD pid = src_.find();
            if (!pid) throw std::runtime_error("waiting for Discord");
            process_.attach(OpenProcess(SYNCHRONIZE, FALSE, pid));
            if (!process_) throw std::runtime_error("Discord's process can't be watched");
            app = true;
            in_ = WasapiInput::process(pid);
            name = "process " + std::to_string(pid);
        } else {
            const AudioDevice d = wanted();
            if (in_ && d.id == openId_) return;
            closeInput(d ? "moving to another device" : "device gone");
            if (!d) throw std::runtime_error(src_.kind == AudioSource::NamedMic ? "waiting for the chosen microphone"
                                                                                : "no device connected");
            in_ = WasapiInput::device(d, src_.kind == AudioSource::System);
            openId_ = d.id;
            name = winrt::to_string(d.name);
        }
        timeline_.restart();
        balance_.reset();
        live_ = true;
        appFails_ = 0;
        ++opens_;
        lastProblem_.clear();
        log_(title() + ": " + name);
    } catch (const std::exception& e) {
        in_.reset();
        process_.close();
        live_ = false;
        nextOpen_ = now + kRetry;
        std::string what = e.what();
        if (what.find("80070005") != std::string::npos)
            what += app ? "; Windows refused access to the app" : "; Windows is blocking microphone access, see Settings > Privacy & security > Microphone";
        if (what != lastProblem_) log_(title() + ": silent, " + what);
        lastProblem_ = what;
        // Never the whole PC's sound instead: that would record what was left out on purpose.
        if (app && ++appFails_ == kAppFails && notice_)
            notice_("Windows can't capture the sound of a single app here, so clips will be silent where it is missing. "
                    "This needs Windows 11 or a recent Windows 10. PC sound: System works everywhere.");
    }
}

void AudioTrack::addSamples(const float* s, int frames) {
    const bool mic = src_.kind == AudioSource::DefaultMic || src_.kind == AudioSource::NamedMic;
    while (frames > 0) {
        if (filled_ == 0) ffcheck(av_frame_make_writable(frame_.get()), "AAC frame");
        const int n = std::min(frames, frame_->nb_samples - filled_);
        auto* l = reinterpret_cast<float*>(frame_->data[0]) + filled_;
        auto* r = reinterpret_cast<float*>(frame_->data[1]) + filled_;
        for (int i = 0; i < n; ++i) {
            float a = s[2 * i], b = s[2 * i + 1];
            if (mic) balance_.process(a, b);
            volume_.process(a, b);
            l[i] = a;
            r[i] = b;
        }
        volume_.publish();
        s += 2 * n;
        frames -= n;
        filled_ += n;
        if (filled_ == frame_->nb_samples) {
            frame_->pts = framePts_;
            framePts_ += filled_;
            filled_ = 0;
            encode(frame_.get());
        }
    }
}

void AudioTrack::encode(AVFrame* f) {
    ffcheck(avcodec_send_frame(enc_.get(), f), "encode audio");
    for (;;) {
        const int r = avcodec_receive_packet(enc_.get(), pkt_.get());
        if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) return;
        ffcheck(r, "encode audio");
        pkt_->dts = pkt_->pts;
        if (pkt_->duration <= 0) pkt_->duration = enc_->frame_size;
        const int64_t end = pkt_->pts + pkt_->duration;
        if (ring_) ring_->push({pkt_->data, size_t(pkt_->size), pkt_->pts, pkt_->dts, pkt_->duration, true});
        else if (sink_) sink_(pkt_.get());
        av_packet_unref(pkt_.get());
        reached_ = end;
    }
}

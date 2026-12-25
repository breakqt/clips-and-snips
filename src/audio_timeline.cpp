#include "audio_timeline.h"
#include "ff.h"
#pragma warning(push, 0)
extern "C" {
#include <libswresample/swresample.h>
}
#pragma warning(pop)
#include <algorithm>
#include <cmath>
#include <vector>

static constexpr double kGain = 0.2;         // share of the error removed per second
static constexpr double kMaxSlew = 240;      // frames per second: 0.5%
static constexpr int kAdjustEvery = 4800;    // input frames between corrections

AudioTimeline::~AudioTimeline() { swr_free(&swr_); }

void AudioTimeline::emit(const float* stereo, int frames) {
    if (frames <= 0) return;
    out_(stereo, frames);
    pos_ += frames;
}

void AudioTimeline::silence(int64_t frames) {
    static const float zeros[2 * 1024] = {};
    silent_ += std::max<int64_t>(frames, 0);
    for (; frames > 0; frames -= 1024) emit(zeros, int(std::min<int64_t>(frames, 1024)));
}

void AudioTimeline::open(const AudioFormat& f) {
    AVChannelLayout in{}, out{};
    // Mono is copied to both sides before resampling; FFmpeg's own upmix is 3 dB quieter.
    const int channels = std::max(f.channels, 2);
    if (f.channels < 2 || !f.mask || av_channel_layout_from_mask(&in, f.mask) < 0 || in.nb_channels != channels) {
        av_channel_layout_uninit(&in);
        av_channel_layout_default(&in, channels);
    }
    av_channel_layout_default(&out, 2);
    ffcheck(swr_alloc_set_opts2(&swr_, &out, AV_SAMPLE_FMT_FLT, kRate, &in, AV_SAMPLE_FMT_FLT, f.rate, 0, nullptr),
            "resampler");
    av_opt_set_int(swr_, "flags", SWR_FLAG_RESAMPLE, 0);  // needed even at 48 kHz, to correct drift
    ffcheck(swr_init(swr_), "resampler");
    fmt_ = f;
    error_ = 0;
    untilAdjust_ = 0;
}

// Plays out the few samples still inside the resampler.
void AudioTimeline::close() {
    if (!swr_) return;
    float tail[2 * 1024];
    uint8_t* out = reinterpret_cast<uint8_t*>(tail);
    for (int n; (n = swr_convert(swr_, &out, 1024, nullptr, 0)) > 0;) emit(tail, n);
    swr_free(&swr_);
}

void AudioTimeline::restart() {
    close();
    fresh_ = true;
}

void AudioTimeline::padTo(double time) {
    const int64_t want = std::llround(time * kRate);
    if (want <= pos_) return;
    restart();
    silence(want - pos_);
}

void AudioTimeline::push(const float* data, int frames, const AudioFormat& f, double time, double tolerance) {
    if (frames <= 0) return;
    if (swr_ && !(f == fmt_)) restart();

    const double want = time * kRate;
    double err = double(pos_) + (swr_ ? double(swr_get_delay(swr_, kRate)) : 0) - want;
    int skip = 0;
    if (fresh_ || std::abs(err) > tolerance * kRate) {
        if (err < 0) {
            close();
            silence(std::llround(want) - pos_);
        } else {
            skip = int(std::min<double>(frames, std::ceil(err * f.rate / kRate)));
            if (skip == frames) return;  // entirely before what is already written
        }
        err = error_ = 0;
        fresh_ = false;
    }
    if (!swr_) open(f);
    frames -= skip;

    error_ += (err - error_) * 0.05;
    untilAdjust_ -= frames;
    if (untilAdjust_ <= 0) {
        untilAdjust_ = kAdjustEvery;
        const double slew = std::clamp(-error_ * kGain, -kMaxSlew, kMaxSlew);
        ffcheck(swr_set_compensation(swr_, int(std::lround(slew)), kRate), "drift correction");
    }

    thread_local std::vector<float> in, res;
    const float* src = data ? data + ptrdiff_t(skip) * f.channels : nullptr;
    if (!src) {
        in.assign(size_t(frames) * std::max(f.channels, 2), 0.f);
        src = in.data();
    } else if (f.channels == 1) {
        in.resize(size_t(frames) * 2);
        for (int i = 0; i < frames; ++i) in[size_t(i) * 2] = in[size_t(i) * 2 + 1] = src[i];
        src = in.data();
    }
    const int room = swr_get_out_samples(swr_, frames) + 64;
    res.resize(size_t(room) * 2);
    uint8_t* o = reinterpret_cast<uint8_t*>(res.data());
    const uint8_t* i = reinterpret_cast<const uint8_t*>(src);
    emit(res.data(), ffcheck(swr_convert(swr_, &o, room, &i, frames), "resample"));
}

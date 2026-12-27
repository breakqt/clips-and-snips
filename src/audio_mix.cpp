#include "audio_mix.h"
#include <algorithm>
#include <optional>

static void stopIf(const std::atomic<bool>* cancel) {
    if (cancel && *cancel) throw std::runtime_error("cancelled");
}

static void addTrack(const MixInput& t, int64_t start, std::vector<float> (&sum)[2], const std::atomic<bool>* cancel) {
    const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_AAC);
    if (!codec) throw std::runtime_error("no AAC decoder in this FFmpeg build");
    FfPtr<AVCodecContext> dec(avcodec_alloc_context3(codec));
    FfPtr<AVCodecParameters> par(avcodec_parameters_alloc());
    FfPtr<AVFrame> f(av_frame_alloc());
    if (!dec || !par || !f) throw std::bad_alloc();
    ffcheck(avcodec_parameters_from_context(par.get(), t.codec), "AAC parameters");
    ffcheck(avcodec_parameters_to_context(dec.get(), par.get()), "AAC parameters");
    dec->pkt_timebase = t.codec->time_base;
    ffcheck(avcodec_open2(dec.get(), codec, nullptr), "open AAC decoder");
    const auto receive = [&] {
        for (;;) {
            const int r = avcodec_receive_frame(dec.get(), f.get());
            if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) return;
            ffcheck(r, "decode audio");
            if (f->format != AV_SAMPLE_FMT_FLTP || f->ch_layout.nb_channels != 2) throw std::runtime_error("unexpected audio format");
            for (int c = 0; c < 2; ++c) {
                const auto* s = reinterpret_cast<const float*>(f->data[c]);
                for (int i = 0; i < f->nb_samples; ++i) {
                    const int64_t at = f->pts - start + i;
                    if (at >= 0 && at < int64_t(sum[c].size())) sum[c][size_t(at)] += s[i] * t.gain;
                }
            }
        }
    };
    for (const auto& p : t.packets) {
        stopIf(cancel);
        ffcheck(avcodec_send_packet(dec.get(), p.get()), "decode audio");
        receive();
    }
    ffcheck(avcodec_send_packet(dec.get(), nullptr), "decode audio");
    receive();
}

// Integrated loudness by ITU-R BS.1770, of 48 kHz stereo. Nothing if it is all silence or under 400 ms.
static std::optional<double> loudness(const std::vector<float> (&sum)[2]) {
    struct Biquad {
        double b0, b1, b2, a1, a2, z1 = 0, z2 = 0;
        double operator()(double x) {
            const double y = b0 * x + z1;
            z1 = b1 * x - a1 * y + z2;
            z2 = b2 * x - a2 * y;
            return y;
        }
    };
    constexpr size_t kStep = 4800;  // 100 ms: blocks of 400 ms overlap by 75%
    std::vector<double> steps(sum[0].size() / kStep);
    for (const auto& s : sum) {
        Biquad shelf{1.53512485958697, -2.69169618940638, 1.19839281085285, -1.69065929318241, 0.73248077421585};
        Biquad highPass{1, -2, 1, -1.99004745483398, 0.99007225036621};
        for (size_t i = 0; i < steps.size() * kStep; ++i) {
            const double y = highPass(shelf(s[i]));
            steps[i / kStep] += y * y / kStep;
        }
    }
    std::vector<double> blocks;
    for (size_t i = 3; i < steps.size(); ++i) blocks.push_back((steps[i - 3] + steps[i - 2] + steps[i - 1] + steps[i]) / 4);
    const auto meanAbove = [&](double gate) {
        double total = 0;
        size_t n = 0;
        for (const double b : blocks)
            if (b > gate) total += b, ++n;
        return n ? total / double(n) : 0;
    };
    const double silence = std::pow(10, (-70 + 0.691) / 10);
    const double heard = meanAbove(silence);
    if (heard <= 0) return {};
    return -0.691 + 10 * std::log10(meanAbove(std::max(silence, heard / 10)));  // 10 dB below what is heard
}

MixedAudio mixAudio(const std::vector<MixInput>& in, int64_t bitrate, const std::atomic<bool>* cancel, bool normalize) {
    MixedAudio out;
    int64_t start = INT64_MAX, end = INT64_MIN;
    const AVCodecContext* best = nullptr;
    for (const auto& t : in) {
        if (!best || t.codec->bit_rate > best->bit_rate) best = t.codec;
        for (const auto& p : t.packets) {
            start = std::min(start, p->pts);
            end = std::max(end, p->pts + p->duration);
        }
    }
    if (!best) return out;

    out.codec.reset(avcodec_alloc_context3(best->codec));
    if (!out.codec) throw std::bad_alloc();
    AVCodecContext* enc = out.codec.get();
    enc->sample_rate = best->sample_rate;
    enc->sample_fmt = best->sample_fmt;
    enc->time_base = best->time_base;
    enc->bit_rate = bitrate ? bitrate : best->bit_rate;
    enc->flags = best->flags;
    ffcheck(av_channel_layout_copy(&enc->ch_layout, &best->ch_layout), "AAC layout");
    ffcheck(avcodec_open2(enc, best->codec, nullptr), "open AAC");
    if (start >= end) return out;

    std::vector<float> sum[2];
    for (auto& s : sum) s.resize(size_t(end - start));
    for (const auto& t : in) addTrack(t, start, sum, cancel);
    if (normalize) {
        if (const auto lufs = loudness(sum)) {
            const float gain = float(std::pow(10, std::min(-16 - *lufs, 12.0) / 20));
            for (auto& s : sum)
                for (float& x : s) x *= gain;
        }
    }

    FfPtr<AVPacket> pkt(av_packet_alloc());
    if (!pkt) throw std::bad_alloc();
    const auto receive = [&] {
        for (;;) {
            const int r = avcodec_receive_packet(enc, pkt.get());
            if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) return;
            ffcheck(r, "encode audio");
            pkt->dts = pkt->pts;
            if (pkt->duration <= 0) pkt->duration = enc->frame_size;
            // The encoder's lead-in and tail reach past what the other tracks cover.
            if (pkt->pts >= start && pkt->pts < end) {
                out.packets.emplace_back(av_packet_clone(pkt.get()));
                if (!out.packets.back()) throw std::bad_alloc();
            }
            av_packet_unref(pkt.get());
        }
    };
    const int size = enc->frame_size;
    // One frame of silence past the end, so the last real packet comes out whole.
    for (int64_t at = 0; at < end - start + size; at += size) {
        stopIf(cancel);
        FfPtr<AVFrame> f(av_frame_alloc());
        if (!f) throw std::bad_alloc();
        f->format = enc->sample_fmt;
        f->nb_samples = size;
        f->sample_rate = enc->sample_rate;
        ffcheck(av_channel_layout_copy(&f->ch_layout, &enc->ch_layout), "AAC layout");
        ffcheck(av_frame_get_buffer(f.get(), 0), "AAC frame");
        f->pts = start + at;
        for (int c = 0; c < 2; ++c) {
            auto* d = reinterpret_cast<float*>(f->data[c]);
            for (int i = 0; i < size; ++i) d[i] = at + i < end - start ? soften(sum[c][size_t(at + i)]) : 0.f;
        }
        ffcheck(avcodec_send_frame(enc, f.get()), "encode audio");
        receive();
    }
    ffcheck(avcodec_send_frame(enc, nullptr), "encode audio");
    receive();
    return out;
}

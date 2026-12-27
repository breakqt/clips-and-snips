#include "exporter.h"
#include "audio_mix.h"
#include "media_file.h"
#include "muxer.h"
#include "text.h"
#include <algorithm>

namespace fs = std::filesystem;

// Stands in for the encoder the stream came from; it is never opened.
static FfPtr<AVCodecContext> describe(const AVStream* s) {
    FfPtr<AVCodecContext> c(avcodec_alloc_context3(avcodec_find_encoder(s->codecpar->codec_id)));
    if (!c) throw std::bad_alloc();
    ffcheck(avcodec_parameters_to_context(c.get(), s->codecpar), "stream parameters");
    c->time_base = s->time_base;
    c->framerate = s->avg_frame_rate;
    c->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    if (s->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) c->time_base = {1, s->codecpar->sample_rate};
    return c;
}

std::vector<int> wantedAudio(const MediaFile& clip, const std::vector<bool>& muted) {
    std::vector<int> out;
    for (size_t i = 0; i < clip.audio().size(); ++i)
        if (i >= muted.size() || !muted[i]) out.push_back(clip.audio()[i].stream);
    return out;
}

bool volumeChanged(const TrimJob& job, const MediaFile& clip) {
    for (size_t i = 0; i < std::min(job.volume.size(), clip.audio().size()); ++i)
        if (job.volume[i] != 1 && (i >= job.muted.size() || !job.muted[i])) return true;
    return false;
}

std::vector<MixInput> ExportAudio::copies() const {
    std::vector<MixInput> out;
    for (const auto& t : tracks) {
        const AVCodecContext* c = t.in.codec;
        if (c->codec_id != AV_CODEC_ID_AAC || c->sample_rate != 48000 || c->ch_layout.nb_channels != 2)
            throw std::runtime_error(tracks.size() == 1 ? "the volume of this audio track can't be changed; set it to 100%"
                                                        : "these audio tracks can't be mixed; mute all but one");
        out.push_back({c, {}, t.in.gain});
        for (const auto& p : t.in.packets) {
            out.back().packets.emplace_back(av_packet_clone(p.get()));
            if (!out.back().packets.back()) throw std::bad_alloc();
        }
    }
    return out;
}

ExportAudio loadAudio(MediaFile& clip, const std::vector<int>& streams, double start, double end, const std::vector<float>& volume,
                      const std::atomic<bool>* cancel) {
    ExportAudio out;
    for (const int s : streams) {
        out.codecs.push_back(describe(clip.stream(s)));
        std::string title = kMixTitle;
        float gain = 1;
        for (size_t i = 0; i < clip.audio().size(); ++i)
            if (clip.audio()[i].stream == s) {
                title = clip.audio()[i].title;
                if (i < volume.size()) gain = volume[i];
            }
        out.tracks.push_back({{out.codecs.back().get(), {}, gain}, title});
    }
    if (streams.empty()) return out;
    clip.select(streams);
    // A little early: a decoder needs the packet before the first one it should get right.
    clip.seek(streams[0], std::max(0.0, start - 0.05));
    FfPtr<AVPacket> a(av_packet_alloc());
    if (!a) throw std::bad_alloc();
    while (clip.read(a.get())) {
        if (cancel && *cancel) throw std::runtime_error("cancelled");
        const size_t i = size_t(std::find(streams.begin(), streams.end(), a->stream_index) - streams.begin());
        const AVRational tb = clip.stream(a->stream_index)->time_base;
        const double at = double(a->pts) * av_q2d(tb);
        if (at >= end + 1) break;  // tracks are interleaved, but not to the packet
        if (at < end && at > start - 0.05) {
            auto& in = out.tracks[i].in;
            av_packet_rescale_ts(a.get(), tb, in.codec->time_base);
            in.packets.emplace_back(av_packet_clone(a.get()));
            if (!in.packets.back()) throw std::bad_alloc();
        }
        av_packet_unref(a.get());
    }
    return out;
}

TrimResult exportTrim(const TrimJob& job, std::atomic<float>& progress, const std::atomic<bool>& cancel) {
    MediaFile src(job.from), sound(job.from);
    const std::vector<int> wanted = wantedAudio(src, job.muted);
    const bool several = wanted.size() > 1, louder = volumeChanged(job, src);  // or quieter
    const bool readyMix = several && !louder && src.mix() >= 0 && wanted.size() == src.audio().size();

    FfPtr<AVPacket> pkt(av_packet_alloc());
    if (!pkt) throw std::bad_alloc();
    const int v = src.video()->index;
    const double vtb = av_q2d(src.video()->time_base);
    src.select({v});
    src.seek(v, snapToKeyframe(src.keyframes(), job.in));
    bool more = src.read(pkt.get());
    while (more && !(pkt->flags & AV_PKT_FLAG_KEY)) {
        av_packet_unref(pkt.get());
        more = src.read(pkt.get());
    }
    if (!more) throw std::runtime_error("nothing to export there");
    const int64_t first = pkt->pts;
    const double start = double(first) * vtb;
    if (job.out <= start) throw std::runtime_error("the end is before the start");

    // Audio first: a mix needs all of it, and without the video it is little to read.
    std::vector<int> streams = wanted;
    if (readyMix) streams.insert(streams.begin(), src.mix());
    if (readyMix && !job.separate) streams.resize(1);
    ExportAudio audio = loadAudio(sound, streams, start, job.out, job.volume, &cancel);
    auto& codecs = audio.codecs;
    auto& tracks = audio.tracks;
    if ((several && !readyMix) || louder) {
        const std::vector<MixInput> in = audio.copies();
        // Not the inputs' own bitrate: a file only tells the average, next to nothing for a mostly
        // silent track, and far above 192 kbps FFmpeg's AAC encoder can hang.
        MixedAudio mix = mixAudio(in, 192'000, &cancel);
        codecs.push_back(std::move(mix.codec));
        const std::string title = several ? kMixTitle : tracks[0].title;
        if (!job.separate || !several) tracks.clear();
        tracks.insert(tracks.begin(), ExportTrack{{codecs.back().get(), std::move(mix.packets)}, title});
    }

    // Written under a temporary name, so a file called .mp4 is always complete.
    fs::path part = job.to;
    part += L".part";
    int64_t end = first;
    try {
        const FfPtr<AVCodecContext> video = describe(src.video());
        std::vector<AudioStreamInfo> info;
        for (const auto& t : tracks) info.push_back({t.in.codec, t.title});
        Muxer mux(utf8(part.native()), video.get(), info);
        const auto writeAudio = [&](double until) {
            for (size_t i = 0; i < tracks.size(); ++i) {
                ExportTrack& t = tracks[i];
                const AVRational tb = t.in.codec->time_base;
                const int64_t zero = av_rescale_q(first, src.video()->time_base, tb);
                for (; t.next < t.in.packets.size(); ++t.next) {
                    AVPacket* p = t.in.packets[t.next].get();
                    if (double(p->pts) * av_q2d(tb) > until) break;
                    if (p->pts < zero) continue;
                    p->pts -= zero;
                    p->dts = p->pts;
                    mux.write(p, i + 1);
                }
            }
        };
        for (; more && double(pkt->dts) * vtb < job.out - 0.001; more = src.read(pkt.get())) {
            if (cancel) throw std::runtime_error("cancelled");
            const double at = double(pkt->dts) * vtb;
            writeAudio(at);
            end = std::max(end, pkt->pts + pkt->duration);
            pkt->pts -= first;
            pkt->dts -= first;
            mux.write(pkt.get(), 0);
            av_packet_unref(pkt.get());
            progress = float((at - start) / (job.out - start));
        }
        writeAudio(job.out);
        mux.finish();
        fs::rename(part, job.to);
    } catch (...) {
        std::error_code ignored;
        fs::remove(part, ignored);
        throw;
    }
    progress = 1;
    return {start, double(end - first) * vtb, int64_t(fs::file_size(job.to))};
}

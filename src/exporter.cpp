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

namespace {
struct Track {
    MixInput in;
    std::string title;
    size_t next = 0;
};
}  // namespace

TrimResult exportTrim(const TrimJob& job, std::atomic<float>& progress) {
    MediaFile src(job.from), sound(job.from);
    std::vector<int> wanted;
    for (size_t i = 0; i < src.audio().size(); ++i)
        if (i >= job.muted.size() || !job.muted[i]) wanted.push_back(src.audio()[i].stream);
    const bool several = wanted.size() > 1;
    const bool readyMix = several && src.mix() >= 0 && wanted.size() == src.audio().size();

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
    std::vector<FfPtr<AVCodecContext>> codecs;
    std::vector<Track> tracks;
    for (const int s : streams) {
        codecs.push_back(describe(sound.stream(s)));
        std::string title = kMixTitle;
        for (const auto& a : sound.audio())
            if (a.stream == s) title = a.title;
        tracks.push_back({{codecs.back().get(), {}}, title});
    }
    if (!streams.empty()) {
        sound.select(streams);
        // A little early: a decoder needs the packet before the first one it should get right.
        sound.seek(streams[0], std::max(0.0, start - 0.05));
        FfPtr<AVPacket> a(av_packet_alloc());
        if (!a) throw std::bad_alloc();
        while (sound.read(a.get())) {
            const size_t i = size_t(std::find(streams.begin(), streams.end(), a->stream_index) - streams.begin());
            const double at = double(a->pts) * av_q2d(sound.stream(a->stream_index)->time_base);
            if (at >= job.out + 1) break;  // tracks are interleaved, but not to the packet
            if (at < job.out && at > start - 0.05) {
                av_packet_rescale_ts(a.get(), sound.stream(a->stream_index)->time_base, tracks[i].in.codec->time_base);
                tracks[i].in.packets.emplace_back(av_packet_clone(a.get()));
                if (!tracks[i].in.packets.back()) throw std::bad_alloc();
            }
            av_packet_unref(a.get());
        }
    }
    if (several && !readyMix) {
        std::vector<MixInput> in;
        for (auto& t : tracks) {
            const AVCodecContext* c = t.in.codec;
            if (c->codec_id != AV_CODEC_ID_AAC || c->sample_rate != 48000 || c->ch_layout.nb_channels != 2)
                throw std::runtime_error("these audio tracks can't be mixed; mute all but one");
            in.push_back({c, {}});
            for (const auto& p : t.in.packets) in.back().packets.emplace_back(av_packet_clone(p.get()));
        }
        // The mix takes the highest bitrate of its inputs. A file only tells the average,
        // which is next to nothing for a mostly silent track.
        codecs[0]->bit_rate = std::max<int64_t>(codecs[0]->bit_rate, 192'000);
        MixedAudio mix = mixAudio(in);
        codecs.push_back(std::move(mix.codec));
        if (!job.separate) tracks.clear();
        tracks.insert(tracks.begin(), Track{{codecs.back().get(), std::move(mix.packets)}, kMixTitle});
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
                Track& t = tracks[i];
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

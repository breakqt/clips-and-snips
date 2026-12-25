#include "clip_saver.h"
#include "muxer.h"

static std::string utf8(const std::filesystem::path& p) { return winrt::to_string(p.native()); }

void ClipSaver::release() {
    ring_.endRead();
    for (auto& a : audio_) a->ring().endRead();
}

void ClipSaver::start(std::function<std::filesystem::path()> name, int64_t end) {
    wait();
    // Pinned here, not on the new thread, so the clip ends at the hotkey.
    int64_t first = 0;
    if (!ring_.beginRead(end - window_, end, &first)) {
        log_("nothing buffered yet, no clip saved");
        if (done_) done_({});
        return;
    }
    // The audio covers exactly what the video does, including its extra
    // stretch back to a keyframe. A track with nothing there stays empty.
    for (auto& a : audio_) {
        const AVRational tb = a->codec()->time_base;
        a->ring().beginRead(av_rescale_q(first, video_->time_base, tb), av_rescale_q(end, video_->time_base, tb));
    }
    busy_ = true;
    try {
        thread_ = std::thread([this, first, name = std::move(name)] {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            bool ok = false;
            std::filesystem::path file;
            try {
                file = name();
                save(file, first);
                ++saved_;
                ok = true;
            } catch (const std::exception& e) {
                log_(std::string("SAVE FAILED: ") + e.what());
            }
            release();
            if (done_) done_(ok ? file : std::filesystem::path());
            busy_ = false;
        });
    } catch (...) {
        release();
        busy_ = false;
        throw;
    }
}

std::vector<MixInput> ClipSaver::copyAudio() {
    std::vector<MixInput> out;
    for (auto& a : audio_) {
        MixInput t{a->codec(), {}};
        for (PacketView v; a->ring().next(v);) {
            FfPtr<AVPacket> p(av_packet_alloc());
            if (!p) throw std::bad_alloc();
            ffcheck(av_new_packet(p.get(), int(v.size)), "audio packet");
            memcpy(p->data, v.data, v.size);
            p->pts = v.pts;
            p->dts = v.dts;
            p->duration = v.duration;
            t.packets.push_back(std::move(p));
        }
        out.push_back(std::move(t));
    }
    return out;
}

void ClipSaver::save(const std::filesystem::path& file, int64_t first) {
    const double began = nowSec();
    // Written under a temporary name, so a file called .mp4 is always complete.
    std::filesystem::path part = file;
    part += L".part";
    int64_t end = first, bytes = 0;
    try {
        struct Input {
            std::function<bool(PacketView&)> next;
            AVRational tb;
            int64_t offset;
            PacketView v;
            bool more;
        };
        std::vector<Input> in{{[this](PacketView& v) { return ring_.next(v); }, video_->time_base, first, {}, false}};
        std::vector<AudioStreamInfo> info;
        const auto addTrack = [&](const AVCodecContext* c, const std::vector<FfPtr<AVPacket>>& packets, const std::string& title) {
            in.push_back({[&packets, n = size_t(0)](PacketView& v) mutable {
                              if (n == packets.size()) return false;
                              const AVPacket& p = *packets[n++];
                              v = {p.data, size_t(p.size), p.pts, p.dts, p.duration, true};
                              return true;
                          },
                          c->time_base, av_rescale_q(first, video_->time_base, c->time_base), {}, false});
            info.push_back({c, title});
        };
        const std::vector<MixInput> tracks = copyAudio();
        // Most players and chat apps play only the first track, so with a game and
        // a mic that one holds both. The separate ones follow, for editing.
        MixedAudio mix;
        if (tracks.size() > 1) {
            try {
                mix = mixAudio(tracks);
                addTrack(mix.codec.get(), mix.packets, "Game + microphone");
            } catch (const std::exception& e) {
                log_(std::string("WARNING: this clip has only separate audio tracks: ") + e.what());
            }
        }
        for (size_t i = 0; i < tracks.size(); ++i) addTrack(tracks[i].codec, tracks[i].packets, audio_[i]->title());
        Muxer mux(utf8(part), video_, info);
        FfPtr<AVPacket> pkt(av_packet_alloc());
        if (!pkt) throw std::bad_alloc();
        for (auto& i : in) i.more = i.next(i.v);
        for (;;) {
            // Oldest packet first, whichever track it is on.
            size_t s = in.size();
            for (size_t i = 0; i < in.size(); ++i)
                if (in[i].more && (s == in.size() || av_compare_ts(in[i].v.dts - in[i].offset, in[i].tb,
                                                                   in[s].v.dts - in[s].offset, in[s].tb) < 0))
                    s = i;
            if (s == in.size()) break;
            Input& i = in[s];
            pkt->data = const_cast<uint8_t*>(i.v.data);  // the muxer makes its own copy
            pkt->size = int(i.v.size);
            pkt->pts = i.v.pts - i.offset;
            pkt->dts = i.v.dts - i.offset;
            pkt->duration = i.v.duration;
            pkt->flags = i.v.key ? AV_PKT_FLAG_KEY : 0;
            mux.write(pkt.get(), s);
            if (s == 0) end = i.v.pts + i.v.duration;
            bytes += int64_t(i.v.size);
            i.more = i.next(i.v);
        }
        mux.finish();
        std::filesystem::rename(part, file);
    } catch (...) {
        std::error_code ignored;
        std::filesystem::remove(part, ignored);
        throw;
    }
    char buf[96];
    snprintf(buf, sizeof buf, "saved %.1f s, %.0f MB in %.1f s: ", double(end - first) * av_q2d(video_->time_base),
             double(bytes) / 1e6, nowSec() - began);
    log_(buf + utf8(file));
}

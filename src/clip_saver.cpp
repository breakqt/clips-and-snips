#include "clip_saver.h"
#include "muxer.h"

static std::string utf8(const std::filesystem::path& p) { return winrt::to_string(p.native()); }

void ClipSaver::start(std::filesystem::path file) {
    wait();
    // Pinned here, not on the new thread, so the clip ends at the hotkey.
    if (!ring_.beginRead()) {
        log_("nothing buffered yet, no clip saved");
        return;
    }
    busy_ = true;
    try {
        thread_ = std::thread([this, file = std::move(file)] {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            try {
                save(file);
                ++saved_;
            } catch (const std::exception& e) {
                log_(std::string("SAVE FAILED: ") + e.what());
            }
            ring_.endRead();
            busy_ = false;
        });
    } catch (...) {
        ring_.endRead();
        busy_ = false;
        throw;
    }
}

void ClipSaver::save(const std::filesystem::path& file) {
    const double began = nowSec();
    // Written under a temporary name, so a file called .mp4 is always complete.
    std::filesystem::path part = file;
    part += L".part";
    int64_t first = 0, end = 0, bytes = 0;
    try {
        Muxer mux(utf8(part), video_);
        FfPtr<AVPacket> pkt(av_packet_alloc());
        if (!pkt) throw std::bad_alloc();
        PacketView v;
        for (bool any = false; ring_.next(v); any = true) {
            if (!any) first = v.dts;
            pkt->data = const_cast<uint8_t*>(v.data);  // the muxer makes its own copy
            pkt->size = int(v.size);
            pkt->pts = v.pts - first;
            pkt->dts = v.dts - first;
            pkt->duration = v.duration;
            pkt->flags = v.key ? AV_PKT_FLAG_KEY : 0;
            mux.write(pkt.get());
            end = v.pts + v.duration;
            bytes += int64_t(v.size);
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

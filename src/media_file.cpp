#include "media_file.h"
#include "audio_mix.h"
#include "text.h"
#include <algorithm>
#include <cmath>

MediaFile::MediaFile(const std::filesystem::path& file) {
    AVFormatContext* f = nullptr;
    ffcheck(avformat_open_input(&f, utf8(file.native()).c_str(), nullptr, nullptr), "open clip");
    fmt_.reset(f);
    ffcheck(avformat_find_stream_info(f, nullptr), "read clip");
    video_ = ffcheck(av_find_best_stream(f, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0), "no video in this clip");
    for (unsigned i = 0; i < f->nb_streams; ++i) {
        const AVStream* s = f->streams[i];
        if (s->codecpar->codec_type != AVMEDIA_TYPE_AUDIO) continue;
        const AVDictionaryEntry* e = av_dict_get(s->metadata, "name", nullptr, 0);
        if (!e) e = av_dict_get(s->metadata, "title", nullptr, 0);
        if (!e) e = av_dict_get(s->metadata, "handler_name", nullptr, 0);
        audio_.push_back({int(i), e ? e->value : "Audio " + std::to_string(audio_.size() + 1)});
    }
    if (audio_.size() > 1 && audio_[0].title == kMixTitle) {
        mix_ = audio_[0].stream;
        audio_.erase(audio_.begin());
    }
    const AVStream* v = video();
    if (v->duration > 0) duration_ = double(v->duration) * av_q2d(v->time_base);
    else if (f->duration > 0) duration_ = double(f->duration) / AV_TIME_BASE;
    if (v->avg_frame_rate.num > 0 && v->avg_frame_rate.den > 0) frameTime_ = 1 / av_q2d(v->avg_frame_rate);
}

int MediaFile::frameRate() const {
    AVStream* v = video();
    std::vector<int64_t> steps;
    for (int i = 1, n = avformat_index_get_entries_count(v); i < n; ++i)
        steps.push_back(avformat_index_get_entry(v, i)->timestamp - avformat_index_get_entry(v, i - 1)->timestamp);
    double t = frameTime_;
    if (!steps.empty()) {
        const auto mid = steps.begin() + ptrdiff_t(steps.size() / 2);
        std::nth_element(steps.begin(), mid, steps.end());
        if (*mid > 0) t = double(*mid) * av_q2d(v->time_base);
    }
    return std::max(1, int(std::lround(1 / t)));
}

int64_t MediaFile::videoRate(double from, double to) const {
    AVStream* v = video();
    const double tb = av_q2d(v->time_base);
    int64_t bytes = 0;
    for (int i = 0, n = avformat_index_get_entries_count(v); i < n; ++i) {
        const AVIndexEntry* e = avformat_index_get_entry(v, i);
        const double at = double(e->timestamp) * tb;
        if (at >= from && at < to) bytes += e->size;
    }
    const double scale = v->codecpar->codec_id == AV_CODEC_ID_AV1 ? 1 / kAv1Rate : 1;
    return to > from ? int64_t(double(bytes) * 8 * scale / (to - from)) : 0;
}

std::vector<double> MediaFile::keyframes() const {
    std::vector<double> out;
    AVStream* v = video();
    for (int i = 0, n = avformat_index_get_entries_count(v); i < n; ++i) {
        const AVIndexEntry* e = avformat_index_get_entry(v, i);
        if (e->flags & AVINDEX_KEYFRAME) out.push_back(double(e->timestamp) * av_q2d(v->time_base));
    }
    return out;
}

void MediaFile::select(const std::vector<int>& streams) {
    for (unsigned i = 0; i < fmt_->nb_streams; ++i)
        fmt_->streams[i]->discard =
            std::find(streams.begin(), streams.end(), int(i)) != streams.end() ? AVDISCARD_DEFAULT : AVDISCARD_ALL;
}

void MediaFile::seek(int stream, double t) {
    const int64_t ts = std::llround(t / av_q2d(fmt_->streams[stream]->time_base));
    ffcheck(av_seek_frame(fmt_.get(), stream, ts, AVSEEK_FLAG_BACKWARD), "seek");
}

bool MediaFile::read(AVPacket* pkt) {
    for (;;) {
        const int r = av_read_frame(fmt_.get(), pkt);
        if (r == AVERROR_EOF) return false;
        ffcheck(r, "read clip");
        // Packets buffered while opening come out whatever is selected.
        if (fmt_->streams[pkt->stream_index]->discard != AVDISCARD_ALL) return true;
        av_packet_unref(pkt);
    }
}

double snapToKeyframe(const std::vector<double>& keyframes, double t) {
    const auto after = std::upper_bound(keyframes.begin(), keyframes.end(), t + 0.001);
    return after == keyframes.begin() ? 0 : *std::prev(after);
}

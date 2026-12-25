#include "muxer.h"

AVStream* Muxer::addStream(const AVCodecContext* c) {
    AVStream* s = avformat_new_stream(fmt_, nullptr);
    if (!s) throw std::bad_alloc();
    ffcheck(avcodec_parameters_from_context(s->codecpar, c), "stream parameters");
    s->time_base = c->time_base;
    srcTb_.push_back(c->time_base);
    return s;
}

Muxer::Muxer(const std::string& path, const AVCodecContext* video, const std::vector<AudioStreamInfo>& audio, bool fastStart) {
    try {
        ffcheck(avformat_alloc_output_context2(&fmt_, nullptr, "mp4", path.c_str()), "MP4");
        AVStream* v = addStream(video);
        if (video->codec_id == AV_CODEC_ID_HEVC) v->codecpar->codec_tag = MKTAG('h', 'v', 'c', '1');
        v->time_base = {1, 90000};
        v->avg_frame_rate = video->framerate;
        v->disposition = AV_DISPOSITION_DEFAULT;
        for (const auto& a : audio) {
            AVStream* s = addStream(a.codec);
            // Players play the default track only, so that is the mix, or else the game's.
            if (s->index == 1) s->disposition = AV_DISPOSITION_DEFAULT;
            av_dict_set(&s->metadata, "handler_name", a.title.c_str(), 0);
            av_dict_set(&s->metadata, "title", a.title.c_str(), 0);
        }
        ffcheck(avio_open(&fmt_->pb, path.c_str(), AVIO_FLAG_WRITE), "open output file");
        AVDictionary* o = nullptr;
        if (fastStart) av_dict_set(&o, "movflags", "+faststart", 0);
        const int r = avformat_write_header(fmt_, &o);
        av_dict_free(&o);
        ffcheck(r, "write header");
        open_ = true;
    } catch (...) {
        if (fmt_) avio_closep(&fmt_->pb);
        avformat_free_context(fmt_);
        throw;
    }
}

void Muxer::write(const AVPacket* pkt, size_t stream) {
    FfPtr<AVPacket> p(av_packet_clone(pkt));
    if (!p) throw std::bad_alloc();
    std::lock_guard lock(m_);
    av_packet_rescale_ts(p.get(), srcTb_.at(stream), fmt_->streams[stream]->time_base);
    p->stream_index = int(stream);
    ffcheck(av_interleaved_write_frame(fmt_, p.get()), "write packet");
}

void Muxer::finish() {
    if (!open_) return;
    open_ = false;
    ffcheck(av_write_trailer(fmt_), "finish file");
    ffcheck(avio_closep(&fmt_->pb), "close file");
}

Muxer::~Muxer() {
    try { finish(); } catch (const std::exception&) {}
    if (fmt_) avio_closep(&fmt_->pb);
    avformat_free_context(fmt_);
}

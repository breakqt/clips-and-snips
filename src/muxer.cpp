#include "muxer.h"

Muxer::Muxer(const std::string& path, const AVCodecContext* video) : srcTb_(video->time_base) {
    try {
        ffcheck(avformat_alloc_output_context2(&fmt_, nullptr, "mp4", path.c_str()), "MP4");
        stream_ = avformat_new_stream(fmt_, nullptr);
        if (!stream_) throw std::bad_alloc();
        ffcheck(avcodec_parameters_from_context(stream_->codecpar, video), "stream parameters");
        if (video->codec_id == AV_CODEC_ID_HEVC) stream_->codecpar->codec_tag = MKTAG('h', 'v', 'c', '1');
        stream_->time_base = {1, 90000};
        stream_->avg_frame_rate = video->framerate;
        ffcheck(avio_open(&fmt_->pb, path.c_str(), AVIO_FLAG_WRITE), "open output file");
        ffcheck(avformat_write_header(fmt_, nullptr), "write header");
        open_ = true;
    } catch (...) {
        if (fmt_) avio_closep(&fmt_->pb);
        avformat_free_context(fmt_);
        throw;
    }
}

void Muxer::write(const AVPacket* pkt) {
    FfPtr<AVPacket> p(av_packet_clone(pkt));
    if (!p) throw std::bad_alloc();
    av_packet_rescale_ts(p.get(), srcTb_, stream_->time_base);
    p->stream_index = stream_->index;
    ffcheck(av_interleaved_write_frame(fmt_, p.get()), "write video");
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

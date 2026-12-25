#pragma once
#include "ff.h"
#include <mutex>
#include <vector>

struct AudioStreamInfo {
    const AVCodecContext* codec;
    std::string title;
};

// Stream 0 is the video, 1 and up are the audio tracks. Any thread may write.
class Muxer {
public:
    Muxer(const std::string& utf8Path, const AVCodecContext* video, const std::vector<AudioStreamInfo>& audio,
          bool fastStart = false);  // the index goes first, so a web player can start before it has the whole file
    ~Muxer();
    void write(const AVPacket* pkt, size_t stream);
    void finish();

private:
    AVStream* addStream(const AVCodecContext* c);

    std::mutex m_;
    AVFormatContext* fmt_ = nullptr;
    std::vector<AVRational> srcTb_;
    bool open_ = false;
};

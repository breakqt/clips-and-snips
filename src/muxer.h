#pragma once
#include "ff.h"

class Muxer {
public:
    Muxer(const std::string& utf8Path, const AVCodecContext* video);
    ~Muxer();
    void write(const AVPacket* pkt);
    void finish();

private:
    AVFormatContext* fmt_ = nullptr;
    AVStream* stream_ = nullptr;
    AVRational srcTb_;
    bool open_ = false;
};

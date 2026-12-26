#pragma once
#include "ff.h"
#include <filesystem>
#include <vector>

struct ClipAudio {
    int stream = 0;
    std::string title;
};

// A clip opened for reading. Times are in seconds from its start.
class MediaFile {
public:
    explicit MediaFile(const std::filesystem::path& file);

    AVStream* video() const { return fmt_->streams[video_]; }
    AVStream* stream(int i) const { return fmt_->streams[i]; }
    double duration() const { return duration_; }
    double frameTime() const { return frameTime_; }
    int frameRate() const;  // the nominal one: frames missing from the clip don't lower it

    // The separate tracks. A ready-made mix of them in front is left out.
    const std::vector<ClipAudio>& audio() const { return audio_; }
    int mix() const { return mix_; }  // stream of that mix, or -1

    std::vector<double> keyframes() const;
    int64_t videoRate(double from, double to) const;  // bits a second in that part, as H.264 would need: AV1 is scaled up

    void select(const std::vector<int>& streams);  // read() skips all others
    void seek(int stream, double t);               // to the keyframe at or before t
    bool read(AVPacket* pkt);                      // false at the end

private:
    struct Close {
        void operator()(AVFormatContext* p) const { avformat_close_input(&p); }
    };
    std::unique_ptr<AVFormatContext, Close> fmt_;
    int video_ = 0, mix_ = -1;
    std::vector<ClipAudio> audio_;
    double duration_ = 0, frameTime_ = 1.0 / 60;
};

// Where a trim that should start at t really starts: the last keyframe up to there.
double snapToKeyframe(const std::vector<double>& keyframes, double t);

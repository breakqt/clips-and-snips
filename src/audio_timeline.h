#pragma once
#include <cstdint>
#include <functional>

struct SwrContext;

struct AudioFormat {
    int rate = 48000, channels = 2;
    uint32_t mask = 0;  // WAVEFORMATEXTENSIBLE speaker mask, 0 = unknown
    bool operator==(const AudioFormat&) const = default;
};

// Turns timestamped audio from any device into one unbroken 48 kHz stereo
// stream whose sample N belongs at N/48000 s on the video's clock.
// Gaps become silence, and a device clock that runs fast or slow is corrected
// by resampling very slightly, which is inaudible.
class AudioTimeline {
public:
    static constexpr int kRate = 48000;
    using Out = std::function<void(const float* stereo, int frames)>;

    explicit AudioTimeline(Out out) : out_(std::move(out)) {}
    ~AudioTimeline();
    AudioTimeline(const AudioTimeline&) = delete;
    AudioTimeline& operator=(const AudioTimeline&) = delete;

    // data = interleaved float, or nullptr for silence. time = seconds of the first frame.
    // Off by more than `tolerance` seconds = jump to the right place instead of drifting there.
    void push(const float* data, int frames, const AudioFormat& f, double time, double tolerance = 0.03);
    void padTo(double time);  // silence up to this time, if not there yet
    void restart();           // the next push comes from a newly opened device

    int64_t position() const { return pos_; }          // frames produced so far
    double error() const { return error_ / kRate; }    // smoothed, seconds; positive = late
    double silence() const { return double(silent_) / kRate; }

private:
    void open(const AudioFormat& f);
    void close();
    void silence(int64_t frames);
    void emit(const float* stereo, int frames);

    Out out_;
    SwrContext* swr_ = nullptr;
    AudioFormat fmt_;
    int64_t pos_ = 0, silent_ = 0;
    double error_ = 0;
    int untilAdjust_ = 0;
    bool fresh_ = true;
};

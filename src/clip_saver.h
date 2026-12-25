#pragma once
#include "audio_track.h"
#include "encoder.h"
#include "ring_buffer.h"
#include <atomic>
#include <filesystem>
#include <memory>
#include <thread>

using AudioTracks = std::vector<std::unique_ptr<AudioTrack>>;

// Writes the buffers to an MP4 on its own thread while recording continues.
class ClipSaver {
public:
    // window = clip length in video frames
    ClipSaver(RingBuffer& ring, const AVCodecContext* video, AudioTracks& audio, int64_t window, Encoder::Log log)
        : ring_(ring), video_(video), audio_(audio), window_(window), log_(std::move(log)) {}
    ~ClipSaver() { wait(); }

    bool busy() const { return busy_; }
    void start(std::filesystem::path file, int64_t end);  // clip stops before frame `end`; only when not busy
    void wait() { if (thread_.joinable()) thread_.join(); }
    int saved() const { return saved_; }

private:
    void save(const std::filesystem::path& file, int64_t first);
    void release();

    RingBuffer& ring_;
    const AVCodecContext* video_;
    AudioTracks& audio_;
    const int64_t window_;
    Encoder::Log log_;
    std::thread thread_;
    std::atomic<bool> busy_{false};
    std::atomic<int> saved_{0};
};

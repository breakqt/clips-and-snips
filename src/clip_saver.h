#pragma once
#include "audio_mix.h"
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
    // done: told each clip's file once it is complete, or an empty path if it failed
    using Done = std::function<void(const std::filesystem::path&)>;
    ClipSaver(RingBuffer& ring, const AVCodecContext* video, AudioTracks& audio, int64_t window, Encoder::Log log, Done done)
        : ring_(ring), video_(video), audio_(audio), window_(window), log_(std::move(log)), done_(std::move(done)) {}
    ~ClipSaver() { wait(); }

    bool busy() const { return busy_; }
    // Clip stops before frame `end`; only when not busy. `name` runs on the saving
    // thread, because a sleeping drive can take seconds to answer.
    void start(std::function<std::filesystem::path()> name, int64_t end);
    void wait() { if (thread_.joinable()) thread_.join(); }
    int saved() const { return saved_; }

private:
    void save(const std::filesystem::path& file, int64_t first);
    std::vector<MixInput> copyAudio();
    void release();

    RingBuffer& ring_;
    const AVCodecContext* video_;
    AudioTracks& audio_;
    const int64_t window_;
    Encoder::Log log_;
    Done done_;
    std::thread thread_;
    std::atomic<bool> busy_{false};
    std::atomic<int> saved_{0};
};

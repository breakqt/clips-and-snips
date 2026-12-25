#pragma once
#include "encoder.h"
#include "ring_buffer.h"
#include <atomic>
#include <filesystem>
#include <thread>

// Writes the buffer to an MP4 on its own thread while recording continues.
class ClipSaver {
public:
    ClipSaver(RingBuffer& ring, const AVCodecContext* video, Encoder::Log log)
        : ring_(ring), video_(video), log_(std::move(log)) {}
    ~ClipSaver() { wait(); }

    bool busy() const { return busy_; }
    void start(std::filesystem::path file);  // only when not busy
    void wait() { if (thread_.joinable()) thread_.join(); }
    int saved() const { return saved_; }

private:
    void save(const std::filesystem::path& file);

    RingBuffer& ring_;
    const AVCodecContext* video_;
    Encoder::Log log_;
    std::thread thread_;
    std::atomic<bool> busy_{false};
    std::atomic<int> saved_{0};
};

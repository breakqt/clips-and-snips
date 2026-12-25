#pragma once
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <vector>

struct TrimJob {
    std::filesystem::path from, to;
    double in = 0, out = 0;    // seconds; the start snaps back to a keyframe
    std::vector<bool> muted;   // one per MediaFile::audio()
    bool separate = false;     // also keep each unmuted track, after the mix
};

struct TrimResult {
    double start = 0, seconds = 0;
    int64_t bytes = 0;
};

// Copies the video untouched. The unmuted tracks become one, which is only
// encoded again if the clip doesn't already hold that mix.
TrimResult exportTrim(const TrimJob& job, std::atomic<float>& progress);

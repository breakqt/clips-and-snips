#pragma once
#include "audio_mix.h"
#include "media_file.h"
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

struct ExportTrack {
    MixInput in;  // timestamps are the clip's, not the export's
    std::string title;
    size_t next = 0;
};

struct ExportAudio {
    std::vector<FfPtr<AVCodecContext>> codecs;  // the tracks point into these
    std::vector<ExportTrack> tracks;
    std::vector<MixInput> copies() const;  // to mix; throws if they can't be
};

// Streams of the tracks that aren't muted.
std::vector<int> wantedAudio(const MediaFile& clip, const std::vector<bool>& muted);
// Their packets from start to end, in seconds.
ExportAudio loadAudio(MediaFile& clip, const std::vector<int>& streams, double start, double end);

struct TrimResult {
    double start = 0, seconds = 0;
    int64_t bytes = 0;
};

// Copies the video untouched. The unmuted tracks become one, which is only
// encoded again if the clip doesn't already hold that mix.
TrimResult exportTrim(const TrimJob& job, std::atomic<float>& progress);

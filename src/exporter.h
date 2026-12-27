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
    bool separate = false;     // also keep each unmuted track, after the mix and as recorded
    std::vector<float> volume; // likewise one each, 1 = as recorded; none = all 1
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
bool volumeChanged(const TrimJob& job, const MediaFile& clip);  // of a track that is wanted
// Their packets from start to end, in seconds. volume is as in TrimJob. Throws if cancelled.
ExportAudio loadAudio(MediaFile& clip, const std::vector<int>& streams, double start, double end, const std::vector<float>& volume,
                      const std::atomic<bool>* cancel = nullptr);

struct TrimResult {
    double start = 0, seconds = 0;
    int64_t bytes = 0;
    // Not for lossless trims. From the encoder and the packets it wrote.
    int width = 0, height = 0;
    double fps = 0;
    int64_t videoRate = 0;  // measured, without the sound
    bool av1 = false, hevc = false;  // neither = H.264
    // Sized exports only.
    int retries = 0;  // encodes that came out over the limit
    int64_t firstTarget = 0, lastTarget = 0;  // bit rates asked for; they differ after a retry
};

// Copies the video untouched. The unmuted tracks become one, which is only
// encoded again if the clip doesn't already hold that mix at these volumes. Throws if cancelled.
TrimResult exportTrim(const TrimJob& job, std::atomic<float>& progress, const std::atomic<bool>& cancel);

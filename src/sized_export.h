#pragma once
#include "exporter.h"
#include <optional>

struct SizedPlan {
    int width = 0, height = 0;
    int fps = 0, every = 1;  // the clip's own rate, and which frames of it are kept: 1 = all, 2 = every other
    int64_t videoRate = 0, audioRate = 0;
    double quality = 0;  // 1 = enough bits for the picture; below that, motion gets soft
};

// The best picture that fits. Frame rate goes before resolution, because resolution keeps text legible.
// sourceRate, from MediaFile::videoRate for the part to export, tells a calm clip from a busy one; 0 = unknown.
// av1 needs fewer bits for the same picture, so it keeps more of it.
// Nothing if the clip is too long to be worth watching at this size.
std::optional<SizedPlan> planSized(int width, int height, int fps, int64_t sourceRate, double seconds, int64_t limit, bool av1 = false);

// The encoder exportSized uses. Always the processor, never the GPU.
const char* sizedEncoder(bool av1);

// Encodes the trim again so the file stays under limit bytes. Starts exactly at the
// mark, unlike a lossless trim. The unmuted tracks become one. Throws if cancelled.
TrimResult exportSized(const TrimJob& job, int64_t limit, std::atomic<float>& progress, const std::atomic<bool>& cancel,
                       bool av1 = false);

// At least 1440 lines, because YouTube gives those its better codecs. At the clip's own rate up to 60 fps,
// which is all YouTube shows; above that, whole steps of it as in planSized.
SizedPlan planYouTube(int width, int height, int fps);

// Encodes the trim again on the GPU, in one pass, as planYouTube says. Starts exactly at the
// mark. The unmuted tracks become one. Throws if cancelled.
TrimResult exportYouTube(const TrimJob& job, std::atomic<float>& progress, const std::atomic<bool>& cancel);

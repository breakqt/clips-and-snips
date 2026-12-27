#pragma once
#include "ff.h"
#include <atomic>
#include <cmath>
#include <vector>

// Title of the ready-made mix that starts a clip with several tracks.
inline constexpr char kMixTitle[] = "Game + microphone";

// Untouched up to 0.8, then bends towards 1 instead of clipping.
inline float soften(float x) {
    const float a = std::abs(x);
    return a <= 0.8f ? x : std::copysign(0.8f + 0.2f * std::tanh((a - 0.8f) / 0.2f), x);
}

struct MixInput {
    const AVCodecContext* codec;
    std::vector<FfPtr<AVPacket>> packets;  // timestamps in 48 kHz ticks
    float gain = 1;
};

struct MixedAudio {
    FfPtr<AVCodecContext> codec;
    std::vector<FfPtr<AVPacket>> packets;  // on the same clock as the inputs
};

// Several AAC tracks played together as one, for players that only play the first.
// No packets come back if none went in. bitrate 0 = the highest of the inputs. Throws if cancelled.
// normalize brings the whole mix to -16 LUFS with one gain, of at most +12 dB.
MixedAudio mixAudio(const std::vector<MixInput>& in, int64_t bitrate = 0, const std::atomic<bool>* cancel = nullptr, bool normalize = false);

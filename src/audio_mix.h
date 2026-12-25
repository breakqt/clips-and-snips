#pragma once
#include "ff.h"
#include <vector>

struct MixInput {
    const AVCodecContext* codec;
    std::vector<FfPtr<AVPacket>> packets;  // timestamps in 48 kHz ticks
};

struct MixedAudio {
    FfPtr<AVCodecContext> codec;
    std::vector<FfPtr<AVPacket>> packets;  // on the same clock as the inputs
};

// Several AAC tracks played together as one, for players that only play the first.
// No packets come back if none went in.
MixedAudio mixAudio(const std::vector<MixInput>& in);

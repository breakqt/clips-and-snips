#pragma once
#include "audio_mix.h"
#include <algorithm>
#include <atomic>

// The volume of one track, and the loudest sample since someone last looked.
// The track's thread calls process(); the volume and the peak are for any thread.
class TrackVolume {
public:
    void set(float volume) { wanted_ = volume; }  // 1 = as it arrives

    void process(float& l, float& r) {
        // A full change takes 10 ms, so that it doesn't click.
        constexpr float kStep = 1 / (48000 * 0.01f);
        if (now_ < 0) now_ = wanted_;  // the first sample has nothing to fade from
        now_ += std::clamp(wanted_ - now_, -kStep, kStep);
        l *= now_;
        r *= now_;
        if (now_ > 1) {  // turned up, loud parts bend instead of clipping
            l = soften(l);
            r = soften(r);
        }
        l = std::clamp(l, -1.f, 1.f);
        r = std::clamp(r, -1.f, 1.f);
        loudest_ = std::max({loudest_, std::abs(l), std::abs(r)});
    }

    // Hands what process() heard to takePeak(), once per block of samples.
    void publish() {
        float seen = peak_;
        while (seen < loudest_ && !peak_.compare_exchange_weak(seen, loudest_)) {}
        loudest_ = 0;
    }
    float takePeak() { return peak_.exchange(0); }

private:
    std::atomic<float> wanted_{1}, peak_{0};
    float now_ = -1, loudest_ = 0;
};

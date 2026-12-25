#pragma once
#include <algorithm>

// Many audio interfaces put a microphone on only one side of a stereo input.
// This copies the live side to the dead one and leaves real stereo alone.
// It holds its choice through pauses, when both sides are just noise.
class MicBalance {
public:
    void reset() { *this = {}; }

    void process(float& l, float& r) {
        constexpr float kSmooth = 1 / (48000 * 0.1f), kFade = 1 / (48000 * 0.01f);
        constexpr float kSound = 1e-6f;                  // -60 dB: quieter than this says nothing
        constexpr float kDead = 1e-3f, kAlive = 0.06f;  // 30 dB apart, back within 12 dB
        left_ += (l * l - left_) * kSmooth;
        right_ += (r * r - right_) * kSmooth;
        const float loud = std::max(left_, right_), quiet = std::min(left_, right_);
        if (loud > kSound) {
            if (quiet < loud * kDead) (left_ > right_ ? toRight_ : toLeft_) = true;
            else if (quiet > loud * kAlive) toLeft_ = toRight_ = false;
            if (toLeft_ && toRight_) (left_ > right_ ? toLeft_ : toRight_) = false;
        }
        // Fades, so that a change of mind doesn't click.
        fadeLeft_ = std::clamp(fadeLeft_ + (toLeft_ ? kFade : -kFade), 0.f, 1.f);
        fadeRight_ = std::clamp(fadeRight_ + (toRight_ ? kFade : -kFade), 0.f, 1.f);
        const float a = l, b = r;
        l = a + (b - a) * fadeLeft_;
        r = b + (a - b) * fadeRight_;
    }

private:
    float left_ = 0, right_ = 0, fadeLeft_ = 0, fadeRight_ = 0;
    bool toLeft_ = false, toRight_ = false;
};

#pragma once
#include <deque>

// Decides when fullscreen has been steady long enough to use DDA.
// Leaving is always immediate, so the desktop is never recorded. Coming back
// is quick too, unless something keeps popping up over the game.
class FullscreenGate {
public:
    bool update(bool fills, double now) {
        if (!fills) {
            if (since_ >= 0) exits_.push_back(now);  // counts while waiting too
            open_ = false;
            since_ = -1;
            return false;
        }
        if (since_ < 0) since_ = now;
        while (!exits_.empty() && now - exits_.front() > kFlapWindow) exits_.pop_front();
        if (!open_) open_ = now - since_ >= (exits_.size() >= kFlapCount ? kFlapSettle : kSettle);
        return open_;
    }
    void reset() {
        open_ = false;
        since_ = -1;
    }

    static constexpr double kSettle = 0.25;
    static constexpr double kFlapSettle = 3.0;
    static constexpr double kFlapWindow = 20.0;
    static constexpr size_t kFlapCount = 3;

private:
    std::deque<double> exits_;
    double since_ = -1;
    bool open_ = false;
};

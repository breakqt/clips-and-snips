#pragma once
#include <algorithm>
#include <mutex>
#include <optional>

// Turns nowSec() times into seconds of recording, leaving out pauses. One thread
// pauses and resumes; others may ask. Audio arrives a little late, so times from
// just before or during the last pause are still placed correctly after it.
class PauseClock {
public:
    void start(double t0) {
        const std::lock_guard lock(m_);
        t0_ = from_ = to_ = t0;
        before_ = 0;
        paused_ = false;
    }
    void pause(double now) {
        const std::lock_guard lock(m_);
        if (paused_) return;
        before_ += to_ - from_;
        from_ = now;
        paused_ = true;
    }
    void resume(double now) {
        const std::lock_guard lock(m_);
        if (!paused_) return;
        to_ = std::max(now, from_);
        paused_ = false;
    }

    // Where something from this time belongs; nothing if it falls in the last pause.
    std::optional<double> at(double time) const {
        const std::lock_guard lock(m_);
        if (time >= from_ && (paused_ || time < to_)) return std::nullopt;
        return place(time);
    }
    // Seconds recorded by this time. Stands still during a pause.
    double elapsed(double time) const {
        const std::lock_guard lock(m_);
        return place(time);
    }

private:
    double place(double time) const {
        if (time < from_) return time - t0_ - before_;
        return (paused_ || time < to_ ? from_ : time - (to_ - from_)) - t0_ - before_;
    }

    mutable std::mutex m_;
    double t0_ = 0;
    double from_ = 0, to_ = 0;  // the last pause
    double before_ = 0;         // seconds in all the earlier ones
    bool paused_ = false;
};

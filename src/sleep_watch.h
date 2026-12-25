#pragma once
#include <windows.h>

// Seconds this PC has been awake. nowSec() goes on counting during sleep.
inline double awakeSec() {
    ULONGLONG t = 0;
    QueryUnbiasedInterruptTime(&t);
    return double(t) * 1e-7;
}

// Notices that the PC slept since the last look. Some laptops only freeze
// programs instead, which shows up as a very long wait between two looks.
class SleepWatch {
public:
    bool slept(double now, double awake) {
        const double gap = now - now_, up = awake - awake_;
        const bool first = now_ < 0;
        now_ = now;
        awake_ = awake;
        return !first && (gap - up > 1 || gap > 30);
    }

private:
    double now_ = -1, awake_ = 0;
};

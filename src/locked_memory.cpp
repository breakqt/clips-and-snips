#include "locked_memory.h"
#include <algorithm>
#include <mutex>
#include <stdexcept>
#include <string>

// The working set limit belongs to the process, and blocks overlap and are freed
// in any order, so all of them share one original limit and one running total.
static std::mutex g_limitMutex;
static SIZE_T g_raised = 0;  // total added for live blocks
static SIZE_T g_oldMin = 0, g_oldMax = 0;  // limits from before the first block
static DWORD g_oldFlags = 0;

static bool applyLimit(SIZE_T raised) {
    const HANDLE self = GetCurrentProcess();
    if (!raised) return SetProcessWorkingSetSizeEx(self, g_oldMin, g_oldMax, g_oldFlags);
    const SIZE_T min = g_oldMin + raised;
    return SetProcessWorkingSetSizeEx(self, min, std::max<SIZE_T>(g_oldMax, min + (256u << 20)),
                                      QUOTA_LIMITS_HARDWS_MIN_DISABLE | QUOTA_LIMITS_HARDWS_MAX_DISABLE);
}

static bool raiseLimitBy(SIZE_T bytes) {
    std::lock_guard lock(g_limitMutex);
    if (!g_raised && !GetProcessWorkingSetSizeEx(GetCurrentProcess(), &g_oldMin, &g_oldMax, &g_oldFlags))
        return false;
    if (!applyLimit(g_raised + bytes)) return false;
    g_raised += bytes;
    return true;
}

static void lowerLimitBy(SIZE_T bytes) {
    std::lock_guard lock(g_limitMutex);
    g_raised -= bytes;
    applyLimit(g_raised);
}

LockedMemory::LockedMemory(size_t bytes, bool raiseLimit) {
    constexpr size_t kChunk = 4u << 20;
    size_ = (bytes + kChunk - 1) / kChunk * kChunk;
    data_ = static_cast<uint8_t*>(VirtualAlloc(nullptr, size_, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!data_)
        throw std::runtime_error("not enough memory for a " + std::to_string(size_ >> 20) +
                                 " MB buffer; use a shorter --buffer or a lower --bitrate");

    // VirtualLock can only lock about as much as the minimum working set.
    // The extra leaves room for the rest of the process.
    if (raiseLimit && raiseLimitBy(size_ + (32u << 20))) raised_ = size_ + (32u << 20);
    // In chunks, so hitting the limit still leaves most of the block locked.
    while (locked_ < size_) {
        if (!VirtualLock(data_ + locked_, kChunk)) {
            lockError_ = GetLastError();
            break;
        }
        locked_ += kChunk;
    }
}

LockedMemory::~LockedMemory() {
    VirtualFree(data_, 0, MEM_RELEASE);  // also unlocks
    if (raised_) lowerLimitBy(raised_);
}

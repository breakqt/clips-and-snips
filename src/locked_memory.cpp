#include "locked_memory.h"
#include <algorithm>
#include <stdexcept>
#include <string>

LockedMemory::LockedMemory(size_t bytes, bool raiseLimit) {
    constexpr size_t kChunk = 4u << 20;
    size_ = (bytes + kChunk - 1) / kChunk * kChunk;
    data_ = static_cast<uint8_t*>(VirtualAlloc(nullptr, size_, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!data_)
        throw std::runtime_error("not enough memory for a " + std::to_string(size_ >> 20) +
                                 " MB buffer; use a shorter --buffer or a lower --bitrate");

    // VirtualLock can only lock about as much as the minimum working set.
    // The extra leaves room for the rest of the process.
    const HANDLE self = GetCurrentProcess();
    if (raiseLimit && GetProcessWorkingSetSizeEx(self, &oldMin_, &oldMax_, &oldFlags_)) {
        const SIZE_T min = oldMin_ + size_ + (32u << 20);
        const SIZE_T max = std::max<SIZE_T>(oldMax_, min + (256u << 20));
        raised_ = SetProcessWorkingSetSizeEx(self, min, max,
                                             QUOTA_LIMITS_HARDWS_MIN_DISABLE | QUOTA_LIMITS_HARDWS_MAX_DISABLE);
    }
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
    if (raised_) SetProcessWorkingSetSizeEx(GetCurrentProcess(), oldMin_, oldMax_, oldFlags_);
}

#pragma once
#include <windows.h>
#include <cstddef>
#include <cstdint>

// One fixed block that Windows is asked to keep in RAM, so buffered video is
// not paged to the SSD. If Windows refuses, whatever could not be locked is
// still usable as ordinary memory.
class LockedMemory {
public:
    // raiseLimit = false keeps Windows' small default lock limit (for tests).
    explicit LockedMemory(size_t bytes, bool raiseLimit = true);
    ~LockedMemory();
    LockedMemory(const LockedMemory&) = delete;
    LockedMemory& operator=(const LockedMemory&) = delete;

    uint8_t* data() const { return data_; }
    size_t size() const { return size_; }
    size_t locked() const { return locked_; }
    DWORD lockError() const { return lockError_; }  // why locking stopped, 0 if it didn't

private:
    uint8_t* data_ = nullptr;
    size_t size_ = 0, locked_ = 0;
    SIZE_T raised_ = 0;  // what this block added to the process' working set limit
    DWORD lockError_ = 0;
};

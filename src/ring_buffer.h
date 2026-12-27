#pragma once
#include "locked_memory.h"
#include <deque>
#include <mutex>

struct PacketView {
    const uint8_t* data = nullptr;
    size_t size = 0;
    int64_t pts = 0, dts = 0, duration = 0;
    bool key = false;
};

// The most video memory a buffer may lock in RAM, however much the PC has.
constexpr size_t kMaxRingBytes = size_t(4) << 30;
// The same for a PC with this much RAM: at most a quarter of it, as locked memory is lost to the game.
constexpr size_t ringLimit(uint64_t ram) { return ram / 4 < kMaxRingBytes ? size_t(ram / 4) : kMaxRingBytes; }
size_t ringLimit();  // for this PC

struct RingSize {
    size_t bytes;
    int keep;  // seconds; less than asked for if the full length would pass the limit
};
// Memory for `keep` seconds of video at `bitRate`. Throws if not even 5 s fit.
RingSize ringSizeFor(int64_t bitRate, int keep, size_t limit = kMaxRingBytes);

// The last `window` ticks of encoded video in one fixed block of memory.
// Always starts on a keyframe: packets leave a whole keyframe group at a time,
// and only once the rest still covers the window (or the block is full).
//
// One thread pushes and one may read. The reader goes from oldest to newest,
// the same order as eviction, so a save needs no second copy of the clip.
class RingBuffer {
public:
    struct Stats {
        size_t used = 0, capacity = 0;
        int64_t span = 0;     // ticks currently held
        int64_t dropped = 0;  // packets refused because a save was too slow
        int64_t squeezed = 0; // groups evicted early because the block was full
    };

    RingBuffer(size_t bytes, int64_t window, bool raiseLimit = true) : mem_(bytes, raiseLimit), window_(window) {}

    // Never waits. False means the packet was dropped; it then keeps dropping
    // until the next keyframe, so what is stored always decodes.
    bool push(const PacketView& p);

    // Pins the newest `window` ticks, from the keyframe at or before their
    // start. False if empty or already reading.
    bool beginRead();
    // Pins from the keyframe at or before `start` up to, not including, `end`.
    // `first` receives the pts it really starts at.
    bool beginRead(int64_t start, int64_t end, int64_t* first = nullptr);
    // The data stays valid until the following next() or endRead().
    bool next(PacketView& out);
    void endRead();

    Stats stats() const;
    const LockedMemory& memory() const { return mem_; }

private:
    struct Entry {
        size_t offset, size;
        int64_t pts, dts, duration;
        bool key;
    };
    struct Key {
        uint64_t seq;
        int64_t pts;
    };
    bool findSpace(size_t size, size_t& offset) const;
    bool evictGroup();
    bool pin(int64_t start, int64_t end, int64_t* first);

    LockedMemory mem_;
    const int64_t window_;
    mutable std::mutex m_;
    std::deque<Entry> entries_;
    std::deque<Key> keys_;
    uint64_t firstSeq_ = 0;  // sequence number of entries_.front()
    uint64_t readSeq_ = 0, readEnd_ = 0;
    size_t used_ = 0;
    int64_t dropped_ = 0, squeezed_ = 0;
    bool reading_ = false, lent_ = false, needKey_ = true;
};

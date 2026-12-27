#include "ring_buffer.h"
#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <string>

size_t ringLimit() {
    MEMORYSTATUSEX m{sizeof m};
    return GlobalMemoryStatusEx(&m) ? ringLimit(m.ullTotalPhys) : kMaxRingBytes;
}

RingSize ringSizeFor(int64_t bitRate, int keep, size_t limit) {
    // 2 s more than a clip needs, because a save waits for the audio to catch
    // up, plus the keyframe group being evicted. Encoders overshoot their peak
    // rate (1.25x) a little in fast motion, hence 1.4x.
    constexpr int kSpare = 3, kMinKeep = 5;
    const size_t perSec = std::max<size_t>(1, size_t(double(bitRate) * 1.4 / 8));
    const size_t most = limit / perSec;  // seconds, spare included
    if (most < size_t(kMinKeep + kSpare))
        throw std::runtime_error("the bitrate is too high to buffer: 5 s would need more than " +
                                 std::to_string(limit >> 20) + " MB");
    // Shortens the clip, not the spare: without it a save would block eviction and drop frames.
    keep = int(std::min(size_t(keep), most - kSpare));
    return {perSec * size_t(keep + kSpare), keep};
}

// Packets are never split. If one doesn't fit before the end of the block, it
// goes to the start and the leftover bytes at the end are skipped.
bool RingBuffer::findSpace(size_t size, size_t& offset) const {
    if (entries_.empty()) {
        offset = 0;
        return size <= mem_.size();
    }
    const size_t head = entries_.front().offset;
    const size_t tail = entries_.back().offset + entries_.back().size;
    const bool wrapped = entries_.back().offset < head;
    if (size <= (wrapped ? head : mem_.size()) - tail) {
        offset = tail;
        return true;
    }
    offset = 0;
    return !wrapped && size <= head;
}

// Removes the oldest keyframe group, unless a save still needs part of it.
bool RingBuffer::evictGroup() {
    if (entries_.empty()) return false;
    const uint64_t end = keys_.size() > 1 ? keys_[1].seq : firstSeq_ + entries_.size();
    if (reading_ && end > readSeq_ - (lent_ ? 1 : 0)) return false;
    for (; firstSeq_ < end; ++firstSeq_) {
        used_ -= entries_.front().size;
        entries_.pop_front();
    }
    keys_.pop_front();
    return true;
}

bool RingBuffer::push(const PacketView& p) {
    std::lock_guard lock(m_);
    if (p.key) needKey_ = false;
    if (needKey_ || p.size == 0) {
        ++dropped_;
        return false;
    }
    const int64_t start = p.pts + p.duration - window_;
    while (keys_.size() > 1 && keys_[1].pts <= start && evictGroup()) {}

    size_t offset = 0;
    bool fits = p.size <= mem_.size();
    while (fits && !findSpace(p.size, offset)) {
        fits = evictGroup();
        if (fits) ++squeezed_;
    }
    // Losing its own keyframe to make room would leave this packet undecodable.
    if (!fits || (entries_.empty() && !p.key)) {
        needKey_ = true;
        ++dropped_;
        return false;
    }
    memcpy(mem_.data() + offset, p.data, p.size);
    if (p.key) keys_.push_back({firstSeq_ + entries_.size(), p.pts});
    entries_.push_back({offset, p.size, p.pts, p.dts, p.duration, p.key});
    used_ += p.size;
    return true;
}

bool RingBuffer::beginRead() {
    std::lock_guard lock(m_);
    if (entries_.empty()) return false;
    return pin(entries_.back().pts + entries_.back().duration - window_, INT64_MAX, nullptr);
}

bool RingBuffer::beginRead(int64_t start, int64_t end, int64_t* first) {
    std::lock_guard lock(m_);
    return pin(start, end, first);
}

bool RingBuffer::pin(int64_t start, int64_t end, int64_t* first) {
    if (reading_ || entries_.empty() || entries_.front().pts >= end) return false;
    readSeq_ = keys_.front().seq;
    for (const Key& k : keys_) {
        if (k.pts > start || k.pts >= end) break;
        readSeq_ = k.seq;
    }
    readEnd_ = firstSeq_ + entries_.size();
    while (entries_[size_t(readEnd_ - 1 - firstSeq_)].pts >= end) --readEnd_;
    if (first) *first = entries_[size_t(readSeq_ - firstSeq_)].pts;
    reading_ = true;
    lent_ = false;
    return true;
}

bool RingBuffer::next(PacketView& out) {
    std::lock_guard lock(m_);
    lent_ = false;
    if (!reading_ || readSeq_ == readEnd_) return false;
    const Entry& e = entries_[size_t(readSeq_ - firstSeq_)];
    out = {mem_.data() + e.offset, e.size, e.pts, e.dts, e.duration, e.key};
    ++readSeq_;
    lent_ = true;
    return true;
}

void RingBuffer::endRead() {
    std::lock_guard lock(m_);
    reading_ = lent_ = false;
}

RingBuffer::Stats RingBuffer::stats() const {
    std::lock_guard lock(m_);
    Stats s{used_, mem_.size(), 0, dropped_, squeezed_};
    if (!entries_.empty()) s.span = entries_.back().pts + entries_.back().duration - entries_.front().pts;
    return s;
}

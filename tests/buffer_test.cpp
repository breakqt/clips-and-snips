// Unit tests for the replay buffer. No FFmpeg, GPU or window needed.
#include "../src/hotkey.h"
#include "../src/ring_buffer.h"
#include <atomic>
#include <cstdio>
#include <optional>
#include <stdexcept>
#include <thread>
#include <vector>

static int g_failed = 0;
#define CHECK(x) \
    do { if (!(x)) { printf("FAILED line %d: %s\n", __LINE__, #x); ++g_failed; } } while (0)

static constexpr size_t kMB = 1u << 20;

// Each packet is filled with a byte derived from its pts, to catch overwrites.
static bool push(RingBuffer& r, int64_t pts, size_t size, int gop = 60) {
    static std::vector<uint8_t> d;
    d.assign(size, uint8_t(pts * 31 + 7));
    return r.push({d.data(), size, pts, pts, 1, pts % gop == 0});
}

static bool intact(const PacketView& p) {
    const auto want = uint8_t(p.pts * 31 + 7);
    for (size_t i = 0; i < p.size; ++i)
        if (p.data[i] != want) return false;
    return true;
}

static std::vector<PacketView> readAll(RingBuffer& r) {
    std::vector<PacketView> out;
    PacketView p;
    CHECK(r.beginRead());
    while (r.next(p)) {
        CHECK(intact(p));
        out.push_back(p);
    }
    r.endRead();
    return out;
}

// Oversized settings shorten the buffer instead of locking more RAM.
static void sizeCap() {
    const auto normal = ringSizeFor(30'000'000, 60);
    CHECK(normal.keep == 60 && normal.bytes == size_t(5'250'000) * 63);
    // The largest settings config.json accepts.
    const auto big = ringSizeFor(500'000'000, 600);
    CHECK(big.keep == 46 && big.bytes <= kMaxRingBytes);
    CHECK(big.bytes + 87'500'000 > kMaxRingBytes);  // no shorter than it has to be
    // No more than a quarter of the PC's RAM, and never over the fixed limit.
    static_assert(ringLimit(uint64_t(8) << 30) == size_t(2) << 30);
    static_assert(ringLimit(uint64_t(16) << 30) == kMaxRingBytes && ringLimit(uint64_t(64) << 30) == kMaxRingBytes);
    CHECK(ringLimit() > 0 && ringLimit() <= kMaxRingBytes);
    // Ten minutes at the automatic bitrates: 1080p60 H.264 fits in 4 GB, 1440p60 H.264 doesn't.
    CHECK(ringSizeFor(30'000'000, 600).keep == 600);
    const auto wide = ringSizeFor(46'188'021, 600);
    CHECK(wide.keep == 528 && wide.bytes <= kMaxRingBytes);
    const auto small = ringSizeFor(30'000'000, 600, ringLimit(uint64_t(8) << 30));
    CHECK(small.keep == 406 && small.bytes <= size_t(2) << 30);
    bool threw = false;
    try {
        ringSizeFor(10'000'000'000, 60);
    } catch (const std::runtime_error&) {
        threw = true;
    }
    CHECK(threw);
}

// The window is honoured, starts on a keyframe, and has no gaps, at every length.
static void timeEviction() {
    RingBuffer r(16 * kMB, 600);
    size_t peak = 0;
    for (int64_t t = 0; t < 6000; ++t) {
        CHECK(push(r, t, 1000 + size_t(t * 7919 % 9000)));
        peak = std::max(peak, r.stats().used);
        if (t % 37) continue;
        const auto c = readAll(r);
        CHECK(!c.empty() && c.front().key && c.back().pts == t);
        const int64_t len = t + 1 - c.front().pts;
        CHECK(int64_t(c.size()) == len);
        CHECK(t + 1 < 600 ? len == t + 1 : len >= 600 && len < 660);
    }
    CHECK(r.stats().squeezed == 0 && r.stats().dropped == 0);
    CHECK(peak < 16 * kMB);
}

// A block too small for the window: the oldest groups go, the rest stays valid.
static void fullEviction() {
    RingBuffer r(4 * kMB, 100000);
    for (int64_t t = 0; t < 3000; ++t) CHECK(push(r, t, 5000 + size_t(t * 104729 % 20000)));
    const auto c = readAll(r);
    CHECK(c.front().key && c.back().pts == 2999);
    CHECK(int64_t(c.size()) == 3000 - c.front().pts);
    CHECK(r.stats().squeezed > 0 && r.stats().used <= r.stats().capacity);
}

static void keyframeRules() {
    RingBuffer r(4 * kMB, 600);
    CHECK(!r.beginRead());
    CHECK(!push(r, 5, 100));  // nothing before the first keyframe
    CHECK(push(r, 60, 100));
    CHECK(!push(r, 120, 5 * kMB));  // can never fit
    CHECK(!push(r, 121, 100));      // its group is broken
    CHECK(push(r, 180, 100));
    CHECK(readAll(r).back().pts == 180);

    // One group bigger than the block: dropped rather than kept without its keyframe.
    RingBuffer s(4 * kMB, 600);
    bool dropped = false;
    for (int64_t t = 0; t < 60; ++t) dropped |= !push(s, t, 100000);
    CHECK(dropped);
    CHECK(push(s, 60, 100000));
    CHECK(readAll(s).front().key);
}

// A stalled save keeps its packets; recording drops new ones and recovers.
static void slowReader() {
    RingBuffer r(4 * kMB, 300);
    int64_t t = 0;
    for (; t < 600; ++t) CHECK(push(r, t, 10000));
    CHECK(r.beginRead());
    CHECK(!r.beginRead());
    PacketView p;
    CHECK(r.next(p) && p.key);
    const int64_t first = p.pts;
    for (; t < 1200; ++t) push(r, t, 10000);
    CHECK(r.stats().dropped > 0);
    CHECK(intact(p));  // still lent to us
    int64_t want = first + 1;
    while (r.next(p)) CHECK(p.pts == want++ && intact(p));
    CHECK(want == 600);
    r.endRead();
    for (; t < 2400; ++t) push(r, t, 10000);
    const auto c = readAll(r);
    CHECK(c.front().key && c.back().pts == 2399 && c.size() >= 300 && c.size() < 360);
}

// A clip can end before the newest packet, and starts on the keyframe before its start.
static void rangeReads() {
    RingBuffer r(16 * kMB, 720);
    for (int64_t t = 0; t < 3000; ++t) CHECK(push(r, t, 1000));
    int64_t first = 0;
    CHECK(r.beginRead(2350, 2950, &first) && first == 2340);
    PacketView p;
    int64_t want = first;
    while (r.next(p)) CHECK(p.pts == want++ && intact(p));
    CHECK(want == 2950);
    r.endRead();
    CHECK(!r.beginRead(0, 100));  // long gone
    CHECK(r.beginRead(0, 2950, &first) && first <= 2280);
    r.endRead();
}

static void concurrentReads() {
    RingBuffer r(8 * kMB, 600);
    std::atomic<bool> stop{false};
    std::thread writer([&] {
        std::vector<uint8_t> d;
        for (int64_t t = 0; !stop; ++t) {
            d.assign(4000 + size_t(t * 7919 % 8000), uint8_t(t * 31 + 7));
            r.push({d.data(), d.size(), t, t, 1, t % 60 == 0});
        }
    });
    for (int i = 0; i < 300; ++i) {
        PacketView p;
        while (!r.beginRead()) std::this_thread::yield();
        bool first = true;
        int64_t last = -1;
        while (r.next(p)) {
            CHECK(!first || p.key);
            CHECK(p.pts > last && intact(p));
            CHECK(first || p.pts == last + 1 || p.key);  // gaps only before a keyframe
            last = p.pts;
            first = false;
        }
        r.endRead();
    }
    stop = true;
    writer.join();
}

static void hotkeys() {
    CHECK(Hotkey::parse(L"alt + f10").vk == VK_F10);
    CHECK(Hotkey::parse(L"Ctrl+Shift+S").mods == (MOD_CONTROL | MOD_SHIFT));
    CHECK(Hotkey::parse(L"Pause").vk == VK_PAUSE);
    for (const wchar_t* same : {L"Alt+F10", L"Ctrl+Shift+S", L"Pause", L"Ctrl+Alt+Shift+Win+Num7", L"Ctrl+PageUp", L"F24", L"Alt+0", L"Ctrl+Space"})
        CHECK(Hotkey::parse(same).text() == same);
    CHECK((Hotkey{MOD_ALT, VK_LEFT}.text().empty()));
    HotkeyWatch watch;
    CHECK(!watch.pressed(VK_F10, true, MOD_ALT));  // not set yet
    watch.set(Hotkey::parse(L"Alt+F10"));
    CHECK(watch.pressed(VK_F10, true, MOD_ALT));
    CHECK(!watch.pressed(VK_F10, true, MOD_ALT));  // key repeat
    CHECK(!watch.pressed(VK_F10, false, MOD_ALT));
    CHECK(watch.pressed(VK_F10, true, MOD_ALT));
    watch.pressed(VK_F10, false, 0);
    CHECK(!watch.pressed(VK_F10, true, 0));
    watch.pressed(VK_F10, false, 0);
    CHECK(!watch.pressed(VK_F10, true, MOD_ALT | MOD_SHIFT));
    CHECK(!watch.pressed(VK_F9, true, MOD_ALT));
    for (const wchar_t* bad : {L"", L"Alt", L"S", L"Shift+S", L"A+B", L"F25", L"Alt+", L"Space", L"Ctrl+Nope"}) {
        bool threw = false;
        try { Hotkey::parse(bad); } catch (const std::runtime_error&) { threw = true; }
        if (!threw) { printf("FAILED: hotkey \"%ls\" was accepted\n", bad); ++g_failed; }
    }
}

// Without the raised limit Windows refuses most of the lock; the buffer must still work.
static void lockLimit() {
    {
        LockedMemory full(64 * kMB);
        printf("raised limit:  %zu of %zu MB locked\n", full.locked() / kMB, full.size() / kMB);
    }
    RingBuffer r(64 * kMB, 600, false);
    printf("default limit: %zu of %zu MB locked, error %lu\n", r.memory().locked() / kMB, r.memory().size() / kMB,
           r.memory().lockError());
    CHECK(r.memory().locked() < r.memory().size() && r.memory().lockError() != 0);
    for (int64_t t = 0; t < 3000; ++t) CHECK(push(r, t, 80000));
    const auto c = readAll(r);
    CHECK(c.front().key && c.size() >= 600 && c.size() < 660);
}

// Overlapping blocks freed oldest first must leave the process' limits as they were.
static void limitRestored() {
    struct Limits {
        SIZE_T min = 0, max = 0;
        DWORD flags = 0;
        bool operator==(const Limits&) const = default;
    };
    const auto limits = [] {
        Limits l;
        CHECK(GetProcessWorkingSetSizeEx(GetCurrentProcess(), &l.min, &l.max, &l.flags));
        return l;
    };
    const Limits before = limits();
    for (int i = 0; i < 3; ++i) {
        std::optional<LockedMemory> a(std::in_place, 32 * kMB), b(std::in_place, 16 * kMB);
        CHECK(limits().min >= before.min + 48 * kMB);
        a.reset();
        CHECK(limits().min >= before.min + 16 * kMB);  // b still needs its share
        CHECK(limits().min < before.min + 80 * kMB);   // a's share is gone
        b.reset();
        CHECK(limits() == before);
    }
}

int main() {
    sizeCap();
    timeEviction();
    fullEviction();
    keyframeRules();
    slowReader();
    rangeReads();
    concurrentReads();
    hotkeys();
    lockLimit();
    limitRestored();
    puts(g_failed ? "FAILED" : "all buffer tests passed");
    return g_failed != 0;
}

#include "recorder_link.h"
#include <atomic>
#include <cstring>

// Change the version with the layout: during an upgrade, an old copy may still be running.
static constexpr uint32_t kVersion = 0x434C5301;

struct RecorderData {
    int32_t phase, manual, bufferSeconds, bufferKeep;
    int64_t bufferUsed, bufferSize;
    uint64_t hwnd;
    wchar_t game[128], path[1024], title[256];
};

struct RecorderBlock {
    std::atomic<uint32_t> version;
    std::atomic<uint32_t> turn;  // odd while the data is being written
    RecorderData data;
};
static_assert(std::atomic<uint32_t>::is_always_lock_free);

template <size_t N>
static void put(wchar_t (&to)[N], const std::wstring& from) {
    size_t n = from.size() < N ? from.size() : N - 1;
    if (n < from.size() && n && IS_HIGH_SURROGATE(from[n - 1])) --n;
    wmemcpy(to, from.data(), n);
}

RecorderPublisher::RecorderPublisher(const wchar_t* name) {
    map_ = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(RecorderBlock), name);
    if (!map_) return;
    block_ = static_cast<RecorderBlock*>(MapViewOfFile(map_, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(RecorderBlock)));
    if (!block_) return;
    block_->turn.store(0);
    publish({});
    block_->version.store(kVersion, std::memory_order_release);
}

RecorderPublisher::~RecorderPublisher() {
    if (block_) {
        block_->version.store(0);  // a reader may keep the memory a moment longer
        UnmapViewOfFile(block_);
    }
    if (map_) CloseHandle(map_);
}

void RecorderPublisher::publish(const RecorderState& s) {
    if (!block_) return;
    RecorderData d{};
    d.phase = s.phase;
    d.manual = s.manual;
    d.bufferSeconds = s.bufferSeconds;
    d.bufferKeep = s.bufferKeep;
    d.bufferUsed = s.bufferUsed;
    d.bufferSize = s.bufferSize;
    d.hwnd = uint64_t(reinterpret_cast<uintptr_t>(s.hwnd));
    put(d.game, s.game);
    put(d.path, s.path);
    put(d.title, s.title);
    const uint32_t turn = block_->turn.load(std::memory_order_relaxed);
    block_->turn.store(turn + 1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    memcpy(&block_->data, &d, sizeof d);
    block_->turn.store(turn + 2, std::memory_order_release);
}

std::optional<RecorderState> readRecorder(const wchar_t* name) {
    // Opened anew each time: the block is gone once the recorder is, even if it crashed.
    const HANDLE map = OpenFileMappingW(FILE_MAP_READ, FALSE, name);
    if (!map) return std::nullopt;
    const auto* block = static_cast<const RecorderBlock*>(MapViewOfFile(map, FILE_MAP_READ, 0, 0, sizeof(RecorderBlock)));
    CloseHandle(map);
    if (!block) return std::nullopt;
    std::optional<RecorderState> out;
    if (block->version.load(std::memory_order_acquire) == kVersion) {
        for (int i = 0; i < 1000 && !out; ++i) {
            RecorderData d;
            const uint32_t turn = block->turn.load(std::memory_order_acquire);
            memcpy(&d, &block->data, sizeof d);
            std::atomic_thread_fence(std::memory_order_acquire);
            if (turn % 2 || block->turn.load(std::memory_order_relaxed) != turn) {
                SwitchToThread();
                continue;
            }
            out = RecorderState{RecorderState::Phase(d.phase), d.manual != 0, reinterpret_cast<HWND>(uintptr_t(d.hwnd)),
                                d.game, d.path, d.title, d.bufferUsed, d.bufferSize, d.bufferSeconds, d.bufferKeep};
        }
    }
    UnmapViewOfFile(block);
    return out;
}

bool requestCapture(HWND target) {
    // Posted, not sent: the recorder acts when it is ready, and nobody waits.
    const HWND recorder = FindWindowW(kRecorderClass, nullptr);
    return recorder && PostMessageW(recorder, WM_CAPTURE, 0, LPARAM(target));
}

#pragma once
#include "capture_switch.h"
#include "encoder.h"
#include <atomic>
#include <filesystem>
#include <functional>

struct SessionOptions {
    HWND hwnd = nullptr;
    EncoderConfig video;  // no size = the window's own
    CaptureMode capture = CaptureMode::Auto;
    std::wstring audio = L"system", mic = L"default";
    int keep = 0;     // seconds to buffer; 0 = record straight to `out`
    int seconds = 0;  // 0 = until stopped
    std::string out;
};

struct BufferUse {
    size_t used = 0, size = 0;    // bytes of video
    int seconds = 0, keep = 0;    // held now, and when full
};

struct SessionHooks {
    std::function<void(const std::string&)> log;   // any thread
    std::function<void(const std::string&)> notice;  // problems to show the user; any thread, optional
    // The rest only matter when buffering.
    std::function<bool()> takeSave;                // polled every frame; true = save a clip
    std::function<std::filesystem::path()> newClip;  // where it goes; called on the saving thread
    std::function<void(const std::filesystem::path&)> saved;  // on the saving thread; empty = failed
    std::function<void()> ready;                   // buffering has begun
    std::function<void(const BufferUse&)> buffer;  // once a second, on the capture thread; optional
};

enum class SessionEnd {
    Done,         // stopped, the window closed, or the time was up
    Interrupted,  // sleep, a GPU reset or another GPU's monitor: start a new session
};

// Captures one window until it closes or `stop` is set. Throws if it can't.
SessionEnd runSession(const SessionOptions& opt, const SessionHooks& hooks, const std::atomic<bool>& stop);

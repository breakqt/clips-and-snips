#pragma once
#include "capture_switch.h"
#include "encoder.h"
#include <atomic>
#include <filesystem>
#include <functional>

// What may change while recording, from any thread, without starting over.
struct SessionControls {
    std::atomic<bool> pauseMinimized{false};
    std::atomic<float> soundVolume{1}, micVolume{1};
};

struct SessionOptions {
    HWND hwnd = nullptr;
    EncoderConfig video;  // no size = the window's own
    CaptureMode capture = CaptureMode::Auto;
    std::wstring audio = L"system";  // or game, game+discord, none
    std::wstring mic = L"default";
    int keep = 0;     // seconds to buffer; 0 = record straight to `out`
    int seconds = 0;  // 0 = until stopped
    std::string out;
    const SessionControls* controls = nullptr;  // only when buffering; must outlive the session
};

struct BufferUse {
    size_t used = 0, size = 0;    // bytes of video
    int seconds = 0, keep = 0;    // held now, and when full
};

struct SessionHooks {
    std::function<void(const std::string&)> log;   // any thread
    std::function<void(const std::string&)> notice;  // problems to show the user; any thread, optional
    std::function<void()> softwareEncoder;         // no GPU encoder worked, so x264 records; before ready; optional
    // This GPU encoder failed while recording, so the session ends as Interrupted: the next one should skip it.
    // On the capture thread. Without it, or when no other encoder may be used, runSession throws instead.
    std::function<void(const std::string& codec)> encoderFailed;
    // The rest only matter when buffering.
    std::function<bool()> takeSave;                // polled every frame; true = save a clip
    std::function<std::filesystem::path()> newClip;  // where it goes; called on the saving thread
    std::function<void(const std::filesystem::path&)> saved;  // on the saving thread; empty = failed
    std::function<void()> ready;                   // buffering has begun
    std::function<void(const BufferUse&)> buffer;  // once a second, on the capture thread; optional
    std::function<void(bool)> paused;              // the game was minimized or is back; optional
    std::function<void(HWND)> window;              // the game recreated its window and this one is captured now; optional
    // Loudest samples of the PC's sound and the microphone since the last call, 0 to 1,
    // or -1 without that track. 20 times a second, on the capture thread; optional.
    std::function<void(float sound, float mic)> levels;
};

enum class SessionEnd {
    Done,         // stopped, the window closed, or the time was up
    Interrupted,  // sleep, a GPU reset, another GPU's monitor or a failed encoder: start a new session
};

// Captures one window until it closes or `stop` is set. Throws if it can't.
SessionEnd runSession(const SessionOptions& opt, const SessionHooks& hooks, const std::atomic<bool>& stop);

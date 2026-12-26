#pragma once
#include "capture_dda.h"
#include "capture_wgc.h"
#include "converter.h"
#include "displays.h"
#include "fullscreen_gate.h"
#include <deque>
#include <functional>
#include <set>
#include <string>

enum class CaptureMode { Auto, Wgc, Dda };

// Picks WGC or DDA for one game window. The two never run at the same time:
// a live WGC session makes Windows revoke the duplication over and over.
class CaptureSwitch {
public:
    using Log = std::function<void(const std::string&)>;
    // `notice` gets the few problems the user should hear about right away.
    CaptureSwitch(ID3D11Device* dev, HWND hwnd, CaptureMode mode, Log log, Log notice = {});

    // Feeds the newest picture into conv. False means "repeat the last one".
    bool tick(Converter& conv);
    bool ended() const { return ended_; }
    bool otherGpu() const { return otherGpu_; }  // the game moved to a monitor only another GPU can duplicate
    bool minimized() const { return IsIconic(hwnd_) != FALSE; }
    int switches() const { return switches_; }
    int ddaLosses() const { return totalLosses_; }
    double colorSec = 0, switchSec = 0;  // temporary diagnostics; the caller resets them

private:
    bool screenIsOnlyGame();
    bool followWindow(double now);
    void updateColor(double now);
    bool tickDda(Converter& conv, double now);
    bool tickWgc(Converter& conv, double now);
    void onDdaLoss(double now);
    void onWgcFail(double now);
    void setActive(const char* name, const std::string& why = {});

    WgcCapture wgc_;
    DdaCapture dda_;
    HWND hwnd_;
    DWORD pid_ = 0;
    CaptureMode mode_;
    Log log_, notice_;
    Displays displays_;
    LUID gpu_{};
    DisplayColor color_;
    HMONITOR ddaMon_ = nullptr, colorMon_ = nullptr;
    std::deque<double> losses_;
    std::string active_, blocker_, notOnlyGame_;
    std::set<std::string> loggedBlockers_;
    FullscreenGate gate_;
    double goneSince_ = 0, nextFind_ = 0;
    double ddaRetryAt_ = 0, ddaBannedUntil_ = 0, wgcRetryAt_ = 0, blockedSince_ = 0, colorAt_ = 0;
    int switches_ = 0, totalLosses_ = 0, wgcFails_ = 0;
    bool ended_ = false, otherGpu_ = false;
};

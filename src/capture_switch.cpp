#include "capture_switch.h"
#include <dwmapi.h>

static constexpr double kSettle = 0.25;      // window must fill the screen this long before DDA
static constexpr double kLossWindow = 10.0;  // this many losses in this window = revocation loop
static constexpr size_t kLossLimit = 15;
static constexpr double kBan = 30.0;
static constexpr double kWindowGone = 5.0;

static DWORD pidOf(HWND h) {
    DWORD p = 0;
    GetWindowThreadProcessId(h, &p);
    return p;
}

CaptureSwitch::CaptureSwitch(ID3D11Device* dev, HWND hwnd, CaptureMode mode, Log log)
    : wgc_(dev), dda_(dev), hwnd_(hwnd), pid_(pidOf(hwnd)), mode_(mode), log_(std::move(log)) {}

void CaptureSwitch::setActive(const char* name) {
    if (active_ == name) return;
    if (!active_.empty()) ++switches_;
    active_ = name;
    log_("capture: " + active_);
}

// True only when a picture of the monitor is a picture of the game.
bool CaptureSwitch::screenIsOnlyGame() {
    blocker_.clear();
    const HWND fg = GetForegroundWindow();
    if (!fg || pidOf(fg) != pid_ || IsIconic(hwnd_) || !IsWindowVisible(hwnd_)) return false;

    MONITORINFO mi{sizeof mi};
    if (!GetMonitorInfoW(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST), &mi)) return false;
    RECT wr, cr;
    POINT o{0, 0};
    if (!GetWindowRect(hwnd_, &wr) || !GetClientRect(hwnd_, &cr) || !ClientToScreen(hwnd_, &o)) return false;
    OffsetRect(&cr, o.x, o.y);
    if (!EqualRect(&wr, &mi.rcMonitor) && !EqualRect(&cr, &mi.rcMonitor)) return false;

    // Any other app's window above the game on this monitor rules DDA out.
    int guard = 0;
    for (HWND w = GetTopWindow(nullptr); w && w != hwnd_ && guard < 1000; w = GetWindow(w, GW_HWNDNEXT), ++guard) {
        if (!IsWindowVisible(w) || IsIconic(w) || pidOf(w) == pid_) continue;
        const LONG_PTR ex = GetWindowLongPtrW(w, GWL_EXSTYLE);
        if (ex & WS_EX_TRANSPARENT) continue;  // click-through game overlays
        BYTE alpha = 255;
        DWORD flags = 0;
        if ((ex & WS_EX_LAYERED) && GetLayeredWindowAttributes(w, nullptr, &alpha, &flags) &&
            (flags & LWA_ALPHA) && alpha == 0)
            continue;
        RECT r, hit;
        if (!GetWindowRect(w, &r) || !IntersectRect(&hit, &r, &mi.rcMonitor)) continue;
        DWORD cloaked = 0;
        DwmGetWindowAttribute(w, DWMWA_CLOAKED, &cloaked, sizeof cloaked);
        if (cloaked) continue;
        char cls[128] = "";
        GetClassNameA(w, cls, sizeof cls);
        blocker_ = cls;
        return false;
    }
    return true;
}

// Games often recreate their window when toggling fullscreen.
bool CaptureSwitch::followWindow(double now) {
    if (IsWindow(hwnd_) && pidOf(hwnd_) == pid_) {
        goneSince_ = 0;
        return true;
    }
    if (goneSince_ == 0) {
        goneSince_ = now;
        nextFind_ = 0;
        wgc_.stop();
        dda_.stop();
        log_("game window closed, looking for its replacement");
    }
    if (now >= nextFind_) {
        nextFind_ = now + 0.1;
        struct Find { DWORD pid; HWND best; LONG area; } f{pid_, nullptr, 0};
        EnumWindows([](HWND h, LPARAM p) -> BOOL {
            auto& s = *reinterpret_cast<Find*>(p);
            RECT r;
            if (pidOf(h) != s.pid || !IsWindowVisible(h) || GetWindow(h, GW_OWNER) || !GetClientRect(h, &r))
                return TRUE;
            const LONG a = r.right * r.bottom;
            if (a > s.area) { s.area = a; s.best = h; }
            return TRUE;
        }, reinterpret_cast<LPARAM>(&f));
        if (f.best) {
            hwnd_ = f.best;
            goneSince_ = fillsSince_ = wgcRetryAt_ = 0;
            log_("following the new game window");
            return true;
        }
    }
    if (now - goneSince_ > kWindowGone) ended_ = true;
    return false;
}

void CaptureSwitch::onDdaLoss(double now) {
    ++totalLosses_;
    losses_.push_back(now);
    while (!losses_.empty() && now - losses_.front() > kLossWindow) losses_.pop_front();
    char buf[160];
    snprintf(buf, sizeof buf, "DDA lost (0x%08lX), %zu in the last %.0f s",
             static_cast<unsigned long>(dda_.lastError()), losses_.size(), kLossWindow);
    log_(buf);
    if (losses_.size() >= kLossLimit) {
        ddaBannedUntil_ = now + kBan;
        losses_.clear();
        log_("WARNING: Windows keeps revoking fullscreen capture. Pausing it for 30 s; "
             "the video will freeze unless the game runs borderless.");
        return;
    }
    ddaRetryAt_ = now + (losses_.size() < 5 ? 0.05 : 0.5);
}

bool CaptureSwitch::tickDda(Converter& conv, double now) {
    wgc_.stop();
    const HMONITOR mon = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
    if (dda_.running() && mon != ddaMon_) dda_.stop();
    if (!dda_.running()) {
        if (now < ddaRetryAt_) return false;
        const HRESULT hr = dda_.start(mon);
        ddaMon_ = mon;
        if (hr == DXGI_ERROR_NOT_FOUND || hr == DXGI_ERROR_UNSUPPORTED) {
            log_("DDA is not available on this monitor (rotated, or on another GPU); using WGC");
            ddaBannedUntil_ = now + kBan;
            return false;
        }
        if (FAILED(hr)) {
            onDdaLoss(now);
            return false;
        }
        setActive("DDA (fullscreen)");
    }
    SourceFrame f;
    switch (dda_.poll(f)) {
    case Poll::Lost:
        onDdaLoss(now);
        return false;
    case Poll::None:
        return false;
    case Poll::Fresh:
        break;
    }
    // Checked again after the grab, so a picture of the desktop is never used.
    if (!screenIsOnlyGame()) return false;
    conv.setInput(f);
    return true;
}

bool CaptureSwitch::tickWgc(Converter& conv, double now) {
    dda_.stop();
    if (!wgc_.running()) {
        if (now < wgcRetryAt_) return false;
        if (!wgc_.start(hwnd_)) {
            wgcRetryAt_ = now + 0.5;
            return false;
        }
        setActive("WGC (window)");
    }
    SourceFrame f;
    switch (wgc_.poll(f)) {
    case Poll::Lost:
        wgc_.stop();
        wgcRetryAt_ = now + 0.5;
        return false;
    case Poll::None:
        return false;
    case Poll::Fresh:
        break;
    }
    conv.setInput(f);
    return true;
}

bool CaptureSwitch::tick(Converter& conv) {
    const double now = nowSec();
    if (!followWindow(now)) return false;
    if (mode_ == CaptureMode::Wgc) return tickWgc(conv, now);

    const bool fills = screenIsOnlyGame();
    if (!fills) fillsSince_ = 0;
    else if (fillsSince_ == 0) fillsSince_ = now;

    // Name the window that keeps fullscreen capture off, or it looks like a freeze.
    if (blocker_.empty()) {
        blockedSince_ = 0;
        loggedBlocker_.clear();
    } else {
        if (blockedSince_ == 0) blockedSince_ = now;
        if (now - blockedSince_ > 1.0 && loggedBlocker_ != blocker_) {
            loggedBlocker_ = blocker_;
            log_("fullscreen capture held off by a window on top: " + blocker_);
        }
    }

    if (fills && now - fillsSince_ >= kSettle && now >= ddaBannedUntil_) return tickDda(conv, now);
    if (mode_ == CaptureMode::Dda) {
        dda_.stop();
        return false;
    }
    return tickWgc(conv, now);
}

#include "capture_switch.h"
#include "window_info.h"
#include <dwmapi.h>

static constexpr double kLossWindow = 10.0;  // this many losses in this window = revocation loop
static constexpr size_t kLossLimit = 15;
static constexpr double kBan = 30.0;
static constexpr double kWindowGone = 5.0;
static constexpr int kWgcFailLimit = 10;  // about 5 s of retries

static DWORD pidOf(HWND h) {
    DWORD p = 0;
    GetWindowThreadProcessId(h, &p);
    return p;
}

static std::string classOf(HWND h) {
    char cls[128] = "";
    GetClassNameA(h, cls, sizeof cls);
    return cls;
}

CaptureSwitch::CaptureSwitch(ID3D11Device* dev, HWND hwnd, CaptureMode mode, Log log, Log notice)
    : wgc_(dev), dda_(dev), hwnd_(hwnd), pid_(pidOf(hwnd)), mode_(mode), log_(std::move(log)),
      notice_(std::move(notice)) {
    com_ptr<ID3D11Device> d;
    d.copy_from(dev);
    com_ptr<IDXGIAdapter> a;
    DXGI_ADAPTER_DESC desc;
    check(d.as<IDXGIDevice>()->GetAdapter(a.put()), "GetAdapter");
    check(a->GetDesc(&desc), "GetDesc");
    gpu_ = desc.AdapterLuid;
}

void CaptureSwitch::setActive(const char* name, const std::string& why) {
    if (active_ == name) return;
    if (!active_.empty()) ++switches_;
    active_ = name;
    log_("capture: " + active_ + (why.empty() ? "" : ", " + why));
}

// True only when a picture of the monitor is a picture of the game. Otherwise notOnlyGame_ says why.
bool CaptureSwitch::screenIsOnlyGame() {
    blocker_.clear();
    notOnlyGame_.clear();
    const auto no = [&](std::string why) {
        notOnlyGame_ = std::move(why);
        return false;
    };
    const HWND fg = GetForegroundWindow();
    if (IsIconic(hwnd_)) return no("the game is minimized");
    if (!IsWindowVisible(hwnd_)) return no("the game window is hidden");
    if (!fg) return no("no window has focus");
    if (pidOf(fg) != pid_) return no("another window has focus: " + classOf(fg));

    MONITORINFO mi{sizeof mi};
    if (!GetMonitorInfoW(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST), &mi)) return no("the monitor could not be read");
    RECT wr, cr;
    POINT o{0, 0};
    if (!GetWindowRect(hwnd_, &wr) || !GetClientRect(hwnd_, &cr) || !ClientToScreen(hwnd_, &o))
        return no("the game window could not be read");
    OffsetRect(&cr, o.x, o.y);
    if (!EqualRect(&wr, &mi.rcMonitor) && !EqualRect(&cr, &mi.rcMonitor))
        return no("the game does not fill the monitor");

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
        blocker_ = classOf(w);
        return no("window on top: " + blocker_);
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
            if (pidOf(h) != s.pid || !IsWindowVisible(h) || GetWindow(h, GW_OWNER) || isConsole(h) ||
                !GetClientRect(h, &r))
                return TRUE;
            const LONG a = r.right * r.bottom;
            if (a > s.area) { s.area = a; s.best = h; }
            return TRUE;
        }, reinterpret_cast<LPARAM>(&f));
        if (f.best) {
            hwnd_ = f.best;
            goneSince_ = wgcRetryAt_ = 0;
            wgcFails_ = 0;
            gate_.reset();
            log_("following the new game window");
            return true;
        }
    }
    if (now - goneSince_ > kWindowGone) ended_ = true;
    return false;
}

// HDR can be switched on or off at any time, and differs between monitors.
void CaptureSwitch::updateColor(double now) {
    const HMONITOR mon = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
    if (mon == colorMon_ && now < colorAt_) return;
    colorMon_ = mon;
    colorAt_ = now + 1;
    const DisplayColor c = displays_.colorOf(mon);
    if (c.hdr != color_.hdr) {
        wgc_.stop();  // both start again in the other format
        dda_.stop();
        char buf[120];
        snprintf(buf, sizeof buf, "HDR is on: converting to SDR (white %.0f nits, peak %.0f nits)", c.white, c.peak);
        log_(c.hdr ? buf : "HDR is off");
    }
    color_ = c;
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
        if (notice_)
            notice_("Windows keeps revoking fullscreen capture, so it is paused for 30 s. "
                    "The video will freeze unless the game runs borderless.");
        return;
    }
    ddaRetryAt_ = now + (losses_.size() < 5 ? 0.05 : 0.5);
}

bool CaptureSwitch::tickDda(Converter& conv, double now) {
    timed(switchSec, [&] { wgc_.stop(); });
    const HMONITOR mon = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
    if (dda_.running() && mon != ddaMon_) timed(switchSec, [&] { dda_.stop(); });
    if (!dda_.running()) {
        if (now < ddaRetryAt_) return false;
        const HRESULT hr = timed(switchSec, [&] { return dda_.start(mon, color_.hdr); });
        ddaMon_ = mon;
        if (hr == DXGI_ERROR_NOT_FOUND || hr == DXGI_ERROR_UNSUPPORTED) {
            const auto owner = displays_.adapterFor(mon);
            DXGI_ADAPTER_DESC1 d;
            if (hr == DXGI_ERROR_NOT_FOUND && owner && SUCCEEDED(owner->GetDesc1(&d)) &&
                (d.AdapterLuid.LowPart != gpu_.LowPart || d.AdapterLuid.HighPart != gpu_.HighPart)) {
                otherGpu_ = true;
                return false;
            }
            log_(std::string("DDA is not available here, using WGC: ") + dda_.whyNot());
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
    f.white = color_.white;
    f.peak = color_.peak;
    return conv.setInput(f);
}

// Counts until a picture arrives, so a capture that starts but dies at once is reported too.
void CaptureSwitch::onWgcFail(double now) {
    wgcRetryAt_ = now + 0.5;
    ++wgcFails_;
    if (wgcFails_ == 1) log_("WGC failed, retrying: " + wgc_.whyNot());
    if (wgcFails_ != kWgcFailLimit) return;
    log_("WARNING: WGC failed " + std::to_string(wgcFails_) + " times in a row, still retrying: " + wgc_.whyNot());
    if (notice_)
        notice_("Window capture keeps failing, so no new video is being recorded. "
                "Still retrying; details are in ClipsAndSnips.log.");
}

bool CaptureSwitch::tickWgc(Converter& conv, double now) {
    timed(switchSec, [&] { dda_.stop(); });
    if (!wgc_.running()) {
        if (now < wgcRetryAt_) return false;
        if (!timed(switchSec, [&] { return wgc_.start(hwnd_, color_.hdr); })) {
            onWgcFail(now);
            return false;
        }
        setActive("WGC (window)", notOnlyGame_);
    }
    SourceFrame f;
    switch (wgc_.poll(f)) {
    case Poll::Lost:
        timed(switchSec, [&] { wgc_.stop(); });
        onWgcFail(now);
        return false;
    case Poll::None:
        return false;
    case Poll::Fresh:
        wgcFails_ = 0;
        break;
    }
    f.white = color_.white;
    f.peak = color_.peak;
    return conv.setInput(f);
}

bool CaptureSwitch::tick(Converter& conv) {
    const double now = nowSec();
    if (!followWindow(now)) return false;
    timed(colorSec, [&] { updateColor(now); });
    if (mode_ == CaptureMode::Wgc) return tickWgc(conv, now);

    const bool steady = gate_.update(screenIsOnlyGame(), now);

    // Name the window that keeps fullscreen capture off, or it looks like a freeze.
    // Once each, because some overlays come and go all the time.
    if (blocker_.empty()) {
        blockedSince_ = 0;
    } else {
        if (blockedSince_ == 0) blockedSince_ = now;
        if (now - blockedSince_ > 1.0 && loggedBlockers_.insert(blocker_).second)
            log_("fullscreen capture held off by a window on top: " + blocker_);
    }

    if (steady && now >= ddaBannedUntil_) return tickDda(conv, now);
    if (mode_ == CaptureMode::Dda) {
        if (dda_.running() && !notOnlyGame_.empty()) log_("DDA stopped, " + notOnlyGame_);
        dda_.stop();
        return false;
    }
    return tickWgc(conv, now);
}

// The app: a tray icon that buffers whichever game is in front.
#include "browser_ui.h"
#include "chime.h"
#include "clip_library.h"
#include "config.h"
#include "ff.h"
#include "game_detect.h"
#include "hotkey.h"
#include "recorder_link.h"
#include "resource.h"
#include "session.h"
#include "sleep_watch.h"
#include "text.h"
#include "window_info.h"
#include <algorithm>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <share.h>
#include <shellapi.h>
#include <thread>

#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' " \
                        "processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace fs = std::filesystem;

static constexpr UINT WM_TRAY = WM_APP + 1;
static constexpr UINT WM_SAVED = WM_APP + 2;    // lParam: SavedClip*
static constexpr UINT WM_ENDED = WM_APP + 3;    // wParam: SessionEnd, lParam: std::string*, empty = no error
static constexpr UINT WM_READY = WM_APP + 4;
static constexpr UINT WM_FALLBACK = WM_APP + 5; // clips go to the Videos folder instead
static constexpr UINT WM_NOTICE = WM_APP + 6;   // lParam: std::string*
static constexpr int kHotkeyId = 1;
static constexpr SIZE kSmallest{640, 360};      // smaller windows are splash screens and dialogs
static constexpr double kRetryAfter = 30;

struct SavedClip {
    fs::path file, root;  // no file = the save failed
    std::wstring game, exe;
};

// What is being recorded, or should be.
struct Target {
    HWND hwnd = nullptr;
    DWORD pid = 0;
    std::wstring path, exe, game;
    SIZE size{};
    bool manual = false;
};

static std::wstring gigabytes(int64_t bytes) {
    wchar_t buf[32];
    swprintf_s(buf, L"%.1f GB", double(bytes) / (1024.0 * 1024 * 1024));
    return buf;
}

// & marks a shortcut letter in menus.
static std::wstring menuText(std::wstring s, size_t max = 60) {
    if (s.size() > max) s = s.substr(0, max - 1) + L"\x2026";
    for (size_t i = 0; (i = s.find(L'&', i)) != std::wstring::npos; i += 2) s.insert(i, 1, L'&');
    return s;
}

static HICON dotIcon(COLORREF color) {
    const int n = GetSystemMetrics(SM_CXSMICON);
    BITMAPINFO bi{};
    bi.bmiHeader = {sizeof bi.bmiHeader, n, -n, 1, 32, BI_RGB, 0, 0, 0, 0, 0};
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bmp) return LoadIconW(nullptr, IDI_APPLICATION);
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            // White ring around a coloured dot, readable on light and dark taskbars.
            const double r = std::hypot(x + 0.5 - n / 2.0, y + 0.5 - n / 2.0) / (n / 2.0), px = 2.0 / n;
            const double alpha = std::clamp((1.0 - r) / px, 0.0, 1.0), dot = std::clamp((0.72 - r) / px + 0.5, 0.0, 1.0);
            const auto mix = [&](BYTE c) { return DWORD((255 + (c - 255) * dot) * alpha); };
            static_cast<DWORD*>(bits)[y * n + x] = DWORD(255 * alpha) << 24 | mix(GetRValue(color)) << 16 |
                                                   mix(GetGValue(color)) << 8 | mix(GetBValue(color));
        }
    const std::vector<BYTE> zero(size_t((n + 15) / 16 * 2 * n));
    HBITMAP mask = CreateBitmap(n, n, 1, 1, zero.data());
    ICONINFO ii{TRUE, 0, 0, mask, bmp};
    HICON icon = CreateIconIndirect(&ii);
    DeleteObject(bmp);
    DeleteObject(mask);
    return icon;
}

struct RenameDialog {
    std::wstring prompt, name;
    std::vector<std::wstring> games;
    size_t existing = 0;
    bool move = true;

    bool show(HWND owner) {
        return DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_RENAME), owner, proc, LPARAM(this)) == IDOK;
    }
    static INT_PTR CALLBACK proc(HWND h, UINT m, WPARAM w, LPARAM l) {
        if (m == WM_INITDIALOG) {
            SetWindowLongPtrW(h, DWLP_USER, l);
            const auto& d = *reinterpret_cast<RenameDialog*>(l);
            SetDlgItemTextW(h, IDC_PROMPT, d.prompt.c_str());
            for (const auto& g : d.games) SendDlgItemMessageW(h, IDC_NAME, CB_ADDSTRING, 0, LPARAM(g.c_str()));
            SetDlgItemTextW(h, IDC_NAME, d.name.c_str());
            SetDlgItemTextW(h, IDC_MOVE, (L"Also move existing clips from this app (" + std::to_wstring(d.existing) + L")").c_str());
            CheckDlgButton(h, IDC_MOVE, d.existing ? BST_CHECKED : BST_UNCHECKED);
            EnableWindow(GetDlgItem(h, IDC_MOVE), d.existing > 0);
            SetFocus(GetDlgItem(h, IDC_NAME));
            return FALSE;
        }
        if (m != WM_COMMAND) return FALSE;
        if (LOWORD(w) == IDCANCEL) EndDialog(h, IDCANCEL);
        if (LOWORD(w) == IDOK) {
            auto& d = *reinterpret_cast<RenameDialog*>(GetWindowLongPtrW(h, DWLP_USER));
            wchar_t buf[128];
            GetDlgItemTextW(h, IDC_NAME, buf, 128);
            std::wstring s = buf;
            while (!s.empty() && s.back() == L' ') s.pop_back();
            while (!s.empty() && s.front() == L' ') s.erase(0, 1);
            if (s.empty()) {
                MessageBeep(MB_ICONWARNING);
                return TRUE;
            }
            d.name = s;
            d.move = IsDlgButtonChecked(h, IDC_MOVE) == BST_CHECKED;
            EndDialog(h, IDOK);
        }
        return TRUE;
    }
};

class App {
public:
    explicit App(HINSTANCE inst) {
        wchar_t buf[MAX_PATH * 4];
        buf[std::min(GetModuleFileNameW(nullptr, buf, DWORD(std::size(buf))), DWORD(std::size(buf) - 1))] = 0;
        dir_ = fs::path(buf).parent_path();
        config_.emplace(dir_ / L"config.json");
        openLog();
        taskbarCreated_ = RegisterWindowMessageW(L"TaskbarCreated");
        idle_ = dotIcon(RGB(130, 130, 130));
        live_ = dotIcon(RGB(220, 40, 40));

        WNDCLASSW wc{};
        wc.lpfnWndProc = [](HWND h, UINT m, WPARAM w, LPARAM l) -> LRESULT {
            auto* app = reinterpret_cast<App*>(GetWindowLongPtrW(h, GWLP_USERDATA));
            return app ? app->handle(h, m, w, l) : DefWindowProcW(h, m, w, l);
        };
        wc.hInstance = inst;
        wc.lpszClassName = kRecorderClass;
        RegisterClassW(&wc);
        // A hidden normal window: message-only ones miss the taskbar and shutdown broadcasts.
        wnd_ = CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, kAppName, WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, inst, nullptr);
        if (!wnd_) throw std::runtime_error("can't create the tray window");
        SetWindowLongPtrW(wnd_, GWLP_USERDATA, LONG_PTR(this));
        if (!link_.ok()) log("no shared memory, so the window can't show what is being recorded");
        addIcon();
        detector_.scan();
        scanned_ = nowSec();
        loadConfig(true);
        SetTimer(wnd_, 1, 1000, nullptr);
        // Laptops with modern standby only tell programs that ask.
        power_ = RegisterSuspendResumeNotification(wnd_, DEVICE_NOTIFY_WINDOW_HANDLE);
    }

    ~App() {
        shutdown();
        if (power_) UnregisterSuspendResumeNotification(power_);
        SetWindowLongPtrW(wnd_, GWLP_USERDATA, 0);
        DestroyWindow(wnd_);
        DestroyIcon(idle_);
        DestroyIcon(live_);
        if (log_) fclose(log_);
    }

private:
    // ---- log and notifications

    void openLog() {
        const fs::path p = dir_ / L"ClipsAndSnips.log";
        std::error_code ec;
        if (const auto size = fs::file_size(p, ec); !ec && size > 2'000'000) {
            fs::path old = p;
            old += L".old";
            MoveFileExW(p.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING);
        }
        log_ = _wfsopen(p.c_str(), L"ab", _SH_DENYWR);
        log("started");
    }

    void log(const std::string& s) {
        if (!log_) return;
        SYSTEMTIME t;
        GetLocalTime(&t);
        const std::lock_guard lock(logMutex_);
        fprintf(log_, "%04d-%02d-%02d %02d:%02d:%02d.%03d  %s\r\n", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute,
                t.wSecond, t.wMilliseconds, s.c_str());
        fflush(log_);
    }

    NOTIFYICONDATAW iconData() const {
        NOTIFYICONDATAW n{sizeof n};
        n.hWnd = wnd_;
        n.uID = 1;
        return n;
    }

    void addIcon() {
        auto n = iconData();
        n.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
        n.uCallbackMessage = WM_TRAY;
        n.hIcon = idle_;
        wcscpy_s(n.szTip, kAppName);
        Shell_NotifyIconW(NIM_ADD, &n);
        n.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &n);
        shown_.clear();
    }

    // What the window shows. The buffer's numbers come in once a second.
    void publish() {
        RecorderState s;
        if (const auto& t = active_ ? active_ : resume_) {
            s.phase = !active_ ? RecorderState::Interrupted : stop_ ? RecorderState::Stopping
                      : ready_ ? RecorderState::Buffering : RecorderState::Starting;
            s.manual = t->manual;
            s.hwnd = t->hwnd;
            s.game = t->game;
            s.path = t->path;
            wchar_t title[256];
            s.title.assign(title, GetWindowTextW(t->hwnd, title, 256));
        }
        if (s.phase == RecorderState::Buffering) {
            s.bufferUsed = bufferUsed_;
            s.bufferSize = bufferSize_;
            s.bufferSeconds = bufferSeconds_;
            s.bufferKeep = bufferKeep_;
        }
        link_.publish(s);
    }

    void updateIcon() {
        publish();
        const std::wstring tip = kAppName + (L": " + status());
        if (tip == shown_) return;
        shown_ = tip;
        auto n = iconData();
        n.uFlags = NIF_ICON | NIF_TIP | NIF_SHOWTIP;
        n.hIcon = ready_ ? live_ : idle_;
        wcsncpy_s(n.szTip, tip.c_str(), _TRUNCATE);
        Shell_NotifyIconW(NIM_MODIFY, &n);
    }

    void notify(const std::wstring& text, bool problem = true) {
        log((problem ? "NOTICE: " : "") + utf8(text));
        auto n = iconData();
        n.uFlags = NIF_INFO;
        n.dwInfoFlags = (problem ? NIIF_WARNING : NIIF_INFO) | NIIF_NOSOUND;
        wcscpy_s(n.szInfoTitle, kAppName);
        wcsncpy_s(n.szInfo, text.c_str(), _TRUNCATE);
        Shell_NotifyIconW(NIM_MODIFY, &n);
    }

    std::wstring status() const {
        if (!active_) return L"waiting for a game";
        return (ready_ ? L"buffering " : L"starting ") + active_->game;
    }

    // ---- settings

    void loadConfig(bool first) {
        Config next;
        try {
            next = config_->load();
        } catch (const std::exception& e) {
            notify(L"config.json: " + wide(e.what()) + (first ? L". Using the defaults." : L". Keeping the previous settings."));
            if (!first) return;
        }
        apply(std::move(next), first);
    }

    void apply(Config next, bool first) {
        const Config old = std::exchange(cfg_, std::move(next));
        if (first || old.hotkey != cfg_.hotkey) registerHotkey();
        if (first || old.clipFolder != cfg_.clipFolder) {
            {
                const std::lock_guard lock(shared_);
                wantedRoot_ = cfg_.clipFolder.empty() ? fs::path() : (dir_ / cfg_.clipFolder).lexically_normal();
                toldFallback_ = false;
            }
            try {
                openLibrary(usableRoot());
            } catch (const std::exception& e) {
                notify(L"No usable clip folder: " + wide(e.what()));
            }
        }
        if (first) return;
        log("settings changed");
        if (old.storageLimitGB != cfg_.storageLimitGB) toldOver_ = false;
        resolved_.clear();
        if (resume_ && cfg_.ignores(resume_->path) && !old.ignores(resume_->path)) resume_.reset();
        if (active_) {
            // Ignoring a program also ends a recording of it that was started by hand.
            if (cfg_.ignores(active_->path) && !old.ignores(active_->path)) {
                stopRecording();
            } else if (const auto g = active_->manual ? manualName(active_->path) : detector_.resolve(active_->path, cfg_)) {
                setGame(*g);
                if (!old.recordsLike(cfg_)) restartWith(refreshed(*active_));
            } else {
                stopRecording();
            }
        }
        updateIcon();
    }

    // Applies a change made in the menu, and any the window made since the last look.
    bool change(const std::function<void(Config&)>& edit) {
        Config next;
        try {
            next = config_->update(edit);
        } catch (const std::exception& e) {
            notify(L"Settings not saved: " + wide(e.what()));
            return false;
        }
        apply(std::move(next), false);
        return true;
    }

    void registerHotkey() {
        UnregisterHotKey(wnd_, kHotkeyId);
        rawHotkey_.set({});
        const Hotkey hk = Hotkey::parse(cfg_.hotkey);
        const bool registered = RegisterHotKey(wnd_, kHotkeyId, hk.mods | MOD_NOREPEAT, hk.vk);
        if (!registered) log("hotkey: not registered, error " + std::to_string(GetLastError()));
        // Raw input still arrives when another program owns the hotkey, or when a game
        // switches off other programs' hotkeys while it is in front.
        const RAWINPUTDEVICE keyboard{0x01, 0x06, RIDEV_INPUTSINK, wnd_};
        const bool raw = RegisterRawInputDevices(&keyboard, 1, sizeof keyboard);
        if (raw) rawHotkey_.set(hk);
        else log("hotkey: no raw input, error " + std::to_string(GetLastError()));
        if (!registered)
            notify(L"Another program already uses " + cfg_.hotkey +
                   (raw ? L". Clips and Snips still saves clips with it, but the other program may react too."
                        : L". Choose another hotkey in Settings."));
    }

    void onRawInput(HRAWINPUT input) {
        RAWINPUT r;
        UINT size = sizeof r;
        if (GetRawInputData(input, RID_INPUT, &r, &size, sizeof(RAWINPUTHEADER)) == UINT(-1)) return;
        if (r.header.dwType != RIM_TYPEKEYBOARD) return;
        const auto held = [](int vk) { return GetAsyncKeyState(vk) < 0; };
        const UINT mods = (held(VK_CONTROL) ? MOD_CONTROL : 0) | (held(VK_MENU) ? MOD_ALT : 0) |
                          (held(VK_SHIFT) ? MOD_SHIFT : 0) | (held(VK_LWIN) || held(VK_RWIN) ? MOD_WIN : 0);
        if (rawHotkey_.pressed(r.data.keyboard.VKey, !(r.data.keyboard.Flags & RI_KEY_BREAK), mods)) onHotkey("raw input");
    }

    // One press usually arrives both ways; it saves one clip.
    void onHotkey(const char* how) {
        log(std::string("hotkey: pressed, from ") + how);
        const LONG at = GetMessageTime();
        const LONG since = LONG(DWORD(at) - DWORD(pressedAt_));
        if (pressed_ && since > -150 && since < 150) return;
        pressed_ = true;
        pressedAt_ = at;
        requestSave();
    }

    // ---- clip folder. usableRoot runs on the saving thread too.

    fs::path usableRoot() {
        const std::lock_guard lock(shared_);
        std::error_code ec;
        if (!wantedRoot_.empty()) {
            fs::create_directories(wantedRoot_, ec);
            if (fs::is_directory(wantedRoot_, ec)) {
                toldFallback_ = false;
                return wantedRoot_;
            }
            if (!toldFallback_) PostMessageW(wnd_, WM_FALLBACK, 0, 0);
            toldFallback_ = true;
        }
        const fs::path videos = ClipLibrary::defaultFolder();
        fs::create_directories(videos);
        return videos;
    }

    void openLibrary(const fs::path& root) {
        if (library_ && library_->root() == root) return;
        library_.reset();
        library_ = std::make_unique<ClipLibrary>(root);
        log("clip folder: " + utf8(root.native()));
        if (library_->damaged())
            notify(L"The clip index was damaged and has been set aside. Older clips are safe but no longer managed.");
    }

    // ---- recording

    void setGame(const std::wstring& game) {
        active_->game = game;
        const std::lock_guard lock(shared_);
        game_ = game;
    }

    std::wstring manualName(const std::wstring& path) const {
        if (const AppRule* r = cfg_.rule(path); r && !r->ignore) return r->name;
        if (const auto g = detector_.resolve(path, cfg_)) return *g;
        return GameDetector::describe(path);
    }

    static Target refreshed(Target t) {
        t.size = pictureSize(t.hwnd);
        return t;
    }

    void startRecording(const Target& t) {
        if (worker_.joinable()) worker_.join();
        active_ = t;
        resume_.reset();
        setGame(t.game);
        stop_ = ready_ = saveWanted_ = false;
        bufferUsed_ = bufferSize_ = 0;
        bufferSeconds_ = bufferKeep_ = 0;
        log("recording " + utf8(t.game) + " (" + utf8(t.path) + "), " + std::to_string(t.size.cx) + "x" +
            std::to_string(t.size.cy) + (t.manual ? ", chosen by hand" : ""));

        SessionOptions opt;
        opt.hwnd = t.hwnd;
        opt.video.width = t.size.cx;
        opt.video.height = t.size.cy;
        opt.video.fps = cfg_.fps;
        opt.video.bitrate = int64_t(cfg_.bitrateMbps * 1e6);
        opt.video.force = utf8(cfg_.encoder);
        if (cfg_.recordCodec == L"av1") opt.video.prefer = "av1";
        opt.capture = cfg_.capture == L"wgc" ? CaptureMode::Wgc : cfg_.capture == L"dda" ? CaptureMode::Dda : CaptureMode::Auto;
        opt.audio = cfg_.audio;
        opt.mic = cfg_.microphone;
        opt.keep = cfg_.bufferSeconds;

        // One clip is written at a time, so these two callbacks can share it.
        auto clip = std::make_shared<SavedClip>();
        clip->exe = t.path;
        SessionHooks hooks;
        hooks.log = [this](const std::string& s) { log(s); };
        hooks.notice = [this](const std::string& s) {
            auto* text = new std::string(s);
            if (!PostMessageW(wnd_, WM_NOTICE, 0, LPARAM(text))) delete text;
        };
        hooks.takeSave = [this] { return saveWanted_.exchange(false); };
        hooks.newClip = [this, clip] {
            clip->root = usableRoot();
            {
                const std::lock_guard lock(shared_);
                clip->game = game_;
            }
            return ClipLibrary::newClipPath(clip->root, clip->game);
        };
        hooks.saved = [this, clip](const fs::path& file) {
            auto* done = new SavedClip(*clip);
            done->file = file;
            if (!PostMessageW(wnd_, WM_SAVED, 0, LPARAM(done))) delete done;
        };
        hooks.ready = [this] {
            ready_ = true;
            PostMessageW(wnd_, WM_READY, 0, 0);
        };
        hooks.buffer = [this](const BufferUse& b) {
            bufferUsed_ = int64_t(b.used);
            bufferSize_ = int64_t(b.size);
            bufferSeconds_ = b.seconds;
            bufferKeep_ = b.keep;
        };
        worker_ = std::thread([this, opt, hooks] {
            std::string error;
            SessionEnd how = SessionEnd::Done;
            try {
                winrt::init_apartment();
                how = runSession(opt, hooks, stop_);
            } catch (const winrt::hresult_error& e) {
                error = winrt::to_string(e.message());
            } catch (const std::exception& e) {
                error = e.what();
            }
            ready_ = false;
            auto* text = new std::string(error);
            if (!PostMessageW(wnd_, WM_ENDED, WPARAM(how), LPARAM(text))) delete text;
        });
        updateIcon();
    }

    void stopRecording() {
        next_.reset();
        resume_.reset();
        stop_ = true;
    }

    // A running session first finishes any clip it is saving; onEnded goes on.
    void restartWith(const Target& t) {
        if (!active_) return startRecording(t);
        next_ = t;
        stop_ = true;
    }

    // The window asks for this one, or for none in particular. What is already
    // being recorded goes on, buffer and all, if that is still the right one.
    void captureFor(HWND h) {
        if (closed_) return;
        const auto byHand = [](const std::optional<Target>& t) { return t && t->manual; };
        const bool running = active_ && !stop_;
        if (!h) {
            if (!byHand(active_) && !byHand(next_) && !byHand(resume_)) return;
            log("the window asks for automatic capture");
            if (running && gameFor(active_->path)) active_->manual = false;
            else stopRecording();
        } else if (running && active_->hwnd == h) {
            active_->manual = true;
        } else {
            const Win w = describeWindow(h);
            if (!IsWindow(h) || w.path.empty() || w.pid == GetCurrentProcessId())
                return notify(L"That window can't be recorded. It may have closed.");
            log("the window asks for " + utf8(w.exe));
            restartWith({h, w.pid, w.path, w.exe, manualName(w.path), pictureSize(h), true});
        }
        updateIcon();
    }

    void onEnded(const std::string& error, SessionEnd how) {
        if (worker_.joinable()) worker_.join();
        const Target was = *active_;
        active_.reset();
        if (!error.empty() && !stop_ && IsWindow(was.hwnd)) {
            failedPid_ = was.pid;
            retryAt_ = nowSec() + kRetryAfter;
            notify(L"Can't record " + was.game + L": " + wide(error));
        }
        if (how == SessionEnd::Interrupted && !stop_) {
            const double now = nowSec();
            while (!interruptions_.empty() && now - interruptions_.front() > 120) interruptions_.pop_front();
            interruptions_.push_back(now);
            resume_ = was;
            const bool often = interruptions_.size() > 3;
            resumeAt_ = now + (often ? kRetryAfter : 2);
            if (often) notify(was.game + L" keeps being interrupted. Trying again in 30 s; details are in ClipsAndSnips.log.");
        }
        log("stopped recording " + utf8(was.game));
        if (const auto next = std::exchange(next_, std::nullopt); next && IsWindow(next->hwnd)) startRecording(*next);
        updateIcon();
    }

    // ---- sleep

    void onSuspend() {
        if (suspended_) return;
        log("the PC is going to sleep");
        suspended_ = true;
        suspendedAt_ = awakeSec();
        if (!active_) return;
        if (next_) resume_ = std::exchange(next_, std::nullopt);
        else if (!stop_) resume_ = active_;
        stop_ = true;  // a clip being saved is still finished, now or after waking
    }

    void onResume() {
        if (!suspended_) return;
        log("the PC is awake");
        suspended_ = false;
        steady_ = 0;
        resumeAt_ = nowSec() + 3;  // the GPU and monitors need a moment
    }

    // Goes on with what sleep or a GPU reset interrupted. False = nothing else may start yet.
    bool resumeRecording() {
        if (suspended_ && awakeSec() - suspendedAt_ > 60) onResume();  // it never slept after all
        if (suspended_) return false;
        if (!resume_) return true;
        if (active_ || nowSec() < resumeAt_) return false;
        Target t = *std::exchange(resume_, std::nullopt);
        DWORD pid = 0;
        GetWindowThreadProcessId(t.hwnd, &pid);
        const auto game = t.manual ? manualName(t.path) : gameFor(t.path);
        if (pid != t.pid || !game) return true;
        t.game = *game;
        startRecording(refreshed(t));
        return false;
    }

    std::optional<std::wstring> gameFor(const std::wstring& path) {
        if (const auto known = resolved_.find(path); known != resolved_.end()) return known->second;
        auto g = detector_.resolve(path, cfg_);
        // Perhaps installed since the last look.
        if (!g && nowSec() - scanned_ > 60) {
            detector_.scan();
            scanned_ = nowSec();
            g = detector_.resolve(path, cfg_);
        }
        if (g) resolved_[path] = g;
        else if (path != lastUnknown_) log("not a known game: " + utf8(lastUnknown_ = path));
        return g;
    }

    // Once a second: is there a game in front that should be recorded instead?
    void lookForGame() {
        if (active_ && active_->manual) return;
        if (active_ && stop_) return;
        HWND h = GetForegroundWindow();
        if (h) h = GetAncestor(h, GA_ROOTOWNER);
        if (!h || !IsWindowVisible(h) || IsIconic(h) || isConsole(h)) return void(steady_ = 0);
        const Win w = describeWindow(h);
        if (w.pid == GetCurrentProcessId() || w.path.empty()) return void(steady_ = 0);
        const auto game = gameFor(w.path);
        const SIZE size = pictureSize(h);
        if (!game || size.cx < kSmallest.cx || size.cy < kSmallest.cy) return void(steady_ = 0);
        if (w.pid == failedPid_ && nowSec() < retryAt_) return;

        // The same window at the same size for a moment: not a splash screen
        // or a fullscreen switch halfway through.
        if (h != front_ || size.cx != frontSize_.cx || size.cy != frontSize_.cy) steady_ = 0;
        front_ = h;
        frontSize_ = size;
        if (++steady_ < 3) return;

        const Target t{h, w.pid, w.path, w.exe, *game, size, false};
        if (!active_) return startRecording(t);
        const auto area = [](SIZE s) { return int64_t(s.cx) * s.cy; };
        const bool bigger = area(size) > area(active_->size) * 11 / 10;
        const bool oldGone = !IsWindow(active_->hwnd) || !IsWindowVisible(active_->hwnd);
        if (w.pid == active_->pid) {
            // The recording follows a recreated window by itself. It only starts
            // over when its picture is now too small, or the old window is just hidden.
            if (bigger || (h != active_->hwnd && IsWindow(active_->hwnd) && oldGone)) {
                log("the game window changed, starting over at its new size");
                restartWith(t);
            } else {
                active_->hwnd = h;
            }
            return;
        }
        // A launcher or tool of the same game doesn't take over from the game.
        if (t.game == active_->game && !bigger && !oldGone) return;
        log("another game is in front");
        restartWith(t);
    }

    // ---- saving

    void requestSave() {
        if (ready_) {
            saveWanted_ = true;
            return;
        }
        log("save asked for, but nothing is being buffered");
        if (cfg_.saveSound) playFailed();
    }

    void onSaved(const SavedClip& c) {
        if (c.file.empty()) {
            if (cfg_.saveSound) playFailed();
            notify(L"The clip was not saved. Details are in ClipsAndSnips.log.");
            return;
        }
        if (cfg_.saveSound) playSaved();
        try {
            openLibrary(c.root);
            library_->add(c.file, c.game, c.exe);
            enforceLimit(c.file.lexically_relative(c.root));
        } catch (const std::exception& e) {
            notify(L"The clip is saved, but the clip index isn't: " + wide(e.what()));
        }
    }

    void enforceLimit(const std::wstring& justSaved) {
        const int64_t limit = cfg_.storageLimitBytes();
        if (limit <= 0) return;
        const auto p = library_->prune(limit, justSaved);
        for (const auto& f : p.deleted) log("storage limit: deleted " + utf8(f));
        for (const auto& f : p.inUse) log("storage limit: in use, will try again after the next save: " + utf8(f));
        const auto u = library_->usage();
        const bool over = p.starsOverLimit || (p.inUse.empty() && u.total > limit);
        if (p.starsOverLimit)
            notify(L"Starred clips alone use " + gigabytes(u.starred) + L", over the limit of " + gigabytes(limit) +
                   L". Nothing was deleted.");
        else if (over && !toldOver_)
            notify(L"Clips use " + gigabytes(u.total) + L", over the limit, with nothing left that may be deleted.");
        toldOver_ = over;
    }

    // ---- menu

    void setLimit(double gb) {
        if (gb > 0 && library_) {
            Config c;
            c.storageLimitGB = gb;
            const auto p = library_->prune(c.storageLimitBytes(), L"", true);
            if (!p.deleted.empty()) {
                const std::wstring text = L"Your clips already use " + gigabytes(library_->usage().total) +
                    L". After the next save, the oldest " + std::to_wstring(p.deleted.size()) +
                    L" unstarred clip(s) or more will be permanently deleted, not moved to the Recycle Bin.\n\nSet this limit?";
                if (MessageBoxW(wnd_, text.c_str(), kAppName, MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2 | MB_SETFOREGROUND) != IDYES)
                    return;
            }
        }
        change([&](Config& c) { c.storageLimitGB = gb; });
    }

    void rename(const std::wstring& path, const std::wstring& exe, const std::wstring& game) {
        RenameDialog d;
        d.prompt = L"File clips from " + exe + L" under this game, now and from now on:";
        d.name = game;
        d.games = library_ ? library_->games() : std::vector<std::wstring>();
        for (const auto& r : cfg_.apps)
            if (!r.ignore && std::find(d.games.begin(), d.games.end(), r.name) == d.games.end()) d.games.push_back(r.name);
        d.existing = library_ ? library_->countElsewhere(path, L"") : 0;
        if (!d.show(wnd_)) return;
        if (!change([&](Config& c) { c.setRule({path, d.name, false}); })) return;
        log("renamed " + utf8(exe) + " to " + utf8(d.name));
        if (!d.move || !library_) return;
        try {
            const auto m = library_->moveTo(path, d.name);
            log("moved " + std::to_string(m.moved) + " clip(s), " + std::to_string(m.failed) + " failed");
            if (m.failed) notify(std::to_wstring(m.failed) + L" clip(s) are in use and stayed where they were.");
        } catch (const std::exception& e) {
            notify(L"Moving the clips failed: " + wide(e.what()));
        }
    }

    // A process of its own: its memory goes when it closes, and it can't take the buffer down.
    // If one is already open, the new process brings that to the front instead.
    void openWindow() {
        wchar_t exe[MAX_PATH * 4];
        exe[std::min(GetModuleFileNameW(nullptr, exe, DWORD(std::size(exe))), DWORD(std::size(exe) - 1))] = 0;
        if (INT_PTR(ShellExecuteW(nullptr, L"open", exe, L"--browse", dir_.c_str(), SW_SHOWNORMAL)) <= 32)
            notify(L"The clip browser didn't start.");
    }

    void showMenu(POINT at) {
        std::vector<std::function<void()>> actions;
        const auto add = [&](HMENU m, const std::wstring& text, std::function<void()> f, bool checked = false) {
            UINT flags = MF_STRING | (checked ? MF_CHECKED : 0);
            if (!f) flags |= MF_GRAYED;
            actions.push_back(std::move(f));
            AppendMenuW(m, flags, actions.size(), text.c_str());
        };
        const auto line = [](HMENU m) { AppendMenuW(m, MF_SEPARATOR, 0, nullptr); };
        const auto sub = [](HMENU m, HMENU child, const std::wstring& text) {
            AppendMenuW(m, MF_POPUP, UINT_PTR(child), text.c_str());
        };
        const HMENU menu = CreatePopupMenu();
        try {
            if (library_) library_->refresh();  // the clip browser may have changed stars
        } catch (const std::exception& e) {
            log(std::string("clip index not refreshed: ") + e.what());
        }
        const auto last = library_ ? library_->last() : std::nullopt;

        std::wstring head = status();
        head[0] = wchar_t(towupper(head[0]));
        add(menu, menuText(head), nullptr);
        line(menu);
        add(menu, L"Save clip\t" + cfg_.hotkey, ready_ ? std::function<void()>([this] { requestSave(); }) : nullptr);
        if (last)
            add(menu, L"Star last clip (" + menuText(fs::path(last->file).stem()) + L")", [this, c = *last] {
                try {
                    library_->setStarred(c.file, !c.starred);
                    log((c.starred ? "unstarred " : "starred ") + utf8(c.file));
                } catch (const std::exception& e) {
                    notify(L"Star not saved: " + wide(e.what()));
                }
            }, last->starred);
        else add(menu, L"Star last clip", nullptr);
        add(menu, L"Browse clips\x2026", [this] { openWindow(); });
        add(menu, L"Open clip folder", library_ ? std::function<void()>([this] {
            ShellExecuteW(nullptr, L"open", library_->root().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }) : nullptr);
        line(menu);

        // With no game running, the last clip's app is the one to correct.
        std::wstring path = active_ ? active_->path : last ? last->exe : L"";
        const std::wstring game = active_ ? active_->game : last ? last->game : L"", exe = fs::path(path).filename();
        if (!path.empty()) {
            add(menu, L"Rename / reassign " + menuText(game, 40) + L"\x2026", [=, this] { rename(path, exe, game); });
            add(menu, L"Ignore this app (" + menuText(exe, 40) + L")", [=, this] {
                change([&](Config& c) { c.setRule({path, L"", true}); });
                if (active_ && active_->path == path) stopRecording();
            });
        } else {
            add(menu, L"Rename / reassign\x2026", nullptr);
            add(menu, L"Ignore this app", nullptr);
        }
        const HMENU ignored = CreatePopupMenu();
        for (const auto& r : cfg_.apps)
            if (r.ignore)
                add(ignored, L"Stop ignoring " + menuText(fs::path(r.exe).filename()),
                    [this, e = r.exe] { change([&](Config& c) { c.removeRule(e); }); });
        if (!GetMenuItemCount(ignored)) add(ignored, L"None", nullptr);
        sub(menu, ignored, L"Ignored apps");

        const HMENU windows = CreatePopupMenu();
        const bool manual = active_ && active_->manual;
        add(windows, L"Automatic (games only)", [this, manual] { if (manual) stopRecording(); }, !manual);
        line(windows);
        for (const auto& w : listWindows()) {
            if (w.pid == GetCurrentProcessId() || w.path.empty()) continue;
            add(windows, menuText(w.title, 50) + L"  (" + menuText(w.exe, 30) + L")", [this, w] {
                if (!IsWindow(w.hwnd)) return;
                restartWith({w.hwnd, w.pid, w.path, w.exe, manualName(w.path), pictureSize(w.hwnd), true});
            }, manual && w.hwnd == active_->hwnd);
        }
        sub(menu, windows, L"Capture this window");
        line(menu);

        const HMENU limits = CreatePopupMenu();
        if (library_) {
            const auto u = library_->usage();
            add(limits, L"Using " + gigabytes(u.total) + L", " + gigabytes(u.starred) + L" of it starred", nullptr);
            line(limits);
        }
        add(limits, L"Off (never delete)", [this] { setLimit(0); }, cfg_.storageLimitGB == 0);
        std::vector<double> sizes{10, 25, 50, 100, 250, 500};
        if (cfg_.storageLimitGB > 0) sizes.push_back(cfg_.storageLimitGB);
        std::sort(sizes.begin(), sizes.end());
        sizes.erase(std::unique(sizes.begin(), sizes.end()), sizes.end());
        for (const double gb : sizes) {
            wchar_t text[48];
            swprintf_s(text, L"%g GB", gb);
            add(limits, text, [this, gb] { setLimit(gb); }, cfg_.storageLimitGB == gb);
        }
        sub(menu, limits, L"Storage limit");
        add(menu, L"Save sound", [this] { change([](Config& c) { c.saveSound = !c.saveSound; }); }, cfg_.saveSound);
        add(menu, L"Edit config.json", [this] {
            ShellExecuteW(nullptr, L"open", L"notepad.exe", (L"\"" + config_->path().native() + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
        });
        line(menu);
        add(menu, L"Exit", [this] { PostQuitMessage(0); });

        SetForegroundWindow(wnd_);  // or the menu won't close on a click elsewhere
        const UINT flags = TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON | (GetSystemMetrics(SM_MENUDROPALIGNMENT) ? TPM_RIGHTALIGN : 0);
        const auto picked = size_t(TrackPopupMenuEx(menu, flags, at.x, at.y, wnd_, nullptr));
        PostMessageW(wnd_, WM_NULL, 0, 0);
        DestroyMenu(menu);
        if (picked && actions[picked - 1]) actions[picked - 1]();
    }

    // ---- messages

    LRESULT handle(HWND h, UINT m, WPARAM w, LPARAM l) {
        if (m == taskbarCreated_) {  // Explorer restarted
            addIcon();
            updateIcon();
            return 0;
        }
        switch (m) {
        case WM_TIMER:
            if (config_->changed()) loadConfig(false);
            if (resumeRecording()) lookForGame();
            publish();
            return 0;
        case WM_CAPTURE:
            captureFor(HWND(l));
            return 0;
        case WM_POWERBROADCAST:
            if (w == PBT_APMSUSPEND) onSuspend();
            if (w == PBT_APMRESUMEAUTOMATIC || w == PBT_APMRESUMESUSPEND) onResume();
            return TRUE;
        case WM_HOTKEY:
            onHotkey("Windows");
            return 0;
        case WM_INPUT:
            onRawInput(HRAWINPUT(l));
            return DefWindowProcW(h, m, w, l);  // frees the input
        case WM_TRAY:
            if (inMenu_) return 0;
            if (LOWORD(l) == NIN_SELECT) {  // left click
                SetForegroundWindow(wnd_);  // or the window may open behind the others
                openWindow();
            } else if (LOWORD(l) == WM_CONTEXTMENU) {
                inMenu_ = true;
                showMenu({GET_X(w), GET_Y(w)});
                inMenu_ = false;
            }
            return 0;
        case WM_SAVED:
            onSaved(*std::unique_ptr<SavedClip>(reinterpret_cast<SavedClip*>(l)));
            return 0;
        case WM_ENDED:
            onEnded(*std::unique_ptr<std::string>(reinterpret_cast<std::string*>(l)), SessionEnd(w));
            return 0;
        case WM_READY:
            updateIcon();
            return 0;
        case WM_NOTICE:
            notify(wide(*std::unique_ptr<std::string>(reinterpret_cast<std::string*>(l))));
            return 0;
        case WM_FALLBACK:
            notify(L"The chosen clip folder isn't available. Clips go to your Videos folder until it is.");
            return 0;
        case WM_ENDSESSION:
            if (w) shutdown();
            return 0;
        default:
            return DefWindowProcW(h, m, w, l);
        }
    }

    static int GET_X(WPARAM w) { return short(LOWORD(w)); }
    static int GET_Y(WPARAM w) { return short(HIWORD(w)); }

    // Finishes a clip that is being saved, and files it.
    void shutdown() {
        if (closed_) return;
        closed_ = true;
        KillTimer(wnd_, 1);
        UnregisterHotKey(wnd_, kHotkeyId);
        stop_ = true;
        if (worker_.joinable()) worker_.join();
        MSG m;
        while (PeekMessageW(&m, wnd_, WM_SAVED, WM_ENDED, PM_REMOVE)) {
            if (m.message == WM_SAVED) handle(wnd_, m.message, m.wParam, m.lParam);
            else delete reinterpret_cast<std::string*>(m.lParam);
        }
        auto n = iconData();
        Shell_NotifyIconW(NIM_DELETE, &n);
        log("closed");
    }

    fs::path dir_;
    HWND wnd_ = nullptr;
    UINT taskbarCreated_ = 0;
    HICON idle_ = nullptr, live_ = nullptr;
    std::wstring shown_;
    FILE* log_ = nullptr;
    std::mutex logMutex_;
    bool closed_ = false, inMenu_ = false;
    HotkeyWatch rawHotkey_;
    bool pressed_ = false;
    LONG pressedAt_ = 0;

    Config cfg_;
    std::optional<ConfigFile> config_;

    GameDetector detector_;
    double scanned_ = 0;
    std::map<std::wstring, std::optional<std::wstring>> resolved_;
    std::wstring lastUnknown_;
    HWND front_ = nullptr;
    SIZE frontSize_{};
    int steady_ = 0;
    DWORD failedPid_ = 0;
    double retryAt_ = 0;

    std::unique_ptr<ClipLibrary> library_;
    bool toldOver_ = false;

    std::optional<Target> active_, next_;
    std::optional<Target> resume_;  // interrupted, goes on at resumeAt_
    double resumeAt_ = 0, suspendedAt_ = 0;
    bool suspended_ = false;
    std::deque<double> interruptions_;
    HPOWERNOTIFY power_ = nullptr;
    std::thread worker_;
    std::atomic<bool> stop_{false}, ready_{false}, saveWanted_{false};
    std::atomic<int64_t> bufferUsed_{0}, bufferSize_{0};
    std::atomic<int> bufferSeconds_{0}, bufferKeep_{0};
    RecorderPublisher link_;

    std::mutex shared_;  // guards the rest, which the saving thread reads
    std::wstring game_;
    fs::path wantedRoot_;
    bool toldFallback_ = false;
};

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    if (__argc > 1 && std::wstring_view(__wargv[1]) == L"--browse")
        return runBrowser(inst, show, __argc > 2 ? __wargv[2] : L"");
    // The old name, so this and a copy from before the rename never record at once.
    const winrt::handle once(CreateMutexW(nullptr, TRUE, L"Local\\ClipperTrayRunning"));
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        MessageBoxW(nullptr, L"Clips and Snips is already running. Look for its dot in the tray, next to the clock.", kAppName, MB_ICONINFORMATION);
        return 0;
    }
    // Windows 11 slows down programs without a visible window. The recorder can't have that.
    PROCESS_POWER_THROTTLING_STATE power{PROCESS_POWER_THROTTLING_CURRENT_VERSION,
        PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION, 0};
    if (!SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &power, sizeof power)) {
        power.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;  // all Windows 10 knows
        SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &power, sizeof power);
    }
    av_log_set_level(AV_LOG_ERROR);
    std::wstring error;
    try {
        winrt::init_apartment(winrt::apartment_type::single_threaded);
        App app(inst);
        MSG m;
        while (GetMessageW(&m, nullptr, 0, 0) > 0) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
        return 0;
    } catch (const winrt::hresult_error& e) {
        error = e.message();
    } catch (const std::exception& e) {
        error = wide(e.what());
    }
    MessageBoxW(nullptr, error.c_str(), kAppName, MB_ICONERROR);
    return 1;
}

#include "audio_track.h"
#include "capture_switch.h"
#include "clip_saver.h"
#include "encoder.h"
#include "hotkey.h"
#include "muxer.h"
#include <algorithm>
#include <atomic>
#include <optional>
#include <psapi.h>
#include <shlobj.h>
#include <vector>

static std::atomic<bool> g_stop{false};
static double g_start = 0;

static void logLine(const std::string& s) {
    printf("[%7.2f] %s\n", nowSec() - g_start, s.c_str());
    fflush(stdout);
}

static std::string utf8(const std::wstring& w) { return winrt::to_string(w); }

static std::wstring lower(std::wstring s) {
    CharLowerBuffW(s.data(), DWORD(s.size()));
    return s;
}

struct Win {
    HWND hwnd;
    std::wstring exe, title;
};

static Win describe(HWND h) {
    Win w{h, L"?", L""};
    wchar_t buf[1024];
    w.title.assign(buf, GetWindowTextW(h, buf, 1024));
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    // Limited query rights only: the game's memory is never opened.
    if (HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
        DWORD n = 1024;
        if (QueryFullProcessImageNameW(p, 0, buf, &n)) {
            std::wstring path(buf, n);
            w.exe = path.substr(path.find_last_of(L'\\') + 1);
        }
        CloseHandle(p);
    }
    return w;
}

static std::vector<Win> listWindows() {
    std::vector<Win> out;
    EnumWindows([](HWND h, LPARAM p) -> BOOL {
        RECT r;
        if (IsWindowVisible(h) && !GetWindow(h, GW_OWNER) && GetWindowTextLengthW(h) > 0 &&
            !(GetWindowLongPtrW(h, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) && GetWindowRect(h, &r) && !IsRectEmpty(&r))
            reinterpret_cast<std::vector<Win>*>(p)->push_back(describe(h));
        return TRUE;
    }, reinterpret_cast<LPARAM>(&out));
    return out;
}

// The GPU driving the game's monitor: the only one that can duplicate it.
static com_ptr<ID3D11Device> deviceFor(HMONITOR mon) {
    com_ptr<IDXGIFactory1> factory;
    check(CreateDXGIFactory1(IID_PPV_ARGS(factory.put())), "CreateDXGIFactory1");
    com_ptr<IDXGIAdapter1> adapter, chosen;
    for (UINT i = 0; !chosen && factory->EnumAdapters1(i, adapter.put()) == S_OK; ++i, adapter = nullptr) {
        com_ptr<IDXGIOutput> o;
        for (UINT j = 0; adapter->EnumOutputs(j, o.put()) == S_OK; ++j, o = nullptr) {
            DXGI_OUTPUT_DESC d;
            if (SUCCEEDED(o->GetDesc(&d)) && d.Monitor == mon) {
                chosen = adapter;
                break;
            }
        }
    }
    com_ptr<ID3D11Device> dev;
    check(D3D11CreateDevice(chosen.get(), chosen ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr,
                            D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr, 0,
                            D3D11_SDK_VERSION, dev.put(), nullptr, nullptr),
          "D3D11CreateDevice");
    dev.as<ID3D11Multithread>()->SetMultithreadProtected(TRUE);
    com_ptr<IDXGIAdapter> a;
    check(dev.as<IDXGIDevice>()->GetAdapter(a.put()), "GetAdapter");
    DXGI_ADAPTER_DESC d;
    check(a->GetDesc(&d), "GetDesc");
    logLine("GPU: " + utf8(d.Description));
    return dev;
}

static std::filesystem::path defaultFolder() {
    PWSTR videos = nullptr;
    const HRESULT hr = SHGetKnownFolderPath(FOLDERID_Videos, 0, nullptr, &videos);
    std::filesystem::path p = SUCCEEDED(hr) ? videos : L"";
    CoTaskMemFree(videos);
    if (p.empty()) throw std::runtime_error("no Videos folder; choose one with --folder");
    return p / L"Clipper";
}

static std::filesystem::path clipName(const std::filesystem::path& folder, const std::wstring& exe) {
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t when[32];
    swprintf_s(when, L" %04d-%02d-%02d %02d-%02d-%02d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    const std::wstring base = std::filesystem::path(exe).stem().wstring() + when;
    std::filesystem::path p = folder / (base + L".mp4");
    for (int i = 2; std::filesystem::exists(p); ++i) p = folder / (base + L" (" + std::to_wstring(i) + L").mp4");
    return p;
}

static void logBuffer(const RingBuffer& ring, int fps) {
    const auto s = ring.stats();
    PROCESS_MEMORY_COUNTERS_EX m{};
    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&m), sizeof m);
    char buf[160];
    snprintf(buf, sizeof buf, "buffer: %.1f s, %zu of %zu MB used; whole process %zu MB", double(s.span) / fps,
             s.used >> 20, s.capacity >> 20, size_t(m.PrivateUsage) >> 20);
    logLine(buf);
}

static void usage() {
    puts("clipper --list\n"
         "clipper --replay (--window TEXT | --foreground) [options]   keep the last minute, save on a hotkey\n"
         "clipper (--window TEXT | --foreground) [options]\n\n"
         "  --window TEXT    window whose exe or title contains TEXT\n"
         "  --foreground     whatever window is in front after the delay\n"
         "  --delay N        seconds to wait before picking the window (default 0)\n"
         "  --seconds N      length to run, 0 = until Ctrl+C (default 10, or 0 with --replay)\n"
         "  --fps N          default 60\n"
         "  --size WxH       default: the window's own size\n"
         "  --bitrate N      Mbps, default depends on size\n"
         "  --encoder NAME   force one, e.g. h264_amf, h264_nvenc, h264_qsv, libx264\n"
         "  --capture MODE   auto, wgc or dda (default auto)\n"
         "  --out FILE       default clip.mp4 (not used with --replay)\n\n"
         "Audio, each on its own track:\n"
         "  --audio WHAT     system (default, includes voice chat), game (only the game) or none\n"
         "  --mic NAME       default, none, or part of a name from --list-mics. A mic chosen by\n"
         "                   name goes silent when unplugged; it never switches to another one\n"
         "  --list-mics      show the connected microphones\n\n"
         "With --replay, nothing is written until the hotkey:\n"
         "  --hotkey KEYS    e.g. Alt+F10 (default), Ctrl+Shift+S, Pause\n"
         "  --buffer N       seconds to keep, 5-600 (default 60)\n"
         "  --folder DIR     default Videos\\Clipper");
}

static int run(int argc, wchar_t** argv) {
    std::wstring find, out = L"clip.mp4", keys = L"Alt+F10", audio = L"system", mic = L"default";
    std::filesystem::path folder;
    bool list = false, listMics = false, foreground = false, replay = false;
    int delay = 0, seconds = -1, keep = 60;
    EncoderConfig cfg;
    CaptureMode mode = CaptureMode::Auto;

    for (int i = 1; i < argc; ++i) {
        const std::wstring a = argv[i];
        auto next = [&]() -> std::wstring {
            if (++i >= argc) throw std::runtime_error("missing value after " + utf8(a));
            return argv[i];
        };
        if (a == L"--list") list = true;
        else if (a == L"--list-mics") listMics = true;
        else if (a == L"--audio") audio = next();
        else if (a == L"--mic") mic = next();
        else if (a == L"--foreground") foreground = true;
        else if (a == L"--replay") replay = true;
        else if (a == L"--hotkey") keys = next();
        else if (a == L"--buffer") keep = std::stoi(next());
        else if (a == L"--folder") folder = next();
        else if (a == L"--window") find = next();
        else if (a == L"--delay") delay = std::stoi(next());
        else if (a == L"--seconds") seconds = std::stoi(next());
        else if (a == L"--fps") cfg.fps = std::stoi(next());
        else if (a == L"--bitrate") cfg.bitrate = int64_t(std::stod(next()) * 1e6);
        else if (a == L"--encoder") cfg.force = utf8(next());
        else if (a == L"--out") out = next();
        else if (a == L"--size") {
            if (swscanf_s(next().c_str(), L"%dx%d", &cfg.width, &cfg.height) != 2)
                throw std::runtime_error("--size needs WxH, e.g. 1920x1080");
        } else if (a == L"--capture") {
            const auto m = next();
            if (m == L"auto") mode = CaptureMode::Auto;
            else if (m == L"wgc") mode = CaptureMode::Wgc;
            else if (m == L"dda") mode = CaptureMode::Dda;
            else throw std::runtime_error("--capture must be auto, wgc or dda");
        } else {
            usage();
            return 2;
        }
    }
    if (list) {
        for (const auto& w : listWindows()) printf("%-32s %s\n", utf8(w.exe).c_str(), utf8(w.title).c_str());
        return 0;
    }
    if (listMics) {
        for (const auto& m : AudioDevices().microphones()) puts(utf8(m.name).c_str());
        return 0;
    }
    if (audio != L"system" && audio != L"game" && audio != L"none")
        throw std::runtime_error("--audio must be system, game or none");
    if (mic.empty()) throw std::runtime_error("--mic needs a name, default or none");
    if (find.empty() == !foreground) {
        usage();
        return 2;
    }
    if (seconds == -1) seconds = replay ? 0 : 10;
    if (cfg.fps < 1 || cfg.fps > 240 || seconds < 0 || delay < 0)
        throw std::runtime_error("--fps must be 1-240; times can't be negative");
    if (keep < 5 || keep > 600) throw std::runtime_error("--buffer must be 5-600 seconds");
    if (replay) {
        // Fail now, not at the moment of the first save.
        if (folder.empty()) folder = defaultFolder();
        std::error_code ec;
        std::filesystem::create_directories(folder, ec);
        if (!std::filesystem::is_directory(folder, ec))
            throw std::runtime_error("can't use the clip folder " + utf8(folder.native()));
        const Hotkey hk = Hotkey::parse(keys);
        if (!RegisterHotKey(nullptr, 1, hk.mods | MOD_NOREPEAT, hk.vk))
            throw std::runtime_error("another program already uses " + utf8(keys) + "; pick another with --hotkey");
    }

    if (delay) {
        logLine("waiting " + std::to_string(delay) + " s, switch to the game now");
        for (int i = 0; i < delay * 10 && !g_stop; ++i) Sleep(100);
    }
    HWND hwnd = nullptr;
    if (foreground) {
        hwnd = GetForegroundWindow();
    } else {
        const auto needle = lower(find);
        const DWORD self = GetCurrentProcessId();
        const HWND console = GetConsoleWindow();
        for (const auto& w : listWindows()) {
            DWORD pid = 0;
            GetWindowThreadProcessId(w.hwnd, &pid);
            if (pid == self || w.hwnd == console) continue;
            // An exe match beats a title match: a terminal's title may echo our own command.
            if (lower(w.exe).find(needle) != std::wstring::npos) { hwnd = w.hwnd; break; }
            if (!hwnd && lower(w.title).find(needle) != std::wstring::npos) hwnd = w.hwnd;
        }
    }
    if (!hwnd) throw std::runtime_error("no matching window (try --list)");
    const Win target = describe(hwnd);
    logLine("window: " + utf8(target.exe) + " - " + utf8(target.title));

    if (cfg.width == 0) {
        RECT r{};
        if (IsIconic(hwnd)) {  // e.g. exclusive fullscreen while alt-tabbed: use its monitor
            MONITORINFO mi{sizeof mi};
            GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi);
            r = {0, 0, mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top};
        } else {
            GetClientRect(hwnd, &r);
        }
        cfg.width = r.right;
        cfg.height = r.bottom;
    }
    if (cfg.width < 128 || cfg.height < 128) throw std::runtime_error("window is too small to record");

    auto dev = deviceFor(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST));
    auto enc = Encoder::open(dev.get(), cfg, logLine);
    Converter conv(dev.get(), enc->width(), enc->height(), cfg.fps);
    CaptureSwitch cap(dev.get(), hwnd, mode, logLine);

    std::optional<AudioDevices> devices;
    AudioTracks tracks;
    if (audio != L"none" || mic != L"none") devices.emplace();
    if (audio != L"none") {
        AudioSource src;
        if (audio == L"game") {
            src.kind = AudioSource::Game;
            GetWindowThreadProcessId(hwnd, &src.pid);
        }
        tracks.push_back(std::make_unique<AudioTrack>(src, *devices, 192000, logLine));
    }
    if (mic != L"none") {
        AudioSource src;
        src.kind = mic == L"default" ? AudioSource::DefaultMic : AudioSource::NamedMic;
        src.mic = mic;
        tracks.push_back(std::make_unique<AudioTrack>(src, *devices, 128000, logLine));
    }

    std::optional<RingBuffer> ring;
    std::optional<ClipSaver> saver;
    if (replay) {
        // 2 s more than a clip needs, because a save waits for the audio to catch
        // up, plus the keyframe group being evicted. Encoders overshoot their peak
        // rate (1.25x) a little in fast motion, hence 1.4x.
        const size_t bytes = size_t(double(enc->codec()->bit_rate) * 1.4 / 8) * size_t(keep + 3);
        ring.emplace(bytes, int64_t(keep + 2) * cfg.fps);
        for (auto& t : tracks) t->keep(keep + 4);
        saver.emplace(*ring, enc->codec(), tracks, int64_t(keep) * cfg.fps, logLine);
        const auto& mem = ring->memory();
        logLine("buffer: " + std::to_string(keep) + " s, " + std::to_string(mem.size() >> 20) + " MB, " +
                std::to_string(mem.locked() >> 20) + " MB locked in RAM");
        if (mem.lockError())
            logLine("WARNING: Windows refused to lock the rest (error " + std::to_string(mem.lockError()) +
                    "). Clips still work, but if RAM runs out Windows may page the buffer to disk.");
    }

    logLine("waiting for the first picture");
    const double waitFrom = nowSec();
    while (!g_stop && !cap.tick(conv)) {
        if (cap.ended()) throw std::runtime_error("the window closed");
        if (nowSec() - waitFrom > 30) throw std::runtime_error("no picture after 30 s");
        Sleep(5);
    }
    if (g_stop) return 1;

    std::optional<Muxer> mux;
    if (!replay) {
        std::vector<AudioStreamInfo> info;
        for (auto& t : tracks) info.push_back({t->codec(), t->title()});
        mux.emplace(utf8(out), enc->codec(), info);
    }
    // Declared after the muxer and buffers, so the audio threads end first.
    struct StopTracks {
        AudioTracks& t;
        ~StopTracks() { for (auto& a : t) a->stop(0); }
    } stopTracks{tracks};
    int64_t bytes = 0, frames = 0, newestPts = -1;
    const Encoder::Sink sink = [&](AVPacket* p) {
        bytes += p->size;
        ++frames;
        newestPts = p->pts;
        if (mux) mux->write(p, 0);
        else ring->push({p->data, size_t(p->size), p->pts, p->dts, p->duration, (p->flags & AV_PKT_FLAG_KEY) != 0});
    };

    int64_t saveAt = -1;  // frame on screen when the hotkey was pressed
    int64_t warnedDrops = 0, warnedSqueeze = 0;
    double saveBy = 0;    // stop waiting for audio at this time
    // The encoder runs a few frames behind and audio up to 0.3 s, so a save
    // waits until both have reached that frame.
    // A press during a save is kept and handled right after it.
    const auto serveSave = [&](bool flushed) {
        if (saveAt < 0 || saver->busy() || (!flushed && newestPts < saveAt)) return;
        // After a long wait for a previous save, end nearer to now: the start of
        // the original minute may be gone.
        const int64_t end = std::max(saveAt + 1, newestPts + 1 - cfg.fps);
        for (auto& t : tracks)
            if (!flushed && nowSec() < saveBy && t->reached() < av_rescale(end, AudioTimeline::kRate, cfg.fps)) return;
        saveAt = -1;
        saver->start(clipName(folder, target.exe), end);
    };
    const auto pollHotkey = [&](int64_t frame) {
        MSG m;
        while (PeekMessageW(&m, nullptr, WM_HOTKEY, WM_HOTKEY, PM_REMOVE)) {
            if (frame < 0) continue;
            logLine(saver->busy() ? "hotkey: saving again after the current clip" : "hotkey: saving");
            saveAt = frame;
            saveBy = nowSec() + 1;
        }
    };

    winrt::handle timer(CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS));
    if (!timer) timer.attach(CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS));
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    if (replay) {
        pollHotkey(-1);  // presses from before there was anything to save
        logLine("buffering, press " + utf8(keys) + " to save to " + utf8(folder.native()));
    } else {
        logLine("recording to " + utf8(out));
    }

    const double t0 = nowSec();
    for (size_t i = 0; i < tracks.size(); ++i)
        tracks[i]->start(t0, replay ? AudioTrack::Sink{} : [&mux, i](AVPacket* p) { mux->write(p, i + 1); });
    double nextReport = t0 + 60;
    int64_t tick = 0, missed = 0, freshCount = 1;
    double lastFresh = t0, longestStill = 0, work = 0, worst = 0;
    bool fresh = true;
    while (!g_stop && !cap.ended() && (seconds == 0 || tick < int64_t(seconds) * cfg.fps)) {
        const double begin = nowSec();
        if (tick > 0) fresh = cap.tick(conv);
        if (fresh) {
            ++freshCount;
            lastFresh = begin;
        } else if (cap.minimized()) {
            lastFresh = begin;  // holding the last picture is intended here
        }
        longestStill = std::max(longestStill, begin - lastFresh);
        enc->encode(conv, fresh, tick, sink);
        if (replay) {
            pollHotkey(tick);
            serveSave(false);
            if (begin >= nextReport) {
                nextReport += 60;
                logBuffer(*ring, cfg.fps);
                for (auto& t : tracks) logLine(t->status());
                const auto s = ring->stats();
                if (s.squeezed > warnedSqueeze)
                    logLine("WARNING: the video is larger than expected, so the buffer holds less than asked");
                if (s.dropped > warnedDrops)
                    logLine("WARNING: a save was too slow for the disk; " + std::to_string(s.dropped - warnedDrops) +
                            " frames were not buffered");
                warnedSqueeze = s.squeezed;
                warnedDrops = s.dropped;
            }
        }

        const double end = nowSec();
        work += end - begin;
        worst = std::max(worst, end - begin);
        const int64_t due = int64_t((end - t0) * cfg.fps) + 1;
        missed += due - (tick + 1) > 0 ? due - (tick + 1) : 0;
        tick = std::max(tick + 1, due);
        const double wait = t0 + double(tick) / cfg.fps - nowSec();
        if (wait > 0) {
            LARGE_INTEGER d;
            d.QuadPart = -int64_t(wait * 1e7);
            if (SetWaitableTimer(timer.get(), &d, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer.get(), INFINITE);
        }
    }
    const double length = nowSec() - t0;
    enc->flush(sink);
    for (auto& t : tracks) t->stop(double(tick) / cfg.fps);
    for (auto& t : tracks) logLine(t->status());
    if (mux) {
        mux->finish();
    } else {
        logBuffer(*ring, cfg.fps);
        saver->wait();
        serveSave(true);
        saver->wait();
    }
    const std::string what = replay ? std::to_string(saver->saved()) + " clip(s) in " + utf8(folder.native()) : utf8(out);

    printf("\nSaved %s\n"
           "  length            %.1f s, %.1f Mbps\n"
           "  frames            %lld encoded, %lld missed\n"
           "  new pictures      %lld (%.0f%%); the rest repeat the previous one\n"
           "  longest still     %.2f s  (high during gameplay = frozen capture)\n"
           "  capture switches  %d, fullscreen sessions lost %d\n"
           "  work per frame    %.2f ms average, %.2f ms worst\n",
           what.c_str(), length, bytes * 8 / 1e6 / std::max(length, 0.001), (long long)frames, (long long)missed,
           (long long)(freshCount - 1), 100.0 * double(freshCount - 1) / double(std::max<int64_t>(frames, 1)),
           longestStill, cap.switches(), cap.ddaLosses(), 1000 * work / double(std::max<int64_t>(frames, 1)),
           1000 * worst);
    return 0;
}

int wmain(int argc, wchar_t** argv) {
    g_start = nowSec();
    SetConsoleOutputCP(CP_UTF8);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    SetConsoleCtrlHandler([](DWORD) -> BOOL { g_stop = true; return TRUE; }, TRUE);
    av_log_set_level(AV_LOG_ERROR);
    try {
        winrt::init_apartment();
        return run(argc, argv);
    } catch (const winrt::hresult_error& e) {
        fprintf(stderr, "error: %s\n", winrt::to_string(e.message()).c_str());
    } catch (const std::exception& e) {
        fprintf(stderr, "error: %s\n", e.what());
    }
    return 1;
}

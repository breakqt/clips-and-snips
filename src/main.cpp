#include "capture_switch.h"
#include "encoder.h"
#include "muxer.h"
#include <algorithm>
#include <atomic>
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

static void usage() {
    puts("clipper --list\n"
         "clipper (--window TEXT | --foreground) [options]\n\n"
         "  --window TEXT    window whose exe or title contains TEXT\n"
         "  --foreground     whatever window is in front after the delay\n"
         "  --delay N        seconds to wait before picking the window (default 0)\n"
         "  --seconds N      length to record, 0 = until Ctrl+C (default 10)\n"
         "  --fps N          default 60\n"
         "  --size WxH       default: the window's own size\n"
         "  --bitrate N      Mbps, default depends on size\n"
         "  --encoder NAME   force one, e.g. h264_amf, h264_nvenc, h264_qsv, libx264\n"
         "  --capture MODE   auto, wgc or dda (default auto)\n"
         "  --out FILE       default clip.mp4");
}

static int run(int argc, wchar_t** argv) {
    std::wstring find, out = L"clip.mp4";
    bool list = false, foreground = false;
    int delay = 0, seconds = 10;
    EncoderConfig cfg;
    CaptureMode mode = CaptureMode::Auto;

    for (int i = 1; i < argc; ++i) {
        const std::wstring a = argv[i];
        auto next = [&]() -> std::wstring {
            if (++i >= argc) throw std::runtime_error("missing value after " + utf8(a));
            return argv[i];
        };
        if (a == L"--list") list = true;
        else if (a == L"--foreground") foreground = true;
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
    if (find.empty() == !foreground) {
        usage();
        return 2;
    }
    if (cfg.fps < 1 || cfg.fps > 240 || seconds < 0 || delay < 0)
        throw std::runtime_error("--fps must be 1-240; times can't be negative");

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

    logLine("waiting for the first picture");
    const double waitFrom = nowSec();
    while (!g_stop && !cap.tick(conv)) {
        if (cap.ended()) throw std::runtime_error("the window closed");
        if (nowSec() - waitFrom > 30) throw std::runtime_error("no picture after 30 s");
        Sleep(5);
    }
    if (g_stop) return 1;

    Muxer mux(utf8(out), enc->codec());
    int64_t bytes = 0, frames = 0;
    const Encoder::Sink sink = [&](AVPacket* p) {
        bytes += p->size;
        ++frames;
        mux.write(p);
    };

    winrt::handle timer(CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS));
    if (!timer) timer.attach(CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS));
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    logLine("recording to " + utf8(out));

    const double t0 = nowSec();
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
    mux.finish();

    printf("\nSaved %s\n"
           "  length            %.1f s, %.1f Mbps\n"
           "  frames            %lld written, %lld missed\n"
           "  new pictures      %lld (%.0f%%); the rest repeat the previous one\n"
           "  longest still     %.2f s  (high during gameplay = frozen capture)\n"
           "  capture switches  %d, fullscreen sessions lost %d\n"
           "  work per frame    %.2f ms average, %.2f ms worst\n",
           utf8(out).c_str(), length, bytes * 8 / 1e6 / std::max(length, 0.001), (long long)frames, (long long)missed,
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

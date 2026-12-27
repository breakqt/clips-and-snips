// ClipsAndSnips-cli: the recorder without the tray, for tests and diagnosis.
#include "audio_wasapi.h"
#include "clip_library.h"
#include "ff.h"
#include "hotkey.h"
#include "hw_test.h"
#include "session.h"
#include "text.h"
#include "window_info.h"

static std::atomic<bool> g_stop{false};
static double g_start = 0;

static void logLine(const std::string& s) {
    printf("[%7.2f] %s\n", nowSec() - g_start, s.c_str());
    fflush(stdout);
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

static void usage() {
    puts("ClipsAndSnips-cli --list\n"
         "ClipsAndSnips-cli --hw-test [--bench]   check this PC's GPU, encoders and capture; opens no window\n"
         "ClipsAndSnips-cli --replay (--window TEXT | --foreground) [options]   keep the last minute, save on a hotkey\n"
         "ClipsAndSnips-cli (--window TEXT | --foreground) [options]\n\n"
         "  --window TEXT    window whose exe or title contains TEXT\n"
         "  --foreground     whatever window is in front after the delay\n"
         "  --delay N        seconds to wait before picking the window (default 0)\n"
         "  --seconds N      length to run, 0 = until Ctrl+C (default 10, or 0 with --replay)\n"
         "  --fps N          default 60\n"
         "  --size WxH       default: the window's own size\n"
         "  --bitrate N      Mbps, default depends on size\n"
         "  --encoder NAME   force one, e.g. h264_amf, h264_nvenc, h264_qsv, libx264\n"
         "  --av1            try the GPU's AV1 encoder first, else H.264\n"
         "  --capture MODE   auto, wgc or dda (default auto)\n"
         "  --out FILE       default clip.mp4 (not used with --replay)\n\n"
         "Audio, each on its own track:\n"
         "  --audio WHAT     system (default, includes voice chat), game (only the game),\n"
         "                   game+discord (two tracks) or none\n"
         "  --mic NAME       default, none, or part of a name from --list-mics. A mic chosen by\n"
         "                   name goes silent when unplugged; it never switches to another one\n"
         "  --list-mics      show the connected microphones\n\n"
         "With --replay, nothing is written until the hotkey:\n"
         "  --hotkey KEYS    e.g. Alt+F10 (default), Ctrl+Shift+S, Pause\n"
         "  --buffer N       seconds to keep, 5-600 (default 60)\n"
         "  --folder DIR     default Videos\\Clips and Snips, or Videos\\Clipper if it exists");
}

static int run(int argc, wchar_t** argv) {
    std::wstring find, out = L"clip.mp4", keys = L"Alt+F10", audio = L"system", mic = L"default";
    std::filesystem::path folder;
    bool list = false, listMics = false, hwTest = false, bench = false, foreground = false, replay = false;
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
        else if (a == L"--hw-test") hwTest = true;
        else if (a == L"--bench") bench = true;
        else if (a == L"--hw-bench") hwTest = bench = true;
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
        else if (a == L"--av1") cfg.prefer = "av1";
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
    if (hwTest) return runHwTest(bench);
    if (list) {
        for (const auto& w : listWindows()) printf("%-32s %s\n", utf8(w.exe).c_str(), utf8(w.title).c_str());
        return 0;
    }
    if (listMics) {
        for (const auto& m : AudioDevices().microphones()) puts(utf8(m.name).c_str());
        return 0;
    }
    if (audio != L"system" && audio != L"game" && audio != L"game+discord" && audio != L"none")
        throw std::runtime_error("--audio must be system, game, game+discord or none");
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
        if (folder.empty()) folder = ClipLibrary::defaultFolder();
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
    const Win target = describeWindow(hwnd);
    logLine("window: " + utf8(target.exe) + " - " + utf8(target.title));

    SessionOptions opt;
    opt.hwnd = hwnd;
    opt.video = cfg;
    opt.capture = mode;
    opt.audio = audio;
    opt.mic = mic;
    opt.keep = replay ? keep : 0;
    opt.seconds = seconds;
    opt.out = utf8(out);
    SessionHooks hooks;
    hooks.log = logLine;
    hooks.takeSave = [] {
        MSG msg;
        bool pressed = false;
        while (PeekMessageW(&msg, nullptr, WM_HOTKEY, WM_HOTKEY, PM_REMOVE)) pressed = true;
        return pressed;
    };
    hooks.newClip = [&] { return clipName(folder, target.exe); };
    hooks.ready = [&] { logLine("press " + utf8(keys) + " to save to " + utf8(folder.native())); };
    runSession(opt, hooks, g_stop);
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

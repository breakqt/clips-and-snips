#include "session.h"
#include "audio_track.h"
#include "clip_saver.h"
#include "muxer.h"
#include "sleep_watch.h"
#include "text.h"
#include "window_info.h"
#include <algorithm>
#include <optional>
#include <psapi.h>
#include <vector>

// The GPU driving the game's monitor: the only one that can duplicate it.
static com_ptr<ID3D11Device> deviceFor(HMONITOR mon, const Encoder::Log& log) {
    const com_ptr<IDXGIAdapter1> chosen = Displays().adapterFor(mon);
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
    log("GPU: " + utf8(d.Description));
    return dev;
}

static void logBuffer(const RingBuffer& ring, int fps, const Encoder::Log& log) {
    const auto s = ring.stats();
    PROCESS_MEMORY_COUNTERS_EX m{};
    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&m), sizeof m);
    char buf[160];
    snprintf(buf, sizeof buf, "buffer: %.1f s, %zu of %zu MB used; whole process %zu MB", double(s.span) / fps,
             s.used >> 20, s.capacity >> 20, size_t(m.PrivateUsage) >> 20);
    log(buf);
}

// Temporary diagnostics.
static void logWorkingSet(const char* when, const Encoder::Log& log) {
    SIZE_T min = 0, max = 0;
    DWORD flags = 0;
    char buf[160];
    if (GetProcessWorkingSetSizeEx(GetCurrentProcess(), &min, &max, &flags))
        snprintf(buf, sizeof buf, "working set limits at session %s: min %zu KB, max %zu KB, flags 0x%lX", when,
                 size_t(min) >> 10, size_t(max) >> 10, flags);
    else
        snprintf(buf, sizeof buf, "working set limits at session %s: error %lu", when, GetLastError());
    log(buf);
}

static void logSlowTick(double total, double color, double swtch, double send, const Encoder::Log& log) {
    if (total <= 0.008) return;
    std::string parts;
    const auto add = [&](const char* name, double sec) {
        if (sec <= 0) return;
        char buf[40];
        snprintf(buf, sizeof buf, "%s%s=%.1f", parts.empty() ? "" : ", ", name, 1000 * sec);
        parts += buf;
    };
    add("color", color);
    add("switch", swtch);
    add("send", send);
    char buf[160];
    snprintf(buf, sizeof buf, "slow tick: %.1f ms (%s)", 1000 * total, parts.c_str());
    log(buf);
}

SessionEnd runSession(const SessionOptions& opt, const SessionHooks& hooks, const std::atomic<bool>& stop) {
    const auto& log = hooks.log;
    // Declared first, so the end is logged after every ring is gone, however the session ends.
    struct WorkingSetLog {
        const Encoder::Log& log;
        ~WorkingSetLog() { logWorkingSet("end", log); }
    } workingSetLog{log};
    logWorkingSet("start", log);
    const HWND hwnd = opt.hwnd;
    const int seconds = opt.seconds;
    const bool replay = opt.keep > 0;
    EncoderConfig cfg = opt.video;
    if (cfg.width == 0) {
        const SIZE s = pictureSize(hwnd);
        cfg.width = s.cx;
        cfg.height = s.cy;
    }
    if (cfg.width < 128 || cfg.height < 128) throw std::runtime_error("window is too small to record");

    auto dev = deviceFor(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), log);
    auto enc = Encoder::open(dev.get(), cfg, log);
    Converter conv(dev.get(), enc->width(), enc->height(), cfg.fps);
    CaptureSwitch cap(dev.get(), hwnd, opt.capture, log, hooks.notice);

    std::optional<AudioDevices> devices;
    AudioTracks tracks;
    AudioTrack *sound = nullptr, *mic = nullptr;
    if (opt.audio != L"none" || opt.mic != L"none") devices.emplace();
    if (opt.audio != L"none") {
        AudioSource src;
        if (opt.audio == L"game") {
            src.kind = AudioSource::Game;
            GetWindowThreadProcessId(hwnd, &src.pid);
        }
        tracks.push_back(std::make_unique<AudioTrack>(src, *devices, 192000, log, hooks.notice));
        sound = tracks.back().get();
    }
    if (opt.mic != L"none") {
        AudioSource src;
        src.kind = opt.mic == L"default" ? AudioSource::DefaultMic : AudioSource::NamedMic;
        src.mic = opt.mic;
        tracks.push_back(std::make_unique<AudioTrack>(src, *devices, 128000, log, hooks.notice));
        mic = tracks.back().get();
    }
    const auto setVolumes = [&] {
        if (!opt.controls) return;
        if (sound) sound->setVolume(opt.controls->soundVolume);
        if (mic) mic->setVolume(opt.controls->micVolume);
    };
    setVolumes();
    const auto shouldPause = [&] { return replay && opt.controls && opt.controls->pauseMinimized && cap.minimized(); };

    std::optional<RingBuffer> ring;
    std::optional<ClipSaver> saver;
    int kept = 0;
    if (replay) {
        const auto [bytes, keep] = ringSizeFor(enc->codec()->bit_rate, opt.keep);
        if (keep < opt.keep)
            log("WARNING: buffer shortened from " + std::to_string(opt.keep) + " s to " + std::to_string(keep) +
                " s to stay under " + std::to_string(kMaxRingBytes >> 20) + " MB of locked RAM at " +
                std::to_string(enc->codec()->bit_rate / 1000000) + " Mbps. Lower the bitrate for longer clips.");
        kept = keep;
        ring.emplace(bytes, int64_t(keep + 2) * cfg.fps);
        for (auto& t : tracks) t->keep(keep + 4);
        saver.emplace(*ring, enc->codec(), tracks, int64_t(keep) * cfg.fps, log, hooks.saved);
        const auto& mem = ring->memory();
        log("buffer: " + std::to_string(keep) + " s, " + std::to_string(mem.size() >> 20) + " MB, " +
                std::to_string(mem.locked() >> 20) + " MB locked in RAM");
        if (mem.lockError())
            log("WARNING: Windows refused to lock the rest (error " + std::to_string(mem.lockError()) +
                    "). Clips still work, but if RAM runs out Windows may page the buffer to disk.");
    }

    log("waiting for the first picture");
    double waitFrom = nowSec();
    while (!stop) {
        if (shouldPause()) {
            Sleep(50);
            waitFrom = nowSec();
            continue;
        }
        if (cap.tick(conv)) break;
        if (cap.ended()) throw std::runtime_error("the window closed");
        if (nowSec() - waitFrom > 30) throw std::runtime_error("no picture after 30 s");
        Sleep(5);
    }
    if (stop) return SessionEnd::Done;

    std::optional<Muxer> mux;
    if (!replay) {
        std::vector<AudioStreamInfo> info;
        for (auto& t : tracks) info.push_back({t->codec(), t->title()});
        mux.emplace(opt.out, enc->codec(), info);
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
        saver->start(hooks.newClip, end);
    };
    const auto pollSave = [&](int64_t frame) {
        if (!hooks.takeSave() || frame < 0) return;
        log(saver->busy() ? "hotkey: saving again after the current clip" : "hotkey: saving");
        saveAt = frame;
        saveBy = nowSec() + 1;
    };

    winrt::handle timer(CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS));
    if (!timer) timer.attach(CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS));
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    if (replay) {
        pollSave(-1);  // presses from before there was anything to save
        log("buffering");
        if (hooks.ready) hooks.ready();
    } else {
        log("recording to " + opt.out);
    }

    double t0 = nowSec();  // moves on by the length of each pause
    for (size_t i = 0; i < tracks.size(); ++i)
        tracks[i]->start(t0, replay ? AudioTrack::Sink{} : [&mux, i](AVPacket* p) { mux->write(p, i + 1); });
    double nextReport = t0 + 60, nextUse = t0, nextLevels = t0;
    double pausedAt = 0;  // 0 = not paused
    int64_t tick = 0, missed = 0, freshCount = 1;
    double lastFresh = t0, longestStill = 0, work = 0, worst = 0;
    bool fresh = true;
    SessionEnd how = SessionEnd::Done;
    const auto interrupted = [&](const char* why) {
        log(why);
        how = SessionEnd::Interrupted;
    };
    SleepWatch clock;
    while (!stop && !cap.ended() && (seconds == 0 || tick < int64_t(seconds) * cfg.fps)) {
        const double begin = nowSec();
        cap.colorSec = cap.switchSec = enc->sendSec = 0;
        // Hours of nothing in the buffer would end up in the next clip.
        if (clock.slept(begin, awakeSec()) || std::any_of(tracks.begin(), tracks.end(), [](auto& t) { return t->slept(); })) {
            interrupted("the PC was asleep");
            break;
        }
        if (begin >= nextLevels) {
            nextLevels = begin + 0.05;
            setVolumes();
            if (hooks.levels) hooks.levels(sound ? sound->takePeak() : -1.f, mic ? mic->takePeak() : -1.f);
        }
        // A pause cuts the time out of picture and sound alike, so a clip goes straight
        // from the last moment before it to the first one after.
        if (newestPts >= 0 && shouldPause() != (pausedAt > 0)) {
            if (pausedAt > 0) {
                for (auto& t : tracks) t->resume(begin);
                t0 += begin - pausedAt;
                pausedAt = 0;
                lastFresh = begin;
                log("the game is back, buffering again");
            } else {
                for (auto& t : tracks) t->pause(begin);
                pausedAt = begin;
                saveAt = std::min(saveAt, newestPts);  // no later frame comes out of the encoder for now
                log("the game is minimized, buffering is paused");
            }
            if (hooks.paused) hooks.paused(pausedAt > 0);
        }
        if (pausedAt > 0) {
            if (FAILED(dev->GetDeviceRemovedReason())) {
                interrupted("the GPU was reset or removed during a pause");
                break;
            }
            pollSave(newestPts);
            serveSave(false);
            Sleep(50);
            continue;
        }
        try {
            if (tick > 0) fresh = cap.tick(conv);
            if (cap.otherGpu()) {
                interrupted("the game moved to a monitor on another GPU");
                break;
            }
            // Asked every time: x264 would go on encoding the last picture forever.
            check(dev->GetDeviceRemovedReason(), "GPU");
            enc->encode(conv, fresh, tick, sink);
        } catch (const std::exception& e) {
            Sleep(200);  // the encoder can fail a moment before Windows says why
            if (SUCCEEDED(dev->GetDeviceRemovedReason())) throw;
            interrupted((std::string("the GPU was reset or removed: ") + e.what()).c_str());
            break;
        }
        if (fresh) {
            ++freshCount;
            lastFresh = begin;
        } else if (cap.minimized()) {
            lastFresh = begin;  // holding the last picture is intended here
        }
        longestStill = std::max(longestStill, begin - lastFresh);
        if (replay) {
            pollSave(tick);
            serveSave(false);
            if (hooks.buffer && begin >= nextUse) {
                nextUse = begin + 1;
                const auto s = ring->stats();
                hooks.buffer({s.used, s.capacity, std::min(int(s.span / cfg.fps), kept), kept});
            }
            if (begin >= nextReport) {
                nextReport += 60;
                logBuffer(*ring, cfg.fps, log);
                for (auto& t : tracks) log(t->status());
                const auto s = ring->stats();
                if (s.squeezed > warnedSqueeze)
                    log("WARNING: the video is larger than expected, so the buffer holds less than asked");
                if (s.dropped > warnedDrops)
                    log("WARNING: a save was too slow for the disk; " + std::to_string(s.dropped - warnedDrops) +
                            " frames were not buffered");
                warnedSqueeze = s.squeezed;
                warnedDrops = s.dropped;
            }
        }

        const double end = nowSec();
        work += end - begin;
        worst = std::max(worst, end - begin);
        logSlowTick(end - begin, cap.colorSec, cap.switchSec, enc->sendSec, log);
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
    const double length = (pausedAt > 0 ? pausedAt : nowSec()) - t0;
    try {
        enc->flush(sink);
    } catch (const std::exception&) {
        if (how == SessionEnd::Done) throw;  // a lost GPU can't give back its last frames
    }
    for (auto& t : tracks) t->stop(double(tick) / cfg.fps);
    for (auto& t : tracks) log(t->status());
    if (mux) {
        mux->finish();
    } else {
        logBuffer(*ring, cfg.fps, log);
        saver->wait();
        serveSave(true);
        saver->wait();
    }
    const std::string what = replay ? std::to_string(saver->saved()) + " clip(s) saved" : "saved " + opt.out;
    const auto pct = 100.0 * double(freshCount - 1) / double(std::max<int64_t>(frames, 1));
    char sum[512];
    snprintf(sum, sizeof sum,
             "%s\n"
             "  length            %.1f s, %.1f Mbps\n"
             "  frames            %lld encoded, %lld missed\n"
             "  new pictures      %lld (%.0f%%); the rest repeat the previous one\n"
             "  longest still     %.2f s  (high during gameplay = frozen capture)\n"
             "  capture switches  %d, fullscreen sessions lost %d\n"
             "  work per frame    %.2f ms average, %.2f ms worst",
             what.c_str(), length, double(bytes) * 8 / 1e6 / std::max(length, 0.001), (long long)frames,
             (long long)missed, (long long)(freshCount - 1), pct, longestStill, cap.switches(), cap.ddaLosses(),
             1000 * work / double(std::max<int64_t>(frames, 1)), 1000 * worst);
    log(sum);
    return how;
}

#include "hw_test.h"
#include "capture_dda.h"
#include "capture_wgc.h"
#include "converter.h"
#include "displays.h"
#include "encoder.h"
#include "ff_log.h"
#include "ring_buffer.h"
#include "sized_export.h"
#include "text.h"
#include <winrt/Windows.Graphics.Capture.h>
#include <algorithm>
#include <cstdarg>
#include <mutex>
#include <string_view>
#include <vector>

namespace {

constexpr UINT kNvidia = 0x10DE, kAmd = 0x1002, kIntel = 0x8086;

// ---- the table

enum Status { Pass, Warn, Fail, Skip };
int g_count[4];

void section(const char* title) { printf("\n%s\n", title); }

void row(Status s, const std::string& what, const std::string& detail) {
    static constexpr const char* kNames[] = {"PASS", "WARN", "FAIL", "SKIP"};
    ++g_count[s];
    printf("  [%s] %-27s %s\n", kNames[s], what.c_str(), detail.c_str());
    fflush(stdout);
}

template <class... A> std::string text(const char* format, A... a) {
    char buf[512];
    snprintf(buf, sizeof buf, format, a...);
    return buf;
}

// ---- what FFmpeg says when something fails

std::mutex g_logLock;  // encoders log from their own threads
std::string g_log;

void keepLog(void*, int level, const char* format, va_list args) {
    if (level > AV_LOG_ERROR) return;
    char buf[512];
    vsnprintf(buf, sizeof buf, format, args);
    const std::lock_guard lock(g_logLock);
    g_log += buf;
}

std::string takeLog() {
    const std::lock_guard lock(g_logLock);
    return std::exchange(g_log, {});
}

struct NvencApi {
    std::string_view needs, has;
};

// FFmpeg was built for a newer NVENC than the driver offers. Empty if that isn't what the log says.
constexpr NvencApi nvencMismatch(std::string_view log) {
    constexpr std::string_view kNeeds = "Required: ", kHas = " Found: ";
    const size_t a = log.find(kNeeds);
    if (a == log.npos) return {};
    log.remove_prefix(a + kNeeds.size());
    const size_t b = log.find(kHas);
    if (b == log.npos) return {};
    const std::string_view needs = log.substr(0, b);
    log.remove_prefix(b + kHas.size());
    return {needs, log.substr(0, log.find_first_not_of("0123456789."))};
}
// No PC here can produce this one, so it is checked while compiling.
constexpr NvencApi kSample = nvencMismatch(
    "Driver does not support the required nvenc API version. Required: 13.1 Found: 13.0\nThe minimum required");
static_assert(kSample.needs == "13.1" && kSample.has == "13.0");
static_assert(nvencMismatch("Cannot load nvEncodeAPI64.dll\n").needs.empty());

// Why an encoder failed, on one line.
std::string reason(std::string log, const std::string& otherwise) {
    const NvencApi api = nvencMismatch(log);
    std::string out;
    if (!api.needs.empty())
        out = "NVENC API / driver mismatch: this FFmpeg needs API " + std::string(api.needs) + ", the driver offers " +
              std::string(api.has) + ". ";
    while (!log.empty() && log.back() == '\n') log.pop_back();
    for (size_t at; (at = log.find('\n')) != log.npos;) log.replace(at, 1, "; ");
    return out + (log.empty() ? otherwise : log);
}

// ---- synthetic pictures

FfPtr<AVFrame> testPicture(AVPixelFormat format, int w, int h, int n) {
    FfPtr<AVFrame> f(av_frame_alloc());
    if (!f) throw std::bad_alloc();
    f->format = format;
    f->width = w;
    f->height = h;
    f->pts = n;
    ffcheck(av_frame_get_buffer(f.get(), 0), "picture");
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) f->data[0][ptrdiff_t(y) * f->linesize[0] + x] = uint8_t(16 + (x + y + n * 8) % 220);
    for (int p = 1; p < 3 && f->data[p]; ++p)
        for (int y = 0; y < h / 2; ++y) memset(f->data[p] + ptrdiff_t(y) * f->linesize[p], 96 + (y / 16 + n) % 64, f->linesize[p]);
    return f;
}

// Moving stripes with fine detail in them, as a captured picture.
com_ptr<ID3D11Texture2D> testTexture(ID3D11Device* dev, UINT w, UINT h, UINT n) {
    std::vector<uint32_t> px(size_t(w) * h);
    for (UINT y = 0; y < h; ++y)
        for (UINT x = 0; x < w; ++x) {
            const UINT at = x + n * 12, grain = ((at * 73) ^ (y * 151)) & 31;
            px[size_t(y) * w + x] = 0xFF000000 | ((at / 8 & 255) << 16) | (((y / 4 + grain) & 255) << 8) | ((at + y) / 6 & 255);
        }
    D3D11_TEXTURE2D_DESC td{};
    td.Width = w;
    td.Height = h;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    const D3D11_SUBRESOURCE_DATA data{px.data(), w * 4, 0};
    com_ptr<ID3D11Texture2D> tex;
    check(dev->CreateTexture2D(&td, &data, tex.put()), "Create test picture");
    return tex;
}

// ---- 1. system and GPU

struct Gpus {
    bool nvidia = false, amd = false, intel = false;
    UINT main = 0;  // vendor of the one that records
    bool has(UINT vendor) const { return vendor == kNvidia ? nvidia : vendor == kAmd ? amd : intel; }
};

const char* vendorName(UINT id) {
    return id == kNvidia ? "NVIDIA" : id == kAmd ? "AMD" : id == kIntel ? "Intel" : "other vendor";
}

DXGI_ADAPTER_DESC adapterOf(ID3D11Device* dev) {
    com_ptr<ID3D11Device> d;
    d.copy_from(dev);
    com_ptr<IDXGIAdapter> a;
    check(d.as<IDXGIDevice>()->GetAdapter(a.put()), "GetAdapter");
    DXGI_ADAPTER_DESC desc;
    check(a->GetDesc(&desc), "GetDesc");
    return desc;
}

std::string driverOf(IDXGIAdapter* a, UINT vendor) {
    LARGE_INTEGER v;
    if (FAILED(a->CheckInterfaceSupport(__uuidof(IDXGIDevice), &v))) return "driver unknown";
    const UINT c = HIWORD(v.LowPart), d = LOWORD(v.LowPart);
    std::string out = text("driver %u.%u.%u.%u", UINT(HIWORD(v.HighPart)), UINT(LOWORD(v.HighPart)), c, d);
    // NVIDIA's own number is the last five digits.
    if (vendor == kNvidia) out += text(" (NVIDIA %u.%02u)", (c % 10) * 100 + d / 100, d % 100);
    return out;
}

Gpus checkSystem(ID3D11Device* dev) {
    section("1. System and GPU");
    Gpus gpus;
    LUID mainId{};
    if (dev) {
        const DXGI_ADAPTER_DESC d = adapterOf(dev);
        mainId = d.AdapterLuid;
        gpus.main = d.VendorId;
    }
    com_ptr<IDXGIFactory1> factory;
    check(CreateDXGIFactory1(IID_PPV_ARGS(factory.put())), "CreateDXGIFactory1");
    com_ptr<IDXGIAdapter1> a;
    int found = 0;
    for (UINT i = 0; factory->EnumAdapters1(i, a.put()) == S_OK; ++i, a = nullptr) {
        DXGI_ADAPTER_DESC1 d;
        if (FAILED(a->GetDesc1(&d)) || (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) continue;
        ++found;
        gpus.nvidia |= d.VendorId == kNvidia;
        gpus.amd |= d.VendorId == kAmd;
        gpus.intel |= d.VendorId == kIntel;
        const bool records = d.AdapterLuid.LowPart == mainId.LowPart && d.AdapterLuid.HighPart == mainId.HighPart;
        // 4 GB cards report slightly less than 4 GB.
        const bool tight = records && d.DedicatedVideoMemory < (size_t(3840) << 20);
        row(tight ? Warn : Pass, records ? "GPU (main monitor)" : "GPU (other)",
            utf8(d.Description) + ", " + vendorName(d.VendorId) + ", " + std::to_string(d.DedicatedVideoMemory >> 20) +
                " MB VRAM, " + driverOf(a.get(), d.VendorId) + (tight ? "; under 4 GB of VRAM, games may run short while recording" : ""));
    }
    if (!found) row(Skip, "GPU", "no graphics hardware visible in this session");

    ULONGLONG kb = 0;
    MEMORYSTATUSEX m{sizeof m};
    GlobalMemoryStatusEx(&m);
    if (!GetPhysicallyInstalledSystemMemory(&kb)) kb = m.ullTotalPhys >> 10;
    row(Pass, "RAM", text("%.0f GB installed, %.1f GB usable by Windows", double(kb) / (1 << 20), double(m.ullTotalPhys) / (1 << 30)));

    const std::string config = std::string(avcodec_configuration()) + ' ';
    std::string flags;
    for (const char* f : {"nvenc", "ffnvcodec", "amf", "libvpl", "d3d11va", "libx264", "libsvtav1"})
        flags += std::string(flags.empty() ? "" : " ") + (config.find(std::string("--enable-") + f + ' ') != config.npos ? "+" : "-") + f;
    row(Pass, "FFmpeg", std::string(av_version_info()) + ", " + flags);
    std::string accels;
    for (AVHWDeviceType t = AV_HWDEVICE_TYPE_NONE; (t = av_hwdevice_iterate_types(t)) != AV_HWDEVICE_TYPE_NONE;)
        accels += std::string(accels.empty() ? "" : " ") + av_hwdevice_get_type_name(t);
    row(accels.find("d3d11va") == accels.npos ? Fail : Pass, "FFmpeg hwaccels", accels);
    return gpus;
}

// ---- 2. each encoder on its own

// The two the small export uses, which don't go through Encoder.
std::string probeSoftware(const AVCodec* codec) {
    FfPtr<AVCodecContext> x(avcodec_alloc_context3(codec));
    FfPtr<AVPacket> p(av_packet_alloc());
    if (!x || !p) throw std::bad_alloc();
    x->width = 640;
    x->height = 360;
    x->pix_fmt = AV_PIX_FMT_YUV420P;
    x->time_base = {1, 60};
    x->framerate = {60, 1};
    x->bit_rate = 2'000'000;
    ffcheck(avcodec_open2(x.get(), codec, nullptr), "open");
    int packets = 0;
    for (int i = 0; i <= 2; ++i) {
        ffcheck(avcodec_send_frame(x.get(), i < 2 ? testPicture(x->pix_fmt, x->width, x->height, i).get() : nullptr), "send frame");
        for (int r; (r = avcodec_receive_packet(x.get(), p.get())) != AVERROR(EAGAIN) && r != AVERROR_EOF; ++packets) {
            ffcheck(r, "encode");
            av_packet_unref(p.get());
        }
    }
    if (!packets) throw std::runtime_error("opened but produced no video");
    return "2 test frames encoded at 640x360";
}

std::string probeHardware(ID3D11Device* dev, const char* name) {
    EncoderConfig cfg;
    cfg.width = 1920;
    cfg.height = 1080;
    cfg.force = name;
    cfg.fromMemory = true;
    std::string why;
    std::unique_ptr<Encoder> e;
    try {
        e = Encoder::open(dev, cfg, [&](const std::string& s) { why = s; });
    } catch (const std::exception&) {
        const size_t at = why.find("rejected: ");
        throw std::runtime_error(at == why.npos ? why : why.substr(at + 10));
    }
    int packets = 0;
    const Encoder::Sink count = [&](AVPacket*) { ++packets; };
    for (int i = 0; i < 2; ++i) e->encode(testPicture(AV_PIX_FMT_NV12, e->width(), e->height(), i).get(), count);
    e->flush(count);
    if (!packets) throw std::runtime_error("opened but produced no video");
    return "2 test frames encoded at 1920x1080";
}

void checkEncoders(ID3D11Device* dev, const Gpus& gpus) {
    section("2. Encoders (short test encodes, nothing written)");
    const struct { const char* name; UINT vendor; } all[] = {
        {"h264_nvenc", kNvidia}, {"av1_nvenc", kNvidia}, {"h264_amf", kAmd}, {"av1_amf", kAmd},
        {"h264_qsv", kIntel}, {"av1_qsv", kIntel}, {"libx264", 0}, {"libsvtav1", 0}};
    for (const auto& [name, vendor] : all) {
        const bool h264 = !strncmp(name, "h264", 4), x264 = !strcmp(name, "libx264");
        // Without its GPU an encoder can't work. The recording GPU's H.264 and x264 have to; the rest have a fallback.
        const Status bad = vendor && !gpus.has(vendor) ? Skip : x264 || (h264 && vendor == gpus.main) ? Fail : Warn;
        const std::string absent = bad == Skip ? std::string("no ") + vendorName(vendor) + " GPU here: " : "";
        const AVCodec* codec = avcodec_find_encoder_by_name(name);
        if (!codec) {
            row(bad, name, absent + "not in this FFmpeg build");
            continue;
        }
        if (vendor && !dev) {
            row(Skip, name, "no graphics device");
            continue;
        }
        takeLog();
        try {
            row(Pass, name, vendor ? probeHardware(dev, name) : probeSoftware(codec));
        } catch (const std::exception& e) {
            row(bad, name, absent + reason(takeLog(), e.what()));
        }
    }
}

// ---- 3. what the app picks

struct Pick {
    std::string name, desc, rejected;
    int64_t bitRate = 0;
    // Hardware on the GPU it was asked to use, or on another one.
    bool hardware() const { return !name.empty() && name.compare(0, 3, "lib"); }
    bool av1() const { return name.starts_with("av1_"); }
};

Pick pick(ID3D11Device* dev, const EncoderConfig& cfg) {
    Pick p;
    takeLog();
    try {
        const auto e = Encoder::open(dev, cfg, [&](const std::string& s) {
            if (s.starts_with("encoder: ")) p.desc = s.substr(9);
            else if (s.starts_with("WARNING: ")) p.rejected += "; " + s;
            else if (const size_t at = s.find(" rejected: "); s.starts_with("encoder ") && at != s.npos)
                p.rejected += "; " + s.substr(8, at + 3) + reason(takeLog(), s.substr(at + 11));
        });
        p.name = e->codec()->codec->name;
        p.bitRate = e->codec()->bit_rate;
    } catch (const std::exception& e) {
        p.desc = e.what();
    }
    return p;
}

void report(const char* what, const Pick& p) {
    row(p.name.empty() ? Fail : p.hardware() ? Pass : Warn, what, p.desc + p.rejected);
}

// The same request on a card without AV1 has to end at the same encoder as asking for H.264.
void reportFallback(const char* what, ID3D11Device* dev, EncoderConfig cfg) {
    cfg.prefer.clear();
    const Pick h264 = pick(dev, cfg);
    cfg.prefer = "missing";
    const Pick p = pick(dev, cfg);
    const bool same = !p.name.empty() && p.name == h264.name && !p.av1();
    row(!same ? Fail : p.hardware() ? Pass : Warn, what, "AV1 made unavailable: " + (same ? "falls back to " + p.name : "got " + p.desc));
}

struct Picks {
    Pick h264, av1;
};

Picks checkChoices(ID3D11Device* dev, ID3D11Device* exportDev) {
    section("3. What the app picks here");
    Picks out;
    if (dev) {
        EncoderConfig cfg;  // as runSession() gets it
        cfg.width = 1920;
        cfg.height = 1080;
        report("Recording, H.264", out.h264 = pick(dev, cfg));
        cfg.prefer = "av1";
        report("Recording, AV1 if possible", out.av1 = pick(dev, cfg));
        reportFallback("Recording without AV1", dev, cfg);
    } else {
        row(Skip, "Recording", "no graphics device");
    }
    // These never look at the GPU, so there is no hardware to fall back to.
    for (const bool av1 : {false, true}) {
        const char* name = sizedEncoder(av1);
        const char* what = av1 ? "Discord / Compress, AV1" : "Discord / Compress, H.264";
        if (!avcodec_find_encoder_by_name(name)) row(Fail, what, std::string(name) + " is not in this FFmpeg build");
        else row(Warn, what, std::string(name) + " on the processor, two passes, on every PC: this export never tries a GPU encoder");
    }
    if (exportDev) {
        const SizedPlan plan = planYouTube(1920, 1080, 60);
        EncoderConfig cfg;  // as SizedVideo::openGpu() makes it
        cfg.width = plan.width;
        cfg.height = plan.height;
        cfg.fps = plan.fps;
        cfg.every = plan.every;
        cfg.bitrate = plan.videoRate;
        cfg.prefer = "av1";
        cfg.fromMemory = true;
        report("YouTube export", pick(exportDev, cfg));
        reportFallback("YouTube export without AV1", exportDev, cfg);
    } else {
        row(Skip, "YouTube export", "no graphics device");
    }
    return out;
}

// ---- 4. capture and memory

void checkCapture(ID3D11Device* dev, const std::string& deviceError, bool anyGpu, HMONITOR mon, const Picks& picks) {
    section("4. Capture and memory");
    const bool remote = GetSystemMetrics(SM_REMOTESESSION) != 0;
    DWORD session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    const char* noScreen = session == 0 ? "running as a service, without a desktop" : remote ? "remote session" : !mon ? "no monitor" : nullptr;

    if (dev) row(Pass, "D3D11 device", utf8(adapterOf(dev).Description) + text(", feature level %d.%d", dev->GetFeatureLevel() >> 12, dev->GetFeatureLevel() >> 8 & 15));
    else row(noScreen || !anyGpu ? Skip : Fail, "D3D11 device", deviceError);

    bool wgc = false;
    std::string why = "not supported by this Windows";
    if (dev && !noScreen) {
        try {
            if (winrt::Windows::Graphics::Capture::GraphicsCaptureSession::IsSupported()) {
                WgcCapture probe(dev);  // only the device; capturing would need a window
                wgc = true;
            }
        } catch (const winrt::hresult_error& e) {
            why = winrt::to_string(e.message());
        } catch (const std::exception& e) {
            why = e.what();
        }
    }
    if (!dev || noScreen) {
        for (const char* what : {"Windows Graphics Capture", "Desktop Duplication"}) row(Skip, what, noScreen ? noScreen : "no graphics device");
    } else {
        DdaCapture dda(dev);
        const HRESULT hr = dda.start(mon, Displays().colorOf(mon).hdr);
        row(wgc ? Pass : SUCCEEDED(hr) ? Warn : Fail, "Windows Graphics Capture", wgc ? "available" : why);
        if (SUCCEEDED(hr)) row(Pass, "Desktop Duplication", "available on the main monitor");
        // The lock screen and UAC prompts refuse everyone.
        else if (hr == E_ACCESSDENIED || hr == DXGI_ERROR_SESSION_DISCONNECTED) row(Skip, "Desktop Duplication", text("the desktop is locked or disconnected (0x%08lX)", (unsigned long)hr));
        else row(wgc ? Warn : Fail, "Desktop Duplication",
                 text("0x%08lX ", (unsigned long)hr) + (hr == DXGI_ERROR_NOT_FOUND || hr == DXGI_ERROR_UNSUPPORTED ? dda.whyNot() : ""));
    }

    const size_t limit = ringLimit();
    row(Pass, "Replay buffer cap", text("%zu MB of locked RAM: a quarter of what Windows can use, 4096 MB at most", limit >> 20));
    for (const Pick* p : {&picks.h264, &picks.av1}) {
        if (p->name.empty() || (p == &picks.av1 && p->name == picks.h264.name)) continue;
        const std::string what = std::string("Replay buffer, ") + (p->av1() ? "AV1" : "H.264");
        try {
            const RingSize minute = ringSizeFor(p->bitRate, 60, limit), most = ringSizeFor(p->bitRate, 600, limit);
            row(minute.keep < 60 ? Warn : Pass, what,
                text("%d s of 1080p60 takes %zu MB (1.4 x %.0f Mbps, plus 3 s); %d s at most (setting goes to 600)", minute.keep,
                     minute.bytes >> 20, double(p->bitRate) / 1e6, most.keep));
        } catch (const std::exception& e) {
            row(Fail, what, e.what());
        }
    }
}

// ---- 5. speed

double cpuSec() {
    FILETIME made, ended, kernel, user;
    GetProcessTimes(GetCurrentProcess(), &made, &ended, &kernel, &user);
    const auto ticks = [](const FILETIME& t) { return double(uint64_t(t.dwHighDateTime) << 32 | t.dwLowDateTime); };
    return (ticks(kernel) + ticks(user)) / 1e7;
}

// The recorder's own path: captured picture, conversion to NV12, encoder.
void benchOne(ID3D11Device* dev, const Pick& p) {
    constexpr int kFrames = 120, kW = 1920, kH = 1080;
    const std::string what = "Speed, " + p.name;
    try {
        std::vector<com_ptr<ID3D11Texture2D>> pictures;
        for (UINT i = 0; i < 8; ++i) pictures.push_back(testTexture(dev, kW, kH, i));
        EncoderConfig cfg;
        cfg.width = kW;
        cfg.height = kH;
        if (p.av1()) cfg.prefer = "av1";
        const auto e = Encoder::open(dev, cfg, [](const std::string&) {});
        Converter conv(dev, e->width(), e->height(), cfg.fps);
        int packets = 0;
        const Encoder::Sink count = [&](AVPacket*) { ++packets; };
        const double cpu0 = cpuSec(), t0 = nowSec();
        for (int i = 0; i < kFrames; ++i) {
            SourceFrame f;
            f.tex = pictures[size_t(i) % pictures.size()].get();
            f.rect = {0, 0, kW, kH};
            conv.setInput(f);
            e->encode(conv, true, i, count);
        }
        e->flush(count);
        const double took = nowSec() - t0, cpu = cpuSec() - cpu0, fps = kFrames / took;
        // At 60 fps these frames are spread over two seconds.
        const double core = cpu / (kFrames / 60.0) * 100;
        const bool all = packets == kFrames;
        row(!all || fps <= 60 ? Fail : fps < 90 || core > 50 || !p.hardware() ? Warn : Pass, what,
            text("%.0f fps, %.2f ms per frame, processor at 60 fps: %.0f%% of one core (%.1f%% of all)", fps, took / kFrames * 1000, core,
                 core / GetActiveProcessorCount(ALL_PROCESSOR_GROUPS)) +
                (all ? "" : text("; only %d of %d frames came out", packets, kFrames)));
    } catch (const std::exception& e) {
        row(Fail, what, reason(takeLog(), e.what()));
    }
}

com_ptr<ID3D11Device> makeDevice(IDXGIAdapter* on, D3D_DRIVER_TYPE type, UINT flags, HRESULT& hr) {
    com_ptr<ID3D11Device> dev;
    hr = D3D11CreateDevice(on, on ? D3D_DRIVER_TYPE_UNKNOWN : type, nullptr, flags, nullptr, 0, D3D11_SDK_VERSION, dev.put(), nullptr, nullptr);
    if (dev) dev.as<ID3D11Multithread>()->SetMultithreadProtected(TRUE);
    return dev;
}

}  // namespace

int runHwTest(bool bench) {
    ffLogTo(keepLog);
    // SVT-AV1 prints its settings into the table unless told not to. It reads the C runtime's variables, not ours.
    if (const HMODULE crt = GetModuleHandleW(L"ucrtbase.dll"))
        if (const auto set = reinterpret_cast<int(__cdecl*)(const char*, const char*)>(GetProcAddress(crt, "_putenv_s"))) set("SVT_LOG", "1");
    puts("Clips and Snips hardware test");

    // The GPU a game on the main monitor would be recorded with, as in session.cpp.
    const HMONITOR mon = MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
    const com_ptr<IDXGIAdapter1> adapter = mon ? Displays().adapterFor(mon) : nullptr;
    HRESULT hr = S_OK, ignored = S_OK;
    const auto dev = makeDevice(adapter.get(), D3D_DRIVER_TYPE_HARDWARE, D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT, hr);
    // Exports take Windows' first GPU, or none at all.
    auto exportDev = makeDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, 0, ignored);
    if (!exportDev) exportDev = makeDevice(nullptr, D3D_DRIVER_TYPE_WARP, 0, ignored);

    const Gpus gpus = checkSystem(dev.get());
    checkEncoders(dev.get(), gpus);
    const Picks picks = checkChoices(dev.get(), exportDev.get());
    checkCapture(dev.get(), text("D3D11CreateDevice failed (0x%08lX)", (unsigned long)hr), gpus.nvidia || gpus.amd || gpus.intel, mon, picks);
    if (bench) {
        section("5. Speed (120 frames of 1080p60, captured picture to encoded video)");
        if (picks.h264.name.empty()) row(Skip, "Speed", "no encoder to time");
        else benchOne(dev.get(), picks.h264);
        if (picks.av1.av1()) benchOne(dev.get(), picks.av1);
    }
    printf("\n%d passed, %d warnings, %d failed, %d skipped: %s\n", g_count[Pass], g_count[Warn], g_count[Fail], g_count[Skip],
           g_count[Fail] ? "FAIL" : "OK");
    ffLogTo(av_log_default_callback);
    return g_count[Fail] != 0;
}

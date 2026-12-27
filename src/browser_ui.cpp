#include "browser_ui.h"
#include "app_icon.h"
#include "audio_mix.h"
#include "audio_wasapi.h"
#include "clip_library.h"
#include "config.h"
#include "exporter.h"
#include "hotkey.h"
#include "player.h"
#include "recorder_link.h"
#include "recycle.h"
#include "ring_buffer.h"
#include "sized_export.h"
#include "startup.h"
#include "text.h"
#include "thumbnails.h"
#include "window_info.h"
#include <algorithm>
#include <array>
#include <cfloat>
#include <d3dcompiler.h>
#include <dwmapi.h>
#include <imgui.h>
#include <imgui_internal.h>
#include <backends/imgui_impl_dx11.h>
#include <backends/imgui_impl_win32.h>
#include <optional>
#include <regex>
#include <set>
#include <shellapi.h>
#include <shlobj.h>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

namespace fs = std::filesystem;

// This and the mutex names predate the app's name. They stay, so that an old
// copy and a new one still notice each other.
static constexpr wchar_t kClass[] = L"ClipperBrowser";
static constexpr UINT WM_WAKE = WM_APP + 1;
// ImGui takes a few frames per event: a quick click is a move, a press and a release.
static constexpr int kSettle = 8;

// The theme. Brown is for selected rows and controls that are on, lavender for the one primary button of a screen.
static constexpr ImU32 kWindow = IM_COL32(0x33, 0x2e, 0x3c, 255), kPanel = IM_COL32(0x3e, 0x38, 0x49, 255),
                       kPanelHover = IM_COL32(0x49, 0x42, 0x56, 255), kPanelActive = IM_COL32(0x55, 0x4d, 0x64, 255),
                       kText = IM_COL32(0xd8, 0xd4, 0xf2, 255), kMauve = IM_COL32(0xc4, 0xb2, 0xbc, 255),
                       kTaupe = IM_COL32(0xa2, 0x95, 0x87, 255), kBrown = IM_COL32(0x84, 0x6c, 0x5b, 255),
                       // Darker, as white text on a lighter brown would be hard to read.
                       kBrownHover = IM_COL32(0x77, 0x5f, 0x50, 255), kBrownActive = IM_COL32(0x6a, 0x54, 0x47, 255);
static constexpr ImU32 kProblem = IM_COL32(240, 138, 138, 255), kStar = IM_COL32(255, 200, 60, 255),
                       kStarBadge = IM_COL32(0xd2, 0xb0, 0x6a, 255), kRecording = IM_COL32(0xc8, 0x6b, 0x6b, 255);
// Over what the trim leaves out. Darker than the timeline's rows, so that it also shows where they are empty.
static constexpr ImU32 kShade = IM_COL32(0x22, 0x1e, 0x29, 255);

static constexpr ImU32 faded(ImU32 colour, int alpha) {
    return (colour & ~IM_COL32_A_MASK) | (ImU32(alpha) << IM_COL32_A_SHIFT);
}

static constexpr ImU32 kHairline = faded(kMauve, 50);

static constexpr char kHeld[] = "Can't delete while exporting";

static bool filledButton(const char* label, ImVec2 size, ImU32 fill, ImU32 hover, ImU32 active, ImU32 text) {
    ImGui::PushStyleColor(ImGuiCol_Button, fill);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, hover);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, active);
    ImGui::PushStyleColor(ImGuiCol_Text, text);
    const bool pressed = ImGui::Button(label, size);
    ImGui::PopStyleColor(4);
    return pressed;
}

// A control that is on.
static bool activeButton(const char* label, ImVec2 size = {0, 0}) {
    return filledButton(label, size, kBrown, kBrownHover, kBrownActive, IM_COL32_WHITE);
}

// What a screen is for. One on each.
static bool primaryButton(const char* label, ImVec2 size = {0, 0}) {
    return filledButton(label, size, kText, IM_COL32(0xe8, 0xe5, 0xfa, 255), IM_COL32(0xc2, 0xbd, 0xe0, 255), kWindow);
}

enum class Tab { Library, Editor, Settings };

// A .mp4 in the clip folder. Only indexed ones can have a star: nothing else
// is ever deleted, so there is nothing to protect.
struct Item {
    std::wstring file, key;  // key also changes when the file does
    std::string name, group, info, day;  // the last: as in localTime()
    std::string title;  // the name without the date and time that the app gave it
    fs::file_time_type time;
    int64_t bytes = 0;
    bool indexed = false, starred = false;
    bool exported = false;  // in the folder for exports
};

static std::string clock(double t, bool fraction = true) {
    char buf[32];
    if (fraction) {
        const int64_t tenths = std::llround(std::max(t, 0.0) * 10);
        snprintf(buf, sizeof buf, "%lld:%02lld.%lld", tenths / 600, tenths / 10 % 60, tenths % 10);
    } else {
        const int64_t s = std::llround(std::max(t, 0.0));
        snprintf(buf, sizeof buf, "%lld:%02lld", s / 60, s % 60);
    }
    return buf;
}

static std::string gigabytes(int64_t bytes) {
    char buf[32];
    snprintf(buf, sizeof buf, "%.1f GB", double(bytes) / (1024.0 * 1024 * 1024));
    return buf;
}

static std::string megabytes(int64_t bytes) {
    char buf[32];
    snprintf(buf, sizeof buf, bytes < 10'000'000 ? "%.1f MB" : "%.0f MB", double(bytes) / 1e6);
    return buf;
}

// To the thousandth, for the ends of the trim.
static std::string timestamp(double t) {
    char buf[32];
    const int64_t ms = std::llround(std::max(t, 0.0) * 1000);
    snprintf(buf, sizeof buf, "%lld:%02lld.%03lld", ms / 60000, ms / 1000 % 60, ms % 1000);
    return buf;
}

// Such as "2026-07-04 4:05 PM", for display only. The day is always the first 10 characters.
static std::string localTime(fs::file_time_type time) {
    const auto ticks = uint64_t(time.time_since_epoch().count());  // the same as a FILETIME's
    const FILETIME f{DWORD(ticks), DWORD(ticks >> 32)};
    SYSTEMTIME utc, t;
    if (!FileTimeToSystemTime(&f, &utc) || !SystemTimeToTzSpecificLocalTime(nullptr, &utc, &t)) return "";
    char buf[32];
    snprintf(buf, sizeof buf, "%04d-%02d-%02d %d:%02d %s", t.wYear, t.wMonth, t.wDay, t.wHour % 12 ? t.wHour % 12 : 12, t.wMinute,
             t.wHour < 12 ? "AM" : "PM");
    return buf;
}

// Today, Yesterday or the date in full, of a day as in localTime().
static std::string dayName(const std::string& day) {
    SYSTEMTIME t{};
    GetLocalTime(&t);
    t.wHour = 12;  // so that a day of 23 or 25 hours doesn't matter
    FILETIME f;
    SystemTimeToFileTime(&t, &f);
    for (const char* name : {"Today", "Yesterday"}) {
        char buf[32];
        snprintf(buf, sizeof buf, "%04d-%02d-%02d", t.wYear, t.wMonth, t.wDay);
        if (day == buf) return name;
        const uint64_t before = ((uint64_t(f.dwHighDateTime) << 32) | f.dwLowDateTime) - 864'000'000'000;
        f = {DWORD(before), DWORD(before >> 32)};
        FileTimeToSystemTime(&f, &t);
    }
    int year = 0, month = 0, date = 0;
    if (sscanf_s(day.c_str(), "%d-%d-%d", &year, &month, &date) != 3) return day;
    t = {};
    t.wYear = WORD(year);
    t.wMonth = WORD(month);
    t.wDay = WORD(date);
    wchar_t text[64];
    return GetDateFormatEx(L"en-CA", 0, &t, L"dddd, MMMM d, yyyy", text, int(std::size(text)), nullptr) ? utf8(text) : day;
}

// What an encoded export came out as, and what fitting it took if it had a limit.
static std::string encodeDetails(const TrimResult& r) {
    char buf[96];
    snprintf(buf, sizeof buf, "%dx%d at %.4g fps  \xC2\xB7  %.2f Mbps %s", r.width, r.height, r.fps, double(r.videoRate) / 1e6,
             r.av1 ? "AV1" : r.hevc ? "HEVC" : "H.264");
    std::string text = buf;
    if (!r.firstTarget) return text;
    if (r.retries) {
        snprintf(buf, sizeof buf, "  \xC2\xB7  %d %s, target cut from %.2f to %.2f Mbps", r.retries, r.retries == 1 ? "retry" : "retries",
                 double(r.firstTarget) / 1e6, double(r.lastTarget) / 1e6);
        text += buf;
    } else text += "  \xC2\xB7  no retries";
    return text;
}

// The game of a clip that still has the name it was saved with, or else the name as it is.
// An export's name goes on after that of its clip.
static std::string titleOf(const std::wstring& stem, const std::wstring& game, bool exported) {
    static const std::wregex saved(LR"(^(.+) \d{4}-\d\d-\d\d \d\d-\d\d-\d\d(?: \(\d+\))?( .+)?$)");
    std::wsmatch m;
    if (!std::regex_match(stem, m, saved) || (m[2].matched && !exported)) return utf8(stem);
    // A file name can't have all that a game's name can.
    return utf8(m[1] == ClipLibrary::folderName(game) ? game : m[1].str() + m[2].str());
}

// Puts the file itself on the clipboard, as Explorer's Copy does.
static bool copyFile(HWND owner, const fs::path& file) {
    const std::wstring& p = file.native();
    const size_t bytes = sizeof(DROPFILES) + (p.size() + 2) * sizeof(wchar_t);
    const HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, bytes);
    if (!mem) return false;
    auto* d = static_cast<DROPFILES*>(GlobalLock(mem));
    d->pFiles = sizeof(DROPFILES);
    d->fWide = TRUE;
    memcpy(d + 1, p.c_str(), p.size() * sizeof(wchar_t));
    GlobalUnlock(mem);
    // Another program may be reading the clipboard just now.
    bool open = false;
    for (int i = 0; i < 10 && !(open = OpenClipboard(owner)); ++i) Sleep(20);
    if (!open) {
        GlobalFree(mem);
        return false;
    }
    EmptyClipboard();
    const bool ok = SetClipboardData(CF_HDROP, mem) != nullptr;
    if (!ok) GlobalFree(mem);
    CloseClipboard();
    return ok;
}

static bool showInFolder(const fs::path& file) {
    PIDLIST_ABSOLUTE id = ILCreateFromPathW(file.c_str());
    if (!id) return false;
    const HRESULT hr = SHOpenFolderAndSelectItems(id, 0, nullptr, 0);
    ILFree(id);
    return SUCCEEDED(hr);
}

// Turns the player's NV12 pictures into RGB ones ImGui can draw.
class PictureView {
public:
    explicit PictureView(ID3D11Device* dev) {
        dev_.copy_from(dev);
        dev_->GetImmediateContext(ctx_.put());
        static constexpr char kCode[] = R"(
Texture2D<float> luma : register(t0);
Texture2D<float2> chroma : register(t1);
SamplerState smp : register(s0);
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD; };
V vs(uint id : SV_VertexID) {
    V v;
    v.uv = float2((id << 1) & 2, id & 2);
    v.pos = float4(v.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return v;
}
float4 ps(V v) : SV_Target {  // BT.709, video range, as the recorder writes it
    float y = 1.1644 * (luma.Sample(smp, v.uv) - 16.0 / 255);
    float2 c = chroma.Sample(smp, v.uv) - 128.0 / 255;
    return float4(saturate(float3(y + 1.7927 * c.y, y - 0.2132 * c.x - 0.5329 * c.y, y + 2.1124 * c.x)), 1);
})";
        const auto compile = [](const char* entry, const char* target) {
            com_ptr<ID3DBlob> code, errors;
            check(D3DCompile(kCode, sizeof kCode - 1, nullptr, nullptr, nullptr, entry, target, 0, 0, code.put(), errors.put()),
                  "compile shader");
            return code;
        };
        const auto vs = compile("vs", "vs_4_0"), ps = compile("ps", "ps_4_0");
        check(dev_->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, vs_.put()), "create shader");
        check(dev_->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, ps_.put()), "create shader");
        D3D11_SAMPLER_DESC s{};
        s.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        s.AddressU = s.AddressV = s.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        s.MaxLOD = D3D11_FLOAT32_MAX;
        check(dev_->CreateSamplerState(&s, smp_.put()), "create sampler");
    }

    void set(ID3D11Texture2D* nv12, SIZE size) {
        if (!out_ || size.cx != size_.cx || size.cy != size_.cy) {
            D3D11_TEXTURE2D_DESC d{};
            d.Width = size.cx;
            d.Height = size.cy;
            d.MipLevels = d.ArraySize = 1;
            d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            d.SampleDesc.Count = 1;
            d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            com_ptr<ID3D11Texture2D> tex;
            check(dev_->CreateTexture2D(&d, nullptr, tex.put()), "create picture");
            out_ = nullptr;
            target_ = nullptr;
            check(dev_->CreateRenderTargetView(tex.get(), nullptr, target_.put()), "create picture");
            check(dev_->CreateShaderResourceView(tex.get(), nullptr, out_.put()), "create picture");
            size_ = size;
        }
        com_ptr<ID3D11ShaderResourceView> y, uv;
        D3D11_SHADER_RESOURCE_VIEW_DESC v{};
        v.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        v.Texture2D.MipLevels = 1;
        v.Format = DXGI_FORMAT_R8_UNORM;
        check(dev_->CreateShaderResourceView(nv12, &v, y.put()), "read picture");
        v.Format = DXGI_FORMAT_R8G8_UNORM;
        check(dev_->CreateShaderResourceView(nv12, &v, uv.put()), "read picture");

        const D3D11_VIEWPORT vp{0, 0, float(size.cx), float(size.cy), 0, 1};
        ID3D11RenderTargetView* rt[] = {target_.get()};
        ID3D11ShaderResourceView* in[] = {y.get(), uv.get()};
        ID3D11SamplerState* smp[] = {smp_.get()};
        ctx_->ClearState();
        ctx_->OMSetRenderTargets(1, rt, nullptr);
        ctx_->RSSetViewports(1, &vp);
        ctx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx_->VSSetShader(vs_.get(), nullptr, 0);
        ctx_->PSSetShader(ps_.get(), nullptr, 0);
        ctx_->PSSetSamplers(0, 1, smp);
        ctx_->PSSetShaderResources(0, 2, in);
        ctx_->Draw(3, 0);
        ctx_->ClearState();
    }
    void clear() { out_ = nullptr; }
    ID3D11ShaderResourceView* image() const { return out_.get(); }

private:
    com_ptr<ID3D11Device> dev_;
    com_ptr<ID3D11DeviceContext> ctx_;
    com_ptr<ID3D11VertexShader> vs_;
    com_ptr<ID3D11PixelShader> ps_;
    com_ptr<ID3D11SamplerState> smp_;
    com_ptr<ID3D11RenderTargetView> target_;
    com_ptr<ID3D11ShaderResourceView> out_;
    SIZE size_{};
};

// Where the recorder puts its clips, by the same rule.
static fs::path recorderFolder(const ConfigFile& file, const Config& cfg) {
    std::error_code ec;
    if (!cfg.clipFolder.empty()) {
        const fs::path p = (file.path().parent_path() / cfg.clipFolder).lexically_normal();
        if (fs::is_directory(p, ec)) return p;
    }
    const fs::path videos = ClipLibrary::defaultFolder();
    fs::create_directories(videos);
    return videos;
}

static std::string shortened(std::wstring s, size_t max) {
    if (s.size() > max) {
        s.resize(IS_HIGH_SURROGATE(s[max - 2]) ? max - 2 : max - 1);
        s += L'\x2026';
    }
    return utf8(s);
}

static int64_t exportLimit(const Config& cfg) { return std::llround(cfg.exportLimitMB * 1e6); }

class Browser {
public:
    // No root = the recorder's clip folder. A config that couldn't be read comes with its problem.
    Browser(HINSTANCE inst, int show, const fs::path& root, ConfigFile file, Config cfg, std::string configProblem)
        : file_(std::move(file)), cfg_(std::move(cfg)), configProblem_(std::move(configProblem)),
          library_(root.empty() ? recorderFolder(file_, cfg_) : root), av1_(cfg_.exportCodec == L"av1"), limitBytes_(exportLimit(cfg_)) {
        WNDCLASSEXW wc{sizeof wc};
        wc.lpfnWndProc = [](HWND h, UINT m, WPARAM w, LPARAM l) -> LRESULT {
            auto* b = reinterpret_cast<Browser*>(GetWindowLongPtrW(h, GWLP_USERDATA));
            return b ? b->handle(h, m, w, l) : DefWindowProcW(h, m, w, l);
        };
        wc.hInstance = inst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
        wc.lpszClassName = kClass;
        RegisterClassExW(&wc);
        const float dpi = float(GetDpiForSystem()) / 96;
        wnd_ = CreateWindowExW(0, kClass, kAppName, WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                               int(1440 * dpi), int(900 * dpi), nullptr, nullptr, inst, nullptr);
        if (!wnd_) throw std::runtime_error("can't create the window");
        fitToWorkArea();  // still hidden; Windows has now picked the monitor
        const BOOL dark = TRUE;
        DwmSetWindowAttribute(wnd_, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof dark);
        createDevice();
        picture_ = std::make_unique<PictureView>(dev_.get());
        const auto wake = [h = wnd_] { PostMessageW(h, WM_WAKE, 0, 0); };
        thumbs_ = std::make_unique<Thumbnails>(dev_.get(), wake);
        scan();
        watchFolder();

        ImGui::CreateContext();
        ImGui::GetIO().IniFilename = nullptr;
        ImGui_ImplWin32_Init(wnd_);
        ImGui_ImplDX11_Init(dev_.get(), ctx_.get());
        loadFonts();
        setStyle();
        SetWindowLongPtrW(wnd_, GWLP_USERDATA, LONG_PTR(this));
        ShowWindow(wnd_, show);
    }

    ~Browser() {
        ShowWindow(wnd_, SW_HIDE);
        // A lossless export usually takes a moment, so it may finish. Anything longer stops:
        // until this process ends, the window can't be opened again.
        for (const double until = nowSec() + 3; exporting_ && exportingAs_ == Preset::Original && !exportDone_ && nowSec() < until;) Sleep(10);
        cancel_ = true;
        if (exportThread_.joinable()) exportThread_.join();
        SetWindowLongPtrW(wnd_, GWLP_USERDATA, 0);
        unwatchFolder();
        strip_.reset();
        player_.reset();
        thumbs_.reset();
        ImGui_ImplDX11_Shutdown();
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
        DestroyWindow(wnd_);
    }

    void run() {
        for (;;) {
            MSG m;
            while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
                if (m.message == WM_QUIT) return;
                TranslateMessage(&m);
                DispatchMessageW(&m);
                busy_ = kSettle;
            }
            if (watch_ != INVALID_HANDLE_VALUE && WaitForSingleObject(watch_, 0) == WAIT_OBJECT_0) {
                if (!FindNextChangeNotification(watch_)) unwatchFolder();  // else it stays signalled: a rescan without end
                rescanAt_ = nowSec() + 0.3;  // files come in bursts
            }
            if (rescanAt_ && nowSec() >= rescanAt_) {
                rescanAt_ = 0;
                scan();
                busy_ = kSettle;
            }
            if (nowSec() >= configCheckAt_) {
                configCheckAt_ = nowSec() + 0.5;
                if (file_.changed()) {
                    loadConfig();
                    busy_ = kSettle;
                }
                if (startingUntil_ && nowSec() >= startingUntil_) {
                    startingUntil_ = 0;
                    busy_ = std::max(busy_, 2);  // the button is back if nothing came of it
                }
                if (auto now = readRecorder(); now != recorder_) {
                    recorder_ = std::move(now);
                    loadIcon();
                    busy_ = std::max(busy_, 2);
                }
            }
            if (later_) {
                std::exchange(later_, nullptr)();
                busy_ = kSettle;
            }
            finishExport();  // here as well as in draw(), which a minimized window never gets to
            const bool hidden = IsIconic(wnd_) || occluded_;
            const bool metering = !hidden && tab_ == Tab::Settings && advanced_ && recorder_ && recorder_->phase == RecorderState::Buffering;
            if (updateMeters(metering)) busy_ = std::max(busy_, 1);
            const bool playing = player_ && player_->playing();
            if (player_ && player_->update() && player_->picture()) {
                picture_->set(player_->picture(), player_->size());
                busy_ = std::max(busy_, 1);
                fresh_ = true;
            }
            // While playing, about 60 frames a second however fast the monitor is: each picture as it is due,
            // and in between only what the moving marker needs.
            const double due = drawnAt_ + (fresh_ ? 0.012 : 0.02);
            if (!hidden && (playing ? nowSec() >= due : busy_ > 0)) {
                if (busy_ > 0) --busy_;
                fresh_ = false;
                drawnAt_ = nowSec();
                frame();
                continue;
            }
            // Nothing to draw yet: sleep until something happens.
            HANDLE handles[2];
            DWORD count = 0;
            if (watch_ != INVALID_HANDLE_VALUE) handles[count++] = watch_;
            DWORD nap = hidden ? (playing ? 15 : 200) : metering ? 33 : rescanAt_ ? 50 : exporting_ ? 100 : 500;
            if (playing && !hidden) {
                // Timeouts are only good to 15 ms.
                const double wait = std::max(0.0, fresh_ ? due - nowSec() : std::min(due - nowSec(), player_->untilNext()));
                const LARGE_INTEGER t{.QuadPart = -std::max(1LL, std::llround(wait * 1e7))};
                if (timer_ && SetWaitableTimer(timer_.get(), &t, 0, nullptr, nullptr, FALSE)) handles[count++] = timer_.get();
                else nap = DWORD(wait * 1000) + 1;
            }
            const DWORD woke = MsgWaitForMultipleObjectsEx(count, handles, nap, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            if (woke == WAIT_TIMEOUT && exporting_) busy_ = std::max(busy_, 1);  // the progress bar
            if (occluded_ && swap_->Present(0, DXGI_PRESENT_TEST) != DXGI_STATUS_OCCLUDED) {
                occluded_ = false;
                busy_ = kSettle;
            }
        }
    }

private:
    // ---- window

    void createDevice() {
        const UINT base = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        HRESULT hr = E_FAIL;
        const std::pair<D3D_DRIVER_TYPE, UINT> tries[] = {{D3D_DRIVER_TYPE_HARDWARE, base | D3D11_CREATE_DEVICE_VIDEO_SUPPORT},
                                                          {D3D_DRIVER_TYPE_HARDWARE, base},
                                                          {D3D_DRIVER_TYPE_WARP, base}};
        for (const auto& [type, flags] : tries) {
            hr = D3D11CreateDevice(nullptr, type, nullptr, flags, nullptr, 0, D3D11_SDK_VERSION, dev_.put(), nullptr, ctx_.put());
            if (SUCCEEDED(hr)) break;
        }
        check(hr, "Create D3D11 device");
        dev_.as<ID3D11Multithread>()->SetMultithreadProtected(TRUE);  // the player decodes on its own thread

        com_ptr<IDXGIAdapter> adapter;
        com_ptr<IDXGIFactory2> factory;
        check(dev_.as<IDXGIDevice>()->GetAdapter(adapter.put()), "Get adapter");
        check(adapter->GetParent(IID_PPV_ARGS(factory.put())), "Get DXGI factory");
        DXGI_SWAP_CHAIN_DESC1 d{};
        d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        d.BufferCount = 2;
        d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        check(factory->CreateSwapChainForHwnd(dev_.get(), wnd_, &d, nullptr, nullptr, swap_.put()), "Create swap chain");
        factory->MakeWindowAssociation(wnd_, DXGI_MWA_NO_ALT_ENTER);
    }

    void loadFonts() {
        wchar_t* dir = nullptr;
        SHGetKnownFolderPath(FOLDERID_Fonts, 0, nullptr, &dir);
        const fs::path fonts = dir ? dir : L"C:\\Windows\\Fonts";
        CoTaskMemFree(dir);
        const auto add = [&](const wchar_t* name, bool merge) {
            std::error_code ec;
            if (!fs::exists(fonts / name, ec)) return false;
            ImFontConfig c;
            c.MergeMode = merge;
            return ImGui::GetIO().Fonts->AddFontFromFileTTF(utf8((fonts / name).native()).c_str(), 0, &c) != nullptr;
        };
        if (!add(L"segoeui.ttf", false)) {
            ImGui::GetIO().Fonts->AddFontDefault();
            return;
        }
        // Large files, so only for a library that has such names.
        const bool asian = std::any_of(items_.begin(), items_.end(), [](const Item& i) {
            return std::any_of(i.file.begin(), i.file.end(), [](wchar_t c) { return c >= 0x2E80; });
        });
        if (asian)
            for (const auto* f : {L"YuGothM.ttc", L"msyh.ttc", L"malgun.ttf"}) add(f, true);
        if (add(L"seguisb.ttf", false)) titleFont_ = ImGui::GetIO().Fonts->Fonts.back();
    }

    // 1440x900 at 150% is taller than a 1080p screen, and the default position can push it off an edge.
    void fitToWorkArea() {
        MONITORINFO mi{sizeof mi};
        RECT r;
        if (!GetWindowRect(wnd_, &r) || !GetMonitorInfoW(MonitorFromWindow(wnd_, MONITOR_DEFAULTTONEAREST), &mi)) return;
        const RECT& a = mi.rcWork;
        const LONG w = std::min(r.right - r.left, a.right - a.left), h = std::min(r.bottom - r.top, a.bottom - a.top);
        SetWindowPos(wnd_, nullptr, std::clamp(r.left, a.left, a.right - w), std::clamp(r.top, a.top, a.bottom - h), w, h,
                     SWP_NOZORDER | SWP_NOACTIVATE);
    }

    void setStyle() {
        scale_ = float(GetDpiForWindow(wnd_)) / 96;
        ImGuiStyle s;
        ImGui::StyleColorsDark(&s);
        s.FontSizeBase = 17;
        s.WindowPadding = {12, 12};
        s.FramePadding = {10, 5};
        s.ItemSpacing = {10, 8};
        s.FrameRounding = s.ChildRounding = s.GrabRounding = s.PopupRounding = 5;
        s.WindowBorderSize = 0;
        s.FrameBorderSize = 1;
        s.ScaleAllSizes(scale_);
        s.FontScaleDpi = scale_;
        const auto set = [&](std::initializer_list<ImGuiCol> which, ImU32 colour) {
            for (const ImGuiCol i : which) s.Colors[i] = ImColor(colour);
        };
        set({ImGuiCol_WindowBg}, kWindow);
        set({ImGuiCol_ChildBg}, IM_COL32_BLACK_TRANS);
        set({ImGuiCol_PopupBg, ImGuiCol_FrameBg, ImGuiCol_CheckboxSelectedBg, ImGuiCol_Button}, kPanel);
        set({ImGuiCol_FrameBgHovered, ImGuiCol_ButtonHovered, ImGuiCol_HeaderHovered}, kPanelHover);
        set({ImGuiCol_FrameBgActive, ImGuiCol_ButtonActive, ImGuiCol_HeaderActive}, kPanelActive);
        set({ImGuiCol_Text, ImGuiCol_CheckMark, ImGuiCol_SliderGrabActive, ImGuiCol_NavCursor}, kText);
        set({ImGuiCol_TextDisabled, ImGuiCol_ScrollbarGrabActive}, kMauve);
        set({ImGuiCol_Border}, faded(kMauve, 100));
        set({ImGuiCol_Separator}, kHairline);
        set({ImGuiCol_SliderGrab, ImGuiCol_PlotHistogram, ImGuiCol_ScrollbarGrabHovered}, kTaupe);
        set({ImGuiCol_ScrollbarGrab}, faded(kTaupe, 150));
        set({ImGuiCol_Header}, kBrown);
        set({ImGuiCol_ScrollbarBg}, IM_COL32_BLACK_TRANS);
        set({ImGuiCol_TextSelectedBg}, kBrown);
        set({ImGuiCol_ModalWindowDimBg}, IM_COL32(0, 0, 0, 140));
        ImGui::GetStyle() = s;
    }

    LRESULT handle(HWND h, UINT m, WPARAM w, LPARAM l) {
        if (hotkeyInput(m, w, l)) {
            if (m == WM_SYSKEYUP) ImGui_ImplWin32_WndProcHandler(h, m, w, l);  // it may have seen the key go down
            return 0;
        }
        if (m == WM_KILLFOCUS) listening_ = false;
        if (ImGui_ImplWin32_WndProcHandler(h, m, w, l)) return TRUE;
        switch (m) {
        case WM_SIZE:
            // Dragging an edge runs its own message loop, so draw from here.
            if (w != SIZE_MINIMIZED && !inFrame_) frame();
            return 0;
        case WM_GETMINMAXINFO:
            reinterpret_cast<MINMAXINFO*>(l)->ptMinTrackSize = {LONG(960 * scale_), LONG(560 * scale_)};
            return 0;
        case WM_DPICHANGED: {
            const RECT r = *reinterpret_cast<RECT*>(l);
            setStyle();
            loadIcon();
            SetWindowPos(h, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_CLOSE:
            if (exporting_ && !exportDone_ && exportingAs_ != Preset::Original) later_ = [this] { askClose(); };
            else PostQuitMessage(0);
            return 0;
        default:
            return DefWindowProcW(h, m, w, l);
        }
    }

    void askClose() {
        if (MessageBoxW(wnd_, L"An export is still running. Close the window and cancel it?", kAppName,
                        MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES)
            PostQuitMessage(0);
    }

    void frame() {
        inFrame_ = true;
        RECT r;
        GetClientRect(wnd_, &r);
        if (r.right > 0 && r.bottom > 0) {
            if (r.right != back_.cx || r.bottom != back_.cy) {
                ctx_->ClearState();
                target_ = nullptr;
                check(swap_->ResizeBuffers(0, r.right, r.bottom, DXGI_FORMAT_UNKNOWN, 0), "Resize window");
                back_ = {r.right, r.bottom};
            }
            if (!target_) {
                com_ptr<ID3D11Texture2D> tex;
                check(swap_->GetBuffer(0, IID_PPV_ARGS(tex.put())), "Get window picture");
                check(dev_->CreateRenderTargetView(tex.get(), nullptr, target_.put()), "Draw to window");
            }
            ImGui_ImplDX11_NewFrame();
            ImGui_ImplWin32_NewFrame();
            ImGui::NewFrame();
            draw();
            ImGui::Render();
            ID3D11RenderTargetView* rt[] = {target_.get()};
            ctx_->OMSetRenderTargets(1, rt, nullptr);
            const float black[4] = {0, 0, 0, 1};
            ctx_->ClearRenderTargetView(target_.get(), black);
            ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
            const HRESULT hr = swap_->Present(1, 0);
            occluded_ = hr == DXGI_STATUS_OCCLUDED;
            check(hr, "Show picture (the graphics driver may have restarted)");
        }
        inFrame_ = false;
    }

    // ---- clips

    void watchFolder() {
        watch_ = FindFirstChangeNotificationW(library_.root().c_str(), TRUE,
                                              FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_SIZE);
    }

    void unwatchFolder() {
        if (watch_ != INVALID_HANDLE_VALUE) FindCloseChangeNotification(watch_);
        watch_ = INVALID_HANDLE_VALUE;
    }

    // Shows another folder's clips. An export that is running still goes to the old one.
    void openFolder(const fs::path& root) {
        if (root == library_.root()) return;
        ClipLibrary next(root);
        const Tab tab = tab_;
        close();
        tab_ = tab == Tab::Editor ? Tab::Library : tab;
        problem_.clear();
        clearResult();
        note_.clear();
        marked_.clear();
        anchor_.clear();
        unwatchFolder();
        library_ = std::move(next);
        watchFolder();
        scan();
    }

    // After everything that reads an index again.
    void checkIndex(ClipLibrary& library) {
        if (!library.takeDamaged()) return;
        problem_ = "The clip index was damaged and has been set aside. Older clips are safe but no longer managed.";
        if (tab_ == Tab::Settings) settingsProblem_ = problem_;  // the other isn't shown there
    }

    void scan() {
        static constexpr char kUnread[] = "Stars can't be read right now: ";
        try {
            library_.refresh();
            if (problem_.starts_with(kUnread)) problem_.clear();
        } catch (const std::exception& e) {
            problem_ = std::string(kUnread) + e.what();
        }
        checkIndex(library_);
        std::map<std::wstring, const Clip*> index;
        for (const auto& c : library_.clips()) index[lower(c.file)] = &c;
        items_.clear();
        std::error_code ec;
        for (fs::recursive_directory_iterator it(library_.root(), fs::directory_options::skip_permission_denied, ec), end;
             !ec && it != end; it.increment(ec)) {
            std::error_code fe;
            if (lower(it->path().extension()) != L".mp4" || !it->is_regular_file(fe)) continue;
            const auto bytes = int64_t(it->file_size(fe));
            const auto time = it->last_write_time(fe);
            if (fe) continue;
            Item i;
            i.file = it->path().lexically_relative(library_.root());
            i.key = i.file + L"|" + std::to_wstring(bytes) + L"|" + std::to_wstring(time.time_since_epoch().count());
            i.name = utf8(it->path().stem());
            const auto c = index.find(lower(i.file));
            i.indexed = c != index.end();
            i.starred = i.indexed && c->second->starred;
            const fs::path rel(i.file);
            i.group = i.indexed ? utf8(c->second->game) : rel.has_parent_path() ? utf8(*rel.begin()) : "Other files";
            i.exported = !i.indexed && lower(*rel.begin()) == L"exports";
            i.title = titleOf(it->path().stem(), wide(i.group), i.exported);
            i.bytes = bytes;
            i.info = megabytes(bytes);
            i.time = time;
            i.day = localTime(time).substr(0, 10);
            items_.push_back(std::move(i));
        }
        std::sort(items_.begin(), items_.end(), [](const Item& a, const Item& b) { return a.time > b.time; });
        groups_.clear();
        for (const auto& i : items_) groups_.insert(i.group);
        if (!group_.empty() && !groups_.contains(group_)) group_.clear();
        // The preview holds its clip open, so that one can't have been deleted.
        if (tab_ == Tab::Settings) refreshStorage();
    }

    void toggleStar(const std::wstring& file) {
        const auto i = std::find_if(items_.begin(), items_.end(), [&](const Item& x) { return x.file == file; });
        if (i == items_.end() || !i->indexed) return;
        try {
            library_.setStarred(i->file, !i->starred);
            i->starred = !i->starred;
        } catch (const std::exception& e) {
            problem_ = std::string("Star not saved: ") + e.what();
        }
        checkIndex(library_);
    }

    void open(const std::wstring& file) {
        close();
        problem_.clear();
        clearResult();
        note_.clear();
        selected_ = file;
        tab_ = Tab::Editor;
        try {
            player_ = std::make_unique<Player>(dev_.get(), library_.root() / file, [h = wnd_] { PostMessageW(h, WM_WAKE, 0, 0); });
            strip_ = std::make_unique<Filmstrip>(dev_.get(), library_.root() / file, [h = wnd_] { PostMessageW(h, WM_WAKE, 0, 0); });
            player_->setVolume(silent_ ? 0 : volume_);
            in_ = 0;
            out_ = player_->duration();
            setView(out_, 0, 0);
        } catch (const std::exception& e) {
            player_.reset();
            problem_ = "Can't open this clip: " + std::string(e.what());
        }
    }

    void close() {
        strip_.reset();
        player_.reset();
        picture_->clear();
        selected_.clear();
        dragging_ = 0;
        solo_ = -1;
        titling_ = false;
        tab_ = Tab::Library;
    }

    // The editor holds its clip open, which would keep that file from being moved. This closes it and
    // remembers how it was edited, if it is one of `files`; takeBack() opens it again.
    struct Held {
        std::wstring file;
        double in = 0, out = 0, at = 0, viewFrom = 0, viewLength = 1;
        std::vector<std::pair<bool, float>> sound;  // muted and volume of each track
        int solo = -1;
        std::vector<bool> soloWas;
        Tab tab = Tab::Library;
    };
    std::optional<Held> letGo(const std::vector<std::wstring>& files) {
        if (selected_.empty() || beingExported(selected_) ||
            std::none_of(files.begin(), files.end(), [now = lower(selected_)](const auto& f) { return lower(f) == now; }))
            return std::nullopt;
        Held h{selected_, in_, out_, player_ ? player_->position() : 0, viewFrom_, viewLength_, {}, solo_, soloWas_, tab_};
        if (player_)
            for (const auto& t : player_->tracks()) h.sound.emplace_back(t.muted, t.volume);
        close();
        tab_ = h.tab;
        return h;
    }

    void takeBack(const Held& h, const std::wstring& file) {
        open(file);
        tab_ = h.tab;
        if (!player_) return;
        in_ = h.in;
        out_ = h.out;
        setView(h.viewLength, h.viewFrom, 0);
        for (size_t i = 0; i < std::min(h.sound.size(), player_->tracks().size()); ++i) {
            player_->tracks()[i].muted = h.sound[i].first;
            player_->tracks()[i].volume = h.sound[i].second;
        }
        solo_ = h.solo;
        soloWas_ = h.soloWas;
        player_->seek(h.at);
    }

    // Stars the marked clips, or takes the stars off if all have one.
    void starMarked() {
        std::vector<std::wstring> files;
        bool all = true;
        for (const auto& i : items_)
            if (i.indexed && marked_.contains(i.file)) {
                files.push_back(i.file);
                all = all && i.starred;
            }
        if (files.empty()) return;
        try {
            library_.setStarred(files, !all);
            for (auto& i : items_)
                if (i.indexed && marked_.contains(i.file)) i.starred = !all;
        } catch (const std::exception& e) {
            problem_ = std::string("Stars not saved: ") + e.what();
        }
        checkIndex(library_);
    }

    // file: as in selected_. The export's own path is a full one, as the clip folder can change while it runs.
    bool beingExported(const std::wstring& file) const { return exporting_ && samePath(library_.root() / file, exportFrom_); }

    // Asks first, about all clips but the one being exported.
    void askDiscardMarked() {
        discard_ = {};
        for (const auto& i : items_) {
            if (!marked_.contains(i.file)) continue;
            if (beingExported(i.file)) discard_.skipped = true;
            else discard_.clips.push_back(i);
        }
        discard_.open = !discard_.clips.empty();
        if (!discard_.open && discard_.skipped) problem_ = kHeld;
    }

    void discard(const std::vector<std::wstring>& files) {
        problem_.clear();
        note_.clear();
        const auto held = letGo(files);
        std::string failed;  // the first reason
        size_t kept = 0;
        bool currentKept = false;
        thumbs_->pause(true);  // it would hold a clip open too
        for (const auto& file : files) {
            const fs::path path = library_.root() / file;
            std::string why;
            if (beingExported(file)) {  // an export may have started since the question
                why = "it is being exported";
            } else {
                try {
                    recycle(path);
                } catch (const std::exception& e) {
                    why = e.what();
                } catch (const winrt::hresult_error& e) {
                    why = utf8(std::wstring(e.message()));
                }
            }
            if (why.empty()) {
                if (exported_ == path) clearResult();
                continue;
            }
            if (!kept++) failed = why;
            if (held && lower(file) == lower(held->file)) currentKept = true;
        }
        thumbs_->pause(false);
        if (held && currentKept) takeBack(*held, held->file);
        if (kept) problem_ = (files.size() == 1 ? "Not deleted: " : std::to_string(kept) + " of " + std::to_string(files.size()) + " not deleted: ") + failed;
        else note_ = "In the Recycle Bin: " + (files.size() == 1 ? utf8(fs::path(files[0]).stem()) : std::to_string(files.size()) + " clips");
        // Their entries in the index go with the next clip that is saved, like that of a clip deleted in Explorer.
        scan();
    }

    // Renames or moves files with `move`, while nothing here has them open. The clip in the editor stays there.
    void relocate(std::vector<std::wstring> files, const std::function<ClipLibrary::Moved(const std::vector<std::wstring>&)>& move) {
        problem_.clear();
        note_.clear();
        std::string failed;
        if (std::erase_if(files, [&](const auto& f) { return beingExported(f); })) failed = "The clip that is being exported stays as it is.";
        if (!files.empty()) {
            const auto held = letGo(files);
            const auto result = std::tuple(exported_, exportFailed_, exportSaid_);
            std::wstring now = held ? held->file : L"";
            ClipLibrary::Moved m;
            thumbs_->pause(true);
            try {
                m = move(files);
                if (m.failed) failed = std::to_string(m.failed) + " clip(s) are in use and stayed where they were.";
            } catch (const std::exception& e) {
                failed = std::string("Not renamed: ") + e.what();
            }
            thumbs_->pause(false);
            for (const auto& [from, to] : m.files)
                if (held && lower(from) == lower(held->file)) now = to;
            if (held) {
                takeBack(*held, now);
                std::tie(exported_, exportFailed_, exportSaid_) = result;
            }
            for (const auto& [from, to] : m.files)
                if (samePath(library_.root() / from, exported_)) {
                    exported_ = library_.root() / to;
                    break;
                }
        }
        if (!failed.empty()) problem_ = failed;
        scan();
    }

    void renameClip(const std::wstring& file, const std::wstring& name) {
        relocate({file}, [&](const auto&) {
            return ClipLibrary::Moved{1, 0, {{file, library_.rename(file, name)}}};
        });
    }

    // A game that is already there keeps its own spelling, so that a merge doesn't end as two groups.
    std::wstring knownGame(const std::wstring& name, const std::wstring& except = L"") const {
        for (const auto& g : library_.games())
            if (g != except && lower(g) == lower(name)) return g;
        return name;
    }

    void reassign(const std::vector<std::wstring>& files, const std::wstring& name) {
        relocate(files, [&, game = knownGame(name)](const auto& f) { return library_.moveFiles(f, game); });
    }

    // Also merges, if there already is a game of the new name. New clips from `apps` follow.
    void renameGame(const std::wstring& from, const std::wstring& name, const std::vector<std::wstring>& apps) {
        const std::wstring to = knownGame(name, from);
        if (to == from) return;
        std::vector<std::wstring> files;
        for (const auto& c : library_.clips())
            if (c.game == from) files.push_back(c.file);
        // First, so that a clip saved meanwhile goes to the right place.
        const bool ruled = apps.empty() || change([&](Config& c) {
            for (const auto& exe : apps) c.setRule({exe, to, false});
        });
        const bool shown = group_ == utf8(from);
        relocate(std::move(files), [&](const auto& f) { return library_.moveFiles(f, to); });
        if (shown && groups_.contains(utf8(to))) group_ = utf8(to);
        if (!ruled && problem_.empty()) problem_ = "New clips keep the old name. " + settingsProblem_;
    }

    // The apps whose clips belong to this game: by a rule, or without one because most of their clips
    // are in it. An app with a single clip that was filed here by hand isn't one of them.
    std::vector<std::wstring> appsOf(const std::wstring& game) const {
        std::vector<std::wstring> out;
        for (const auto& r : cfg_.apps)
            if (!r.ignore && r.name == game) out.push_back(r.exe);
        std::map<std::wstring, int> balance;
        for (const auto& c : library_.clips())
            if (!c.exe.empty()) balance[lower(c.exe)] += c.game == game ? 1 : -1;
        for (const auto& c : library_.clips())
            if (const auto b = balance.find(lower(c.exe)); b != balance.end()) {
                if (b->second > 0 && !cfg_.rule(c.exe)) out.push_back(c.exe);
                balance.erase(b);
            }
        return out;
    }

    // The clip and its trim stay as they are for the way back.
    void show(Tab tab) {
        if (tab != Tab::Editor && player_) player_->pause();
        tab_ = tab;
        listening_ = false;
        hotkeyNote_.clear();
        if (tab == Tab::Settings) {
            refreshStorage();
            refreshMicrophones();
            startupBlocked_ = startupBlocked();
        }
    }

    // ---- settings

    // Takes over settings from the file, whoever changed them.
    void apply(Config next) {
        const Config old = std::exchange(cfg_, std::move(next));
        configProblem_.clear();
        limitBytes_ = exportLimit(cfg_);
        av1_ = cfg_.exportCodec == L"av1";
        try {
            if (old.clipFolder != cfg_.clipFolder) openFolder(recorderFolder(file_, cfg_));
        } catch (const std::exception& e) {
            settingsProblem_ = std::string("The clip folder can't be shown: ") + e.what();
        }
        if (tab_ == Tab::Settings) refreshStorage();
    }

    void loadConfig() {
        try {
            apply(file_.load());
        } catch (const std::exception& e) {
            configProblem_ = e.what();
        }
    }

    // The recorder notices the new file within a second.
    bool change(const std::function<void(Config&)>& edit) {
        settingsProblem_.clear();
        try {
            apply(file_.update(edit));
            return true;
        } catch (const std::exception& e) {
            settingsProblem_ = std::string("Not saved: ") + e.what();
            return false;
        }
    }

    // The recorder does the same when it sees the setting, but it may not be running.
    void startWithWindows(bool on) {
        if (!change([on](Config& c) { c.startWithWindows = on; })) return;
        try {
            setStartup(on);
        } catch (const std::exception& e) {
            change([on](Config& c) { c.startWithWindows = !on; });
            settingsProblem_ = std::string("Not changed: ") + e.what();
        }
        startupBlocked_ = startupBlocked();
    }

    // Up at once, down at 40 dB a second. True if there is something new to draw.
    bool updateMeters(bool live) {
        const double now = nowSec();
        if (live && now < metersAt_) return false;
        const float fall = float(std::min(now - metersAt_ + 0.033, 1.0) * 40);
        metersAt_ = now + 0.033;
        const RecorderLevels levels = live ? readLevels() : RecorderLevels();
        const auto old = meters_;
        const auto next = [&](std::optional<float>& shown, float peak) {
            if (peak < 0) return shown.reset();
            const float db = std::clamp(20 * std::log10(std::max(peak, 1e-6f)), Player::kQuiet, 0.f);
            shown = std::max(db, shown.value_or(Player::kQuiet) - fall);
        };
        next(meters_[0], levels.sound);
        next(meters_[1], levels.mic);
        return meters_ != old;
    }

    // Runs f on the library new clips go into, which may not be the one on show.
    template <class F>
    void withRecorderLibrary(F&& f) {
        const fs::path folder = recorderFolder(file_, cfg_);
        if (folder == library_.root()) {
            f(library_);
            return checkIndex(library_);
        }
        ClipLibrary other(folder);
        checkIndex(other);
        f(other);
        checkIndex(other);
    }

    void refreshStorage() {
        storage_ = {};
        try {
            const fs::path folder = recorderFolder(file_, cfg_);
            withRecorderLibrary([&](const ClipLibrary& l) {
                storage_.clips = l.usage();
                storage_.last = l.last();
            });
            ULARGE_INTEGER free{}, total{};
            if (GetDiskFreeSpaceExW(folder.c_str(), &free, &total, nullptr)) {
                storage_.free = int64_t(free.QuadPart);
                storage_.total = int64_t(total.QuadPart);
            }
            storage_.folder = utf8(folder.native());
        } catch (const std::exception& e) {
            settingsProblem_ = std::string("The clip folder can't be read: ") + e.what();
        }
    }

    void refreshMicrophones() {
        mics_.clear();
        try {
            for (const auto& m : AudioDevices().microphones())
                if (std::find(mics_.begin(), mics_.end(), m.name) == mics_.end()) mics_.push_back(m.name);
        } catch (const std::exception&) {
            // The list then has only the default and Off.
        } catch (const winrt::hresult_error&) {
        }
    }

    // Asks first if the storage limit would delete clips that are in this folder now.
    bool confirmLimit(const fs::path& folder, double gb, const wchar_t* question) {
        if (gb <= 0) return true;
        Config c;
        c.storageLimitGB = gb;
        ClipLibrary library(folder);
        const auto p = library.prune(c.storageLimitBytes(), L"", true);
        checkIndex(library);
        if (p.deleted.empty()) return true;
        const std::wstring text = L"The clips in this folder already use " + wide(gigabytes(library.usage().total)) +
            L". After the next save, the oldest " + std::to_wstring(p.deleted.size()) +
            L" unstarred clip(s) or more will be permanently deleted, not moved to the Recycle Bin.\n\n" + question;
        return MessageBoxW(wnd_, text.c_str(), kAppName, MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES;
    }

    void setLimit(double gb) {
        settingsProblem_.clear();
        try {
            if (confirmLimit(recorderFolder(file_, cfg_), gb, L"Set this limit?")) change([gb](Config& c) { c.storageLimitGB = gb; });
        } catch (const std::exception& e) {
            settingsProblem_ = std::string("Not saved: ") + e.what();
        }
    }

    void setFolder(const std::wstring& folder) {  // empty = the default one
        settingsProblem_.clear();
        try {
            Config c = cfg_;
            c.clipFolder = folder;
            const fs::path to = recorderFolder(file_, c);
            // Better to hear it now than when a clip is lost.
            const winrt::file_handle test(CreateFileW((to / L"clips and snips test.tmp").c_str(), GENERIC_WRITE, 0, nullptr,
                                                      CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr));
            if (!test) throw std::runtime_error("no files can be written to " + utf8(to.native()));
            if (confirmLimit(to, cfg_.storageLimitGB, L"Use this folder?")) change([&](Config& n) { n.clipFolder = folder; });
        } catch (const std::exception& e) {
            settingsProblem_ = std::string("Not saved: ") + e.what();
        }
    }

    // ---- the recorder

    static com_ptr<ID3D11ShaderResourceView> iconImage(ID3D11Device* dev, const std::wstring& exe, int px) {
        com_ptr<ID3D11ShaderResourceView> view;
        const auto pixels = appIcon(exe, px);
        if (pixels.empty()) return view;
        const CD3D11_TEXTURE2D_DESC d(DXGI_FORMAT_B8G8R8A8_UNORM, UINT(px), UINT(px), 1, 1);
        const D3D11_SUBRESOURCE_DATA data{pixels.data(), UINT(px) * 4, 0};
        com_ptr<ID3D11Texture2D> tex;
        if (SUCCEEDED(dev->CreateTexture2D(&d, &data, tex.put()))) dev->CreateShaderResourceView(tex.get(), nullptr, view.put());
        return view;
    }

    void loadIcon() {
        const std::wstring path = recorder_ ? recorder_->path : L"";
        if (path == iconPath_ && scale_ == iconScale_) return;
        iconPath_ = path;
        iconScale_ = scale_;
        largeIcon_ = iconImage(dev_.get(), path, int(40 * scale_));
    }

    // Asks once, when a list opens: looking at every window takes too long for each frame.
    void refreshWindows() {
        windows_ = listWindows();
        std::erase_if(windows_, [](const Win& w) { return w.path.empty() || w.pid == GetCurrentProcessId(); });
    }

    void capture(HWND target) {
        settingsProblem_.clear();
        if (!requestCapture(target)) settingsProblem_ = "The recorder can't be reached.";
    }

    // The recorder is this exe without arguments, a process of its own that has no window. It shows here once it is up.
    void startRecorder() {
        settingsProblem_.clear();
        if (const winrt::handle other(OpenMutexW(SYNCHRONIZE, FALSE, kRecorderMutex)); other) {
            settingsProblem_ = "A recorder that this window can't talk to is already running. Close it from its dot in the tray first.";
            return;
        }
        const std::wstring exe = ownExe(), folder = fs::path(exe).parent_path();
        std::wstring command = L"\"" + exe + L"\"";
        STARTUPINFOW si{sizeof si};
        PROCESS_INFORMATION pi{};
        // The priority is given, as it would take over the low one this window has during an export.
        if (!CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, NORMAL_PRIORITY_CLASS, nullptr, folder.c_str(), &si, &pi)) {
            settingsProblem_ = "The recorder didn't start (error " + std::to_string(GetLastError()) + ").";
            return;
        }
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        startingUntil_ = nowSec() + 5;
    }

    void ignoreApp(const std::wstring& exe) {
        change([&](Config& c) { c.setRule({exe, L"", true}); });
    }

    void pickIgnored() {
        com_ptr<IFileOpenDialog> d;
        if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(d.put())))) {
            settingsProblem_ = "The file picker didn't open.";
            return;
        }
        FILEOPENDIALOGOPTIONS options = 0;
        d->GetOptions(&options);
        d->SetOptions(options | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST);
        d->SetTitle(L"Program to ignore");
        const COMDLG_FILTERSPEC programs{L"Programs", L"*.exe"};
        d->SetFileTypes(1, &programs);
        com_ptr<IShellItem> item;
        wchar_t* path = nullptr;
        if (FAILED(d->Show(wnd_)) || FAILED(d->GetResult(item.put())) || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) return;
        const std::wstring exe = path;
        CoTaskMemFree(path);
        ignoreApp(exe);
    }

    enum class Naming { App, Clip, Clips, Game };  // what the box for a new name is about

    void askRename(const std::wstring& path, const std::wstring& game) {
        settingsProblem_.clear();
        rename_ = {};
        rename_.path = path;
        try {
            withRecorderLibrary([&](const ClipLibrary& l) {
                rename_.games = l.games();
                rename_.existing = l.countElsewhere(path, L"");
            });
        } catch (const std::exception& e) {
            settingsProblem_ = std::string("The clip folder can't be read: ") + e.what();
        }
        addRuledGames();
        rename_.move = rename_.existing > 0;
        setRenameText(game);
        rename_.open = true;
    }

    void addRuledGames() {
        for (const auto& r : cfg_.apps)
            if (!r.ignore && std::find(rename_.games.begin(), rename_.games.end(), r.name) == rename_.games.end()) rename_.games.push_back(r.name);
    }

    // The same box for clips in the library: a new name for one, another game for some, or a new name for a game.
    void askRename(Naming what, std::vector<std::wstring> files, const std::wstring& name) {
        rename_ = {};
        rename_.what = what;
        rename_.files = std::move(files);
        rename_.from = name;
        if (what != Naming::Clip) {
            rename_.games = library_.games();
            addRuledGames();
        }
        if (what == Naming::Game) rename_.apps = appsOf(name);
        rename_.move = !rename_.apps.empty();
        setRenameText(name);
        rename_.open = true;
    }

    // Three bytes at most for each of these, so nothing is cut in the middle of a letter.
    static constexpr size_t kLongestName = 255;
    using NameText = char[kLongestName * 3 + 1];
    static void setText(NameText& to, const std::wstring& name) {
        snprintf(to, sizeof to, "%s", utf8(name.substr(0, kLongestName)).c_str());
    }
    static std::wstring trimmed(const char* text) {
        std::wstring name = wide(text);
        while (!name.empty() && name.back() == L' ') name.pop_back();
        while (!name.empty() && name.front() == L' ') name.erase(0, 1);
        return name;
    }
    void setRenameText(const std::wstring& name) { setText(rename_.name, name); }

    // The recorder reads the new name from config.json; the clips are moved from here.
    void rename(const std::wstring& path, const std::wstring& name, bool move) {
        if (!change([&](Config& c) { c.setRule({path, name, false}); }) || !move) return;
        // The clip in the editor is held open, which would keep it from moving.
        const auto open = std::find_if(library_.clips().begin(), library_.clips().end(), [&](const Clip& c) { return lower(c.file) == lower(selected_); });
        if (open != library_.clips().end() && lower(open->exe) == lower(path) && open->game != name && !beingExported(selected_)) {
            const Tab tab = tab_;
            close();
            tab_ = tab;
        }
        try {
            ClipLibrary::Moved m;
            withRecorderLibrary([&](ClipLibrary& l) { m = l.moveTo(path, name); });
            if (m.failed) settingsProblem_ = std::to_string(m.failed) + " clip(s) are in use and stayed where they were.";
        } catch (const std::exception& e) {
            settingsProblem_ = std::string("Moving the clips failed: ") + e.what();
        }
        scan();
    }

    void pickFolder() {
        com_ptr<IFileOpenDialog> d;
        if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(d.put())))) {
            settingsProblem_ = "The folder picker didn't open.";
            return;
        }
        FILEOPENDIALOGOPTIONS options = 0;
        d->GetOptions(&options);
        d->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
        d->SetTitle(L"Folder for new clips");
        com_ptr<IShellItem> item;
        if (SUCCEEDED(SHCreateItemFromParsingName(wide(storage_.folder).c_str(), nullptr, IID_PPV_ARGS(item.put())))) d->SetFolder(item.get());
        item = nullptr;
        wchar_t* path = nullptr;
        if (FAILED(d->Show(wnd_)) || FAILED(d->GetResult(item.put())) || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) return;
        const std::wstring folder = path;
        CoTaskMemFree(path);
        setFolder(folder);
    }

    // While the hotkey button waits for keys, they come here. True = nobody else gets this one.
    bool hotkeyInput(UINT m, WPARAM w, LPARAM l) {
        const bool down = m == WM_KEYDOWN || m == WM_SYSKEYDOWN, typed = m == WM_CHAR || m == WM_SYSCHAR;
        // What the chosen keys still send until another one goes down: Alt+Space would open the window's menu.
        if (down && !(l & (1 << 30))) swallow_ = false;
        if (!listening_) return swallow_ && (down || typed || m == WM_SYSKEYUP);
        if (typed) return true;
        const bool printScreen = (m == WM_KEYUP || m == WM_SYSKEYUP) && w == VK_SNAPSHOT;  // sends nothing else
        if (!down && !printScreen) return m == WM_SYSKEYUP;
        if (m == WM_SYSKEYDOWN && w == VK_F4) return false;  // still closes the window
        if (w == VK_SHIFT || w == VK_CONTROL || w == VK_MENU || w == VK_LWIN || w == VK_RWIN) return true;
        const auto held = [](int vk) { return GetKeyState(vk) < 0; };
        Hotkey hk;
        hk.mods = (held(VK_CONTROL) ? MOD_CONTROL : 0) | (held(VK_MENU) ? MOD_ALT : 0) | (held(VK_SHIFT) ? MOD_SHIFT : 0) |
                  (held(VK_LWIN) || held(VK_RWIN) ? MOD_WIN : 0);
        hk.vk = UINT(w);
        hotkeyNote_.clear();
        if (w != VK_ESCAPE) {
            const std::wstring text = hk.text();
            if (text.empty()) {
                hotkeyNote_ = "That key can't be used. Try a letter, a digit or an F key.";
                return true;
            }
            try {
                Hotkey::parse(text);
            } catch (const std::exception&) {  // the one rule text() doesn't cover
                hotkeyNote_ = "Add Ctrl, Alt or Win, or that key stops working everywhere else.";
                return true;
            }
            change([&](Config& c) { c.hotkey = text; });
        }
        listening_ = false;
        swallow_ = true;
        return true;
    }

    // ---- actions

    void playPause() {
        if (player_->playing()) return player_->pause();
        // Only the trim plays: from its start if the picture is outside it or its last one.
        const auto [from, to] = player_->shownFrame();
        if (to <= in_ + 0.001 || to >= out_ - player_->frameTime() / 2) player_->seek(in_);
        player_->play(out_);
    }

    // A time within the last picture an export keeps.
    double lastKept() const { return std::max(in_, out_ - 0.002); }

    void resetTrim() {
        in_ = 0;
        out_ = player_->duration();
        retarget();
    }

    // After the end of the trim moved: playback stops at the new one.
    void retarget() {
        if (!player_->playing()) return;
        player_->pause();
        if (player_->shownFrame().second < out_ - player_->frameTime() / 2) player_->play(out_);
    }

    void jump(double t) {
        const bool was = player_->playing();
        player_->pause();
        if (was) t = std::clamp(t, in_, lastKept());
        player_->seek(t);
        if (was) player_->play(out_);
    }

    // Only the trim plays, so not if the playhead was let go outside it.
    void resumeAfterDrag() {
        if (resume_ && draggedTo_ >= in_ && draggedTo_ < out_ - 0.001) player_->play(out_);
    }

    void step(double t) {
        player_->pause();
        player_->seek(t);
    }

    void keys() {
        const auto& io = ImGui::GetIO();
        if (io.WantTextInput || io.KeyAlt || !player_ || tab_ != Tab::Editor) return;
        if (ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup)) return;  // Escape and the like are for that
        const auto hit = [](ImGuiKey k, bool repeat = false) { return ImGui::IsKeyPressed(k, repeat); };
        if (io.KeyCtrl) {
            if (io.KeyShift && hit(ImGuiKey_S) && !exporting_) later_ = [this] { saveAs(preset_); };
            return;
        }
        const auto [from, to] = player_->shownFrame();
        if (hit(ImGuiKey_Space)) playPause();
        if (hit(ImGuiKey_LeftArrow, true)) jump(from - 1);
        if (hit(ImGuiKey_RightArrow, true)) jump(from + 1);
        if (hit(ImGuiKey_Comma, true)) step(from - 0.002);
        if (hit(ImGuiKey_Period, true)) step(to + 0.002);
        if (hit(ImGuiKey_Home)) jump(in_);
        if (hit(ImGuiKey_End)) jump(lastKept());
        // Not while a handle is dragged, which would move it right back.
        if (!dragging_ && hit(ImGuiKey_I)) in_ = std::clamp(from, 0.0, std::max(0.0, out_ - player_->frameTime()));
        if (!dragging_ && hit(ImGuiKey_O)) {  // the picture that shows is the last one kept
            out_ = std::clamp(to, std::min(in_ + player_->frameTime(), player_->duration()), player_->duration());
            retarget();
        }
        if (hit(ImGuiKey_S)) toggleStar(selected_);
        if (hit(ImGuiKey_Escape)) close();
    }

    // Copied as it is, under Discord's size limit, at least 1440p, or under a size limit of its own.
    enum class Preset { Original, Discord, YouTube, Compressed };

    int64_t sizeLimit(Preset preset) const { return preset == Preset::Compressed ? std::llround(customLimitMB_ * 1e6) : limitBytes_; }
    bool encodesAv1(Preset preset) const { return preset == Preset::Compressed ? customAv1_ : av1_; }

    // An unused name in the folder for exports.
    fs::path exportPath(Preset preset) const {
        const std::wstring suffix = preset == Preset::Original  ? L"trim"
                                    : preset == Preset::YouTube ? L"YouTube"
                                                                : wide(limitText(sizeLimit(preset))) + (encodesAv1(preset) ? L" AV1" : L"");
        return ClipLibrary::exportPath(library_.root(), library_.root() / selected_, suffix);
    }

    void saveAs(Preset preset) {
        if (!player_ || exporting_) return;
        const auto failed = [&](const std::string& why) {
            clearResult();
            exportFailed_ = "Export failed: " + why;
        };
        try {
            const fs::path usual = exportPath(preset);
            com_ptr<IFileSaveDialog> d;
            check(CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(d.put())), "open the save dialog");
            FILEOPENDIALOGOPTIONS options = 0;
            d->GetOptions(&options);
            d->SetOptions(options | FOS_FORCEFILESYSTEM | FOS_OVERWRITEPROMPT | FOS_STRICTFILETYPES);
            const COMDLG_FILTERSPEC type{L"MP4 video", L"*.mp4"};
            d->SetFileTypes(1, &type);
            d->SetDefaultExtension(L"mp4");
            d->SetTitle(L"Save the export as");
            d->SetFileName(usual.filename().c_str());
            com_ptr<IShellItem> item;
            if (SUCCEEDED(SHCreateItemFromParsingName(usual.parent_path().c_str(), nullptr, IID_PPV_ARGS(item.put())))) d->SetFolder(item.get());
            item = nullptr;
            wchar_t* path = nullptr;
            if (FAILED(d->Show(wnd_)) || FAILED(d->GetResult(item.put())) || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) return;
            const fs::path to = path;
            CoTaskMemFree(path);
            std::error_code ec;
            if (lower(to.extension()) != L".mp4") return failed("the name has to end in .mp4");
            if (fs::equivalent(to, library_.root() / selected_, ec)) return failed("that is the clip itself; pick another name");
            startExport(preset, to);
        } catch (const std::exception& e) {
            failed(e.what());
        }
    }

    void clearResult() {
        exported_.clear();
        exportFailed_.clear();
        exportSaid_.clear();
    }

    // to: empty = the usual folder and name.
    void startExport(Preset preset, const fs::path& to = {}) {
        if (exporting_) return;
        if (exportThread_.joinable()) exportThread_.join();
        TrimJob job;
        job.from = library_.root() / selected_;
        job.in = in_;
        job.out = out_;
        job.separate = separate_;
        for (const auto& t : player_->tracks()) {
            job.muted.push_back(t.muted);
            job.volume.push_back(t.volume);
        }
        problem_.clear();
        clearResult();
        note_.clear();
        progress_ = 0;
        exportError_.clear();
        cancel_ = false;
        exportingAs_ = preset;
        exportFrom_ = job.from;
        try {
            job.to = to.empty() ? exportPath(preset) : to;
            exporting_ = true;
            // A running game goes first. The window keeps up, being the higher thread of the two.
            if (preset != Preset::Original) {
                SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
            }
            exportThread_ = std::thread([this, job, preset, av1 = encodesAv1(preset), limit = sizeLimit(preset), h = wnd_] {
                try {
                    result_ = preset == Preset::Original  ? exportTrim(job, progress_, cancel_)
                              : preset == Preset::YouTube ? exportYouTube(job, progress_, cancel_)
                                                          : exportSized(job, limit, progress_, cancel_, av1);
                } catch (const std::exception& e) {
                    exportError_ = e.what();
                }
                exportDone_ = true;
                PostMessageW(h, WM_WAKE, 0, 0);
            });
            exportTo_ = job.to;
        } catch (const std::exception& e) {
            exporting_ = false;
            normalPriority();
            exportFailed_ = "Export failed: " + std::string(e.what());
        }
    }

    void finishExport() {
        if (!exportDone_.exchange(false)) return;
        exportThread_.join();
        exporting_ = false;
        normalPriority();
        // Another clip may be open by now. The result in the right panel is only for the open clip's own export.
        const bool own = !selected_.empty() && samePath(library_.root() / selected_, exportFrom_);
        // If the clipboard is in use, the usual message and the Copy file button remain.
        const bool copied = exportError_.empty() && exportingAs_ == Preset::Discord && cfg_.copyAfterExport && copyFile(wnd_, exportTo_);
        if (!exportError_.empty()) {
            if (cancel_) return;
            if (own) exportFailed_ = "Export failed: " + exportError_;
            else problem_ = "Export of " + utf8(exportFrom_.stem()) + " failed: " + exportError_;
        } else if (own) {
            exported_ = exportTo_;
            if (copied) exportSaid_ = "Copied \xC2\xB7 " + megabytes(result_.bytes);
        } else note_ = (copied ? "Exported and copied " : "Exported ") + utf8(exportTo_.filename());
        if (exportError_.empty() && exportingAs_ == Preset::Discord) pruneExports();
    }

    // What can't be deleted now goes after a later export.
    void pruneExports() {
        try {
            if (!library_.pruneExports(15, exportTo_).deleted.empty()) scan();
        } catch (const std::exception&) {  // the index is busy
        }
        checkIndex(library_);
    }

    static void normalPriority() {
        SetPriorityClass(GetCurrentProcess(), NORMAL_PRIORITY_CLASS);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
    }

    static std::string limitText(int64_t limit) {
        char buf[32];
        snprintf(buf, sizeof buf, "%gMB", double(limit) / 1e6);
        return buf;
    }

    // How large an export would be as the trim stands now, and what it does to the clip. The second is for the tooltip.
    using Forecast = std::pair<std::string, std::string>;

    static constexpr char kOutput[] = "Output: ";

    Forecast losslessForecast(int unmuted) const {
        const double start = snapToKeyframe(player_->keyframes(), in_), seconds = std::max(0.0, out_ - start);
        // videoRate() is what H.264 would need; this is a copy, so its real size counts.
        const double video = double(player_->videoRate(start, out_)) * (player_->codec() == AV_CODEC_ID_AV1 ? kAv1Rate : 1);
        const int sound = !unmuted ? 0 : separate_ && unmuted > 1 ? unmuted + 1 : 1;
        const std::string text = std::string(kOutput) + "~" + megabytes(int64_t((video + sound * 192'000.0) * seconds / 8)) + " \xC2\xB7 lossless";
        if (in_ - start < 0.05) return {text, "Starts exactly at your mark."};
        char early[48];
        snprintf(early, sizeof early, " \xC2\xB7 starts %.1f s early", in_ - start);
        return {text + early, "A lossless cut can only start on a keyframe,\nso it begins a little before your mark."};
    }

    bool anySound() const {
        const auto& tracks = player_->tracks();
        return std::any_of(tracks.begin(), tracks.end(), [](const auto& t) { return !t.muted; });
    }

    Forecast youTubeForecast() const {
        const SIZE s = player_->size();
        const auto p = planYouTube(s.cx, s.cy, player_->frameRate());
        const auto bytes = int64_t(double(p.videoRate + (anySound() ? p.audioRate : 0)) * (out_ - in_) / 8);
        char buf[64];
        snprintf(buf, sizeof buf, "%d\xC3\x97%d \xC2\xB7 %.4g fps \xC2\xB7 ~", p.width, p.height, double(p.fps) / p.every);
        const std::string text = std::string(kOutput) + buf + megabytes(bytes);
        snprintf(buf, sizeof buf, "The clip is %ld\xC3\x97%ld. Encoded at %.0f Mbps.", s.cx, s.cy, double(p.videoRate) / 1e6);
        return {text, buf};
    }

    Forecast sizedForecast() const {
        const int64_t limit = sizeLimit(preset_);
        const SIZE s = player_->size();
        const auto p = planSized(s.cx, s.cy, player_->frameRate(), player_->videoRate(in_, out_), out_ - in_, limit, encodesAv1(preset_));
        char buf[64];
        if (!p) {
            snprintf(buf, sizeof buf, "Too long for %g MB \xC2\xB7 trim it first", double(limit) / 1e6);
            return {buf, ""};
        }
        const auto bytes = int64_t(double(p->videoRate + (anySound() ? p->audioRate : 0)) * (out_ - in_) / 8);
        // Resolution and frame rate only show when the export lowers them.
        std::string text = kOutput, detail;
        if (p->width < s.cx || p->height < s.cy) {
            snprintf(buf, sizeof buf, "%d\xC3\x97%d \xC2\xB7 ", p->width, p->height);
            text += buf;
            snprintf(buf, sizeof buf, "The clip is %ld\xC3\x97%ld. ", s.cx, s.cy);
            detail += buf;
        }
        if (p->every > 1) {
            snprintf(buf, sizeof buf, "%.0f fps \xC2\xB7 ", double(p->fps) / p->every);
            text += buf;
            snprintf(buf, sizeof buf, "The clip is %d fps. ", p->fps);
            detail += buf;
        }
        text += "~" + megabytes(std::min(bytes, limit));
        if (p->quality < 0.7) return {text + " (poor quality)", detail + "A shorter trim helps."};
        if (p->quality < 1.25) return {text + " (soft motion)", detail + "Fast motion will look soft."};
        if (p->quality < 1.8) return {text + " (slightly soft motion)", detail + "Fast motion will soften a little."};
        return {text, detail + "Should look sharp."};
    }

    // One line right above the Export button, or two in a narrow panel. The room is always
    // that of the longest forecast, so the buttons stay put while the trim is dragged.
    void drawForecast(const Forecast& forecast) const {
        const char* longest = "Output: 0000\xC3\x97" "0000 \xC2\xB7 000 fps \xC2\xB7 ~000 MB (slightly soft motion)";
        const float width = ImGui::GetContentRegionAvail().x;
        const float room = ImGui::CalcTextSize(longest, nullptr, false, width).y;
        const float height = ImGui::CalcTextSize(forecast.first.c_str(), nullptr, false, width).y;
        ImGui::PushStyleColor(ImGuiCol_Text, kMauve);
        ImGui::TextWrapped("%s", forecast.first.c_str());
        ImGui::PopStyleColor();
        if (!forecast.second.empty()) ImGui::SetItemTooltip("%s", forecast.second.c_str());
        if (room > height) ImGui::SetCursorPosY(ImGui::GetCursorPosY() + room - height);
    }

    // ---- drawing

    void draw() {
        finishExport();
        if (tab_ == Tab::Editor && selected_.empty()) tab_ = Tab::Library;  // its clip has just been deleted
        keys();
        const ImGuiViewport* vp = ImGui::GetMainViewport();
        // A small window needs the room for the timeline. Only when it gets there, so the button still works.
        if (const bool roomy = vp->Size.x >= 1100 * scale_; roomy != roomy_) {
            roomy_ = roomy;
            if (!roomy) railOpen_ = false;
        }
        ImGui::SetNextWindowPos(vp->Pos);
        ImGui::SetNextWindowSize(vp->Size);
        ImGui::Begin("main", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                          ImGuiWindowFlags_NoBringToFrontOnFocus);
        drawTopBar(vp);
        if (tab_ == Tab::Library) {
            ImGui::BeginChild("library", {0, 0}, 0, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
            drawLibrary();
            ImGui::EndChild();
        } else if (tab_ == Tab::Editor) {
            drawEditor();
        } else {
            ImGui::BeginChild("settings");
            drawSettings();
            ImGui::EndChild();
        }
        drawRename();
        drawDiscard();
        ImGui::End();
    }

    // The two tabs, or what is open in the editor, and always the recorder on the right.
    void drawTopBar(const ImGuiViewport* vp) {
        const float pad = std::floor(7 * scale_), side = ImGui::GetStyle().WindowPadding.x, height = ImGui::GetFrameHeight() + pad * 2;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const float bottom = vp->Pos.y + height;
        dl->AddLine({vp->Pos.x, bottom}, {vp->Pos.x + vp->Size.x, bottom}, kHairline);
        ImGui::SetCursorPos({side, pad});
        const float left = drawRecorder(vp->Pos.x + vp->Size.x - side, tab_ == Tab::Editor);
        ImGui::SetCursorPos({side, pad});
        if (tab_ == Tab::Editor) {
            drawEditorBar(left - 16 * scale_);
        } else {
            const auto tab = [&](const char* name, Tab t) {
                const float inset = std::floor(12 * scale_), text = ImGui::CalcTextSize(name).x;
                const ImVec2 at = ImGui::GetCursorScreenPos(), size{text + inset * 2, ImGui::GetFrameHeight()};
                if (ImGui::InvisibleButton(name, size) && tab_ != t) show(t);
                const bool on = tab_ == t, hover = ImGui::IsItemHovered();
                if (hover) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                dl->AddText({at.x + inset, at.y + ImGui::GetStyle().FramePadding.y}, on || hover ? kText : kMauve, name);
                if (on) dl->AddRectFilled({at.x + inset, bottom - 2 * scale_}, {at.x + inset + text, bottom}, kTaupe);
            };
            tab("Library", Tab::Library);
            ImGui::SameLine(0, 0);
            tab("Settings", Tab::Settings);
        }
        ImGui::SetCursorPos({side, height + std::floor(10 * scale_)});
    }

    // Back, the clip's name with its star, and what it is of. All of it left of `right`.
    void drawEditorBar(float right) {
        // The clip stays open for the way back.
        if (ImGui::Button("<  Library")) later_ = [this] { show(Tab::Library); };
        ImGui::SetItemTooltip("Back to the library. Esc also closes the clip.");
        ImGui::SameLine();
        if (iconButton("##rail", Icon::Sidebar, railOpen_ ? "Hide the clip list" : "Show the clip list", railOpen_)) railOpen_ = !railOpen_;
        ImGui::SameLine();
        const auto item = std::find_if(items_.begin(), items_.end(), [&](const Item& i) { return i.file == selected_; });
        const bool found = item != items_.end(), known = found && item->indexed, starred = known && item->starred;
        const std::string about = found ? item->group + ", " + localTime(item->time) : "";
        const float gap = ImGui::GetStyle().ItemSpacing.x, icon = std::floor(ImGui::GetFrameHeight() * 1.3f);
        const float all = right - ImGui::GetCursorScreenPos().x - icon - gap, wide = ImGui::CalcTextSize(about.c_str()).x + gap;
        const bool room = all - wide > 160 * scale_;  // the name matters more
        drawTitle(std::max(1.f, all - (room ? wide : 0)));
        ImGui::SameLine();
        ImGui::BeginDisabled(!known);
        if (iconButton("##star", Icon::Star, starred ? "Remove star (S)" : "Star: never deleted by the storage limit (S)", starred))
            later_ = [this] { toggleStar(selected_); };
        ImGui::EndDisabled();
        if (!room || !found) return;
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("%s", about.c_str());
        if (!player_) return;
        const SIZE s = player_->size();
        ImGui::SetItemTooltip("%ldx%ld  \xC2\xB7  %d fps  \xC2\xB7  %s", s.cx, s.cy, player_->frameRate(), codecName().c_str());
    }

    static std::string minutes(int seconds) {
        return seconds % 60 ? std::to_string(seconds) + " s" : std::to_string(seconds / 60) + " min";
    }

    std::string recorderStatus(bool brief = false) const {
        if (!recorder_) return brief ? "Recorder off" : "Recorder not running";
        switch (recorder_->phase) {
        case RecorderState::Starting: return "Starting";
        case RecorderState::Buffering: return brief || recorder_->bufferKeep <= 0 ? "Recording" : "Recording last " + minutes(recorder_->bufferKeep);
        case RecorderState::Stopping: return "Stopping";
        case RecorderState::Interrupted: return "Interrupted";
        case RecorderState::Paused: return brief ? "Paused" : "Paused, game minimized";
        default: return "Waiting for a game";
        }
    }

    // What the recorder is doing, up to `right`; a click shows more. Returns its left edge.
    float drawRecorder(float right, bool brief) {
        const std::string status = recorderStatus(brief);
        const float h = ImGui::GetFrameHeight(), pad = 10 * scale_, dot = 4.5f * scale_, gap = 8 * scale_;
        const ImVec2 size{pad * 2 + dot * 2 + gap + ImGui::CalcTextSize(status.c_str()).x, h}, at{right - size.x, ImGui::GetCursorScreenPos().y};
        ImGui::SetCursorScreenPos(at);
        if (ImGui::InvisibleButton("recorder", size)) ImGui::OpenPopup("recorder controls");
        const bool hover = ImGui::IsItemHovered();
        if (hover) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 end{at.x + size.x, at.y + h}, mid{at.x + pad + dot, at.y + h / 2};
        if (hover || ImGui::IsPopupOpen("recorder controls")) dl->AddRectFilled(at, end, kPanelHover, ImGui::GetStyle().FrameRounding);
        // Red only while there is something to save.
        const bool live = recorder_ && recorder_->phase == RecorderState::Buffering;
        if (live) dl->AddCircleFilled(mid, dot, kRecording);
        else dl->AddCircle(mid, dot, faded(kMauve, 150), 0, 1.5f * scale_);
        dl->AddText({mid.x + dot + gap, at.y + ImGui::GetStyle().FramePadding.y}, live ? kText : kMauve, status.c_str());

        ImGui::SetNextWindowPos({right, end.y + 6 * scale_}, ImGuiCond_Always, {1, 0});
        ImGui::SetNextWindowSize({320 * scale_, 0});
        if (ImGui::BeginPopup("recorder controls")) {
            if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) ImGui::CloseCurrentPopup();
            drawRecorderState();
            if (ImGui::Button("Recorder settings", {-FLT_MIN, 0})) {
                later_ = [this] { show(Tab::Settings); };
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }
        return at.x;
    }

    // The game, or why there is none, and how full the buffer is.
    void drawRecorderState() {
        const RecorderState now = recorder_.value_or(RecorderState());
        if (!now.path.empty()) {
            const float icon = float(int(40 * scale_));
            if (largeIcon_) {
                ImGui::Image(ImTextureRef(ImTextureID(largeIcon_.get())), {icon, icon});
                ImGui::SameLine();
            }
            ImGui::BeginGroup();
            ImGui::TextUnformatted(shortened(now.game, 40).c_str());
            ImGui::TextDisabled("%s", recorderStatus().c_str());
            ImGui::EndGroup();
            ImGui::SetItemTooltip("%s", utf8(now.path).c_str());
        } else {
            ImGui::TextUnformatted(recorderStatus().c_str());
            if (recorder_) {
                hint("A game is picked up a few seconds after it comes to the front.");
            } else {
                const bool starting = nowSec() < startingUntil_;
                const char* text = starting ? "Starting\xE2\x80\xA6###start" : "Start recorder###start";
                ImGui::BeginDisabled(starting);
                if (ImGui::Button(text, {-FLT_MIN, 0})) later_ = [this] { startRecorder(); };
                ImGui::EndDisabled();
                hint("It runs in the tray, also after this window is closed.");
            }
        }
        if (now.bufferSize) {
            const auto mb = [](int64_t bytes) { return (long long)(bytes >> 20); };
            thinBar(float(double(now.bufferUsed) / double(now.bufferSize)));
            ImGui::TextDisabled("%d of %d s  \xC2\xB7  %lld of %lld MB of RAM", now.bufferSeconds, now.bufferKeep, mb(now.bufferUsed), mb(now.bufferSize));
        }
        if (recorder_) hint("To stop it, right-click its dot in the tray and pick Exit.");
    }

    // As wide as there is room.
    void thinBar(float part) const {
        const ImVec2 a = ImGui::GetCursorScreenPos(), size{ImGui::GetContentRegionAvail().x, std::floor(6 * scale_)};
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(a, {a.x + size.x, a.y + size.y}, kPanelActive, size.y / 2);
        dl->AddRectFilled(a, {a.x + size.x * std::clamp(part, 0.f, 1.f), a.y + size.y}, kTaupe, size.y / 2);
        ImGui::Dummy(size);
    }

    // One line that ends in dots if it doesn't fit.
    static void textLine(float x, float y, float right, ImU32 colour, const std::string& s) {
        if (right <= x) return;
        ImGui::PushStyleColor(ImGuiCol_Text, colour);
        ImGui::RenderTextEllipsis(ImGui::GetWindowDrawList(), {x, y}, {right, y + ImGui::GetTextLineHeight()}, right, s.c_str(), s.c_str() + s.size(), nullptr);
        ImGui::PopStyleColor();
    }

    // Selected rows are brown, so their text is white.
    static bool listRow(const char* name, bool selected) {
        if (selected) ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32_WHITE);
        ImGui::PushID(name);
        const bool picked = ImGui::Selectable("##g", selected);
        ImGui::SameLine(0, 0);
        ImGui::TextUnformatted(name);
        ImGui::PopID();
        if (selected) ImGui::PopStyleColor();
        return picked;
    }

    static void star(ImDrawList* dl, ImVec2 c, float r, ImU32 color, bool filled) {
        ImVec2 p[10];
        for (int i = 0; i < 10; ++i) {
            const float a = -1.5708f + float(i) * 0.62832f, d = i % 2 ? r * 0.45f : r;
            p[i] = {c.x + d * std::cos(a), c.y + d * std::sin(a)};
        }
        if (filled) dl->AddConcavePolyFilled(p, 10, color);
        else dl->AddPolyline(p, 10, color, std::max(1.f, r * 0.15f), ImDrawFlags_Closed);
    }

    void gameCombo() {
        if (ImGui::BeginCombo("##game", group_.empty() ? "All games" : group_.c_str())) {
            if (listRow("All games", group_.empty())) group_.clear();
            ImGui::PushID("games");  // one could be called "All games"
            for (const auto& g : groups_)
                if (listRow(g.c_str(), g == group_)) group_ = g;
            ImGui::PopID();
            ImGui::EndCombo();
        }
    }

    bool listed(const Item& i) const { return (group_.empty() || i.group == group_) && (!starredOnly_ || i.starred); }

    enum Sort { Saved, Name, Game, Length, Size };

    void sortCombo() {
        struct Choice {
            const char* name;
            Sort by;
            bool rising;
        };
        static constexpr Choice kChoices[] = {{"By date", Saved, false}, {"Oldest first", Saved, true},  {"By name", Name, true},
                                              {"By game", Game, true},   {"Longest first", Length, false}, {"Largest first", Size, false}};
        const auto is = [&](const Choice& c) { return c.by == sort_ && c.rising == rising_; };
        auto now = std::find_if(std::begin(kChoices), std::end(kChoices), is);
        // A click on a column can also turn an order around.
        if (now == std::end(kChoices)) now = std::find_if(std::begin(kChoices), std::end(kChoices), [&](const Choice& c) { return c.by == sort_; });
        if (!ImGui::BeginCombo("##sort", now->name)) return;
        for (const auto& c : kChoices)
            if (listRow(c.name, is(c))) {
                sort_ = c.by;
                rising_ = c.rising;
            }
        ImGui::EndCombo();
    }

    using Want = std::vector<std::pair<std::wstring, fs::path>>;  // thumbnails to make

    // Seconds, 0 if the clip can't be read; nothing until its thumbnail has been made.
    std::optional<double> lengthOf(const Item& i) {
        if (const auto known = lengths_.find(i.key); known != lengths_.end()) return known->second;
        const Thumbnail* t = thumbs_->find(i.key);
        if (!t) return std::nullopt;
        return lengths_[i.key] = t->image ? t->seconds : 0;
    }

    void wantLength(const Item& i, Want& want) {
        if (!lengthOf(i) && std::none_of(want.begin(), want.end(), [&](const auto& w) { return w.first == i.key; }))
            want.emplace_back(i.key, library_.root() / i.file);
    }

    // What the search and the filters leave, in order. The library and the editor's rail both show this.
    std::vector<const Item*> view() {
        const std::wstring find = lower(wide(search_));
        std::vector<const Item*> list;
        for (const auto& i : items_)
            if (listed(i) && !(hideExports_ && i.exported) &&
                (find.empty() || lower(wide(i.name + "\n" + i.group)).find(find) != std::wstring::npos))
                list.push_back(&i);
        const auto sort = [&](auto&& value) {
            std::stable_sort(list.begin(), list.end(), [&](auto* a, auto* b) { return rising_ ? value(*a) < value(*b) : value(*b) < value(*a); });
        };
        switch (sort_) {
        case Saved:
            if (rising_) std::reverse(list.begin(), list.end());
            break;
        case Name: sort([](const Item& i) -> const std::string& { return i.name; }); break;
        case Game: sort([](const Item& i) -> const std::string& { return i.group; }); break;
        case Size: sort([](const Item& i) { return i.bytes; }); break;
        case Length: {
            std::map<const Item*, double> seconds;
            for (const Item* i : list) seconds[i] = lengthOf(*i).value_or(0);
            sort([&](const Item& i) { return seconds.at(&i); });
            break;
        }
        }
        return list;
    }

    // ---- marking several clips

    // Only clips that show in the list stay marked, so nothing out of sight is changed.
    void keepMarks(const std::vector<const Item*>& list) {
        if (marked_.empty()) return;
        std::set<std::wstring> kept;
        for (const Item* i : list)
            if (marked_.contains(i->file)) kept.insert(i->file);
        marked_ = std::move(kept);
    }

    void markAll(const std::vector<const Item*>& list) {
        for (const Item* i : list) marked_.insert(i->file);
    }

    void markKeys(const std::vector<const Item*>& list) {
        const auto& io = ImGui::GetIO();
        if (io.WantTextInput || io.KeyAlt || ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup)) return;
        if (io.KeyCtrl) {
            if (ImGui::IsKeyPressed(ImGuiKey_A, false)) markAll(list);
            return;
        }
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) marked_.clear();
        if (ImGui::IsKeyPressed(ImGuiKey_Delete, false)) askDiscardMarked();
    }

    // A click on a clip, or on its box. False if it is to open the clip.
    bool mark(const std::vector<const Item*>& list, const std::wstring& file, bool box) {
        const auto& io = ImGui::GetIO();
        const auto find = [&](const std::wstring& f) { return std::find_if(list.begin(), list.end(), [&](const Item* i) { return i->file == f; }); };
        const auto from = find(anchor_), to = find(file);
        if (io.KeyShift && from != list.end() && to != list.end()) {
            for (auto i = std::min(from, to); i <= std::max(from, to); ++i) marked_.insert((*i)->file);
            return true;
        }
        anchor_ = file;
        if (!box && !io.KeyCtrl && !io.KeyShift && marked_.empty()) return false;
        if (!marked_.erase(file)) marked_.insert(file);
        return true;
    }

    // Shows on the clip under the mouse, and on all of them once one is marked.
    bool markBox(ImVec2 at, float size, bool on, bool hover) const {
        ImGui::SetCursorScreenPos(at);
        const bool pressed = ImGui::InvisibleButton("mark", {size, size});
        ImGui::SetItemTooltip("%s", on ? "Deselect" : "Select (Ctrl+click; Shift+click for a range)");
        const bool over = ImGui::IsItemHovered();
        if (!on && !hover && !over && marked_.empty()) return pressed;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const float side = std::floor(16 * scale_), inset = std::floor((size - side) / 2), round = 3 * scale_;
        const ImVec2 a{at.x + inset, at.y + inset}, b{a.x + side, a.y + side};
        dl->AddRectFilled(a, b, on ? kBrown : IM_COL32(0, 0, 0, 160), round);
        dl->AddRect(a, b, on || over ? IM_COL32_WHITE : IM_COL32(255, 255, 255, 180), round, std::max(1.f, 1.5f * scale_));
        if (on) ImGui::RenderCheckMark(dl, {a.x + side * 0.2f, a.y + side * 0.2f}, IM_COL32_WHITE, side * 0.6f);
        return pressed;
    }

    struct Marks {
        size_t indexed = 0, starred = 0;
        int64_t bytes = 0;
        bool unstar() const { return indexed && starred == indexed; }
    };
    Marks marks() const {
        Marks m;
        for (const auto& i : items_)
            if (marked_.contains(i.file)) {
                m.indexed += i.indexed;
                m.starred += i.starred;
                m.bytes += i.bytes;
            }
        return m;
    }

    struct Clicks {
        std::wstring opened, starred, boxed;
    };

    void drawLibrary() {
        drawFilters();
        const auto list = view();
        keepMarks(list);
        markKeys(list);
        orderMarks();
        // The open clip's export can fail while the library shows.
        if (const std::string& problem = problem_.empty() ? exportFailed_ : problem_; !problem.empty()) {
            ImGui::TextColored(ImColor(kProblem), "%s", problem.c_str());
            ImGui::SetItemTooltip("%s", problem.c_str());
        }

        const bool merging = marked_.size() > 1;
        if (asList_ && !list.empty()) drawListHeader();
        const float space = ImGui::GetStyle().ItemSpacing.y, status = std::floor(ImGui::GetTextLineHeight() + 8 * scale_);
        const float below = status + space + (merging ? mergeHeight() + space : 0);
        Clicks clicks;
        Want want;
        ImGui::BeginChild(asList_ ? "rows" : "grid", {0, std::max(60 * scale_, ImGui::GetContentRegionAvail().y - below)});
        if (list.empty()) ImGui::TextDisabled(items_.empty() ? "No clips yet." : "No clips match.");
        else if (asList_) drawList(list, clicks, want);
        else drawGrid(list, clicks, want);
        ImGui::EndChild();
        // After those on screen: what the order or the panel below needs.
        for (const Item* i : list)
            if (sort_ == Length || (merging && marked_.contains(i->file))) wantLength(*i, want);
        if (merging) drawMergePanel();
        drawStatusBar(status);
        thumbs_->want(std::move(want));

        if (!clicks.starred.empty()) toggleStar(clicks.starred);
        else if (!clicks.boxed.empty()) mark(list, clicks.boxed, true);
        else if (clicks.opened.empty() || mark(list, clicks.opened, false)) return;
        else if (clicks.opened == selected_) show(Tab::Editor);
        else open(clicks.opened);
    }

    void drawFilters() {
        const float all = ImGui::GetContentRegionAvail().x, gap = ImGui::GetStyle().ItemSpacing.x, right = ImGui::GetCursorPosX() + all;
        ImGui::SetNextItemWidth(std::clamp(all * 0.2f, 150 * scale_, 280 * scale_));
        ImGui::InputTextWithHint("##search", "Search clips", search_, sizeof search_);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(std::clamp(all * 0.16f, 130 * scale_, 220 * scale_));
        gameCombo();
        ImGui::SameLine();
        if (starredOnly_ ? activeButton("Starred") : ImGui::Button("Starred")) starredOnly_ = !starredOnly_;
        ImGui::SetItemTooltip("%s", starredOnly_ ? "Show all clips" : "Show only starred clips");
        ImGui::SameLine();
        const auto exports = std::count_if(items_.begin(), items_.end(), [](const Item& i) { return i.exported; });
        if (checkbox(("Hide exports (" + std::to_string(exports) + ")###exports").c_str(), &hideExports_) && hideExports_ && group_ == "Exports")
            group_.clear();

        const float order = std::floor(130 * scale_), half = std::floor(52 * scale_), joint = std::floor(2 * scale_);
        ImGui::SameLine(right - order - gap - half * 2 - joint);
        const auto toggle = [&](const char* name, bool list) {
            if (asList_ == list) activeButton(name, {half, 0});
            else if (ImGui::Button(name, {half, 0})) asList_ = list;
        };
        toggle("Grid", false);
        ImGui::SameLine(0, joint);
        toggle("List", true);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(order);
        sortCombo();
    }

    void drawStatusBar(float height) {
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const float all = ImGui::GetContentRegionAvail().x, y = at.y + height - ImGui::GetTextLineHeight();
        ImGui::GetWindowDrawList()->AddLine(at, {at.x + all, at.y}, kHairline);
        // Apart, as only the recorder's own clips count towards the storage limit in Settings.
        size_t clips = 0;
        int64_t bytes = 0, others = 0;
        for (const auto& i : items_) {
            clips += i.indexed;
            (i.indexed ? bytes : others) += i.bytes;
        }
        std::string right = marked_.empty() ? "" : std::to_string(marked_.size()) + " selected  \xC2\xB7  ";
        right += std::to_string(clips) + " clips, " + gigabytes(bytes);
        if (clips < items_.size()) right += "  \xC2\xB7  " + std::to_string(items_.size() - clips) + " exports and other files, " + gigabytes(others);
        const float x = at.x + all - ImGui::CalcTextSize(right.c_str()).x;
        std::string keys;
        for (const char c : utf8(cfg_.hotkey)) keys += c == '+' ? " + " : std::string(1, c);
        textLine(at.x, y, x - 20 * scale_, kMauve, keys + " saves" + (note_.empty() ? "" : "  \xC2\xB7  " + note_));
        ImGui::GetWindowDrawList()->AddText({x, y}, kMauve, right.c_str());
        ImGui::Dummy({all, height});
    }

    // Whether a clip shows under the date it was saved on. In any other order nearly every clip would get one of its own.
    bool dated() const { return sort_ == Saved; }
    std::string savedAt(const Item& i) const { return localTime(i.time).substr(dated() ? 11 : 0); }

    void drawGrid(const std::vector<const Item*>& list, Clicks& clicks, Want& want) {
        const float gap = std::floor(18 * scale_), all = ImGui::GetContentRegionAvail().x;
        const int columns = std::clamp(int((all + gap) / (230 * scale_ + gap)), 1, 5);
        const float w = std::floor((all - gap * float(columns - 1)) / float(columns)), h = std::floor(w * 9 / 16);
        const float line = ImGui::GetTextLineHeight();
        const ImVec2 cell{w, h + line * 2 + 8 * scale_};
        const float below = cell.y + gap;

        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        std::string day;
        float y = origin.y;
        int col = 0;
        for (const Item* item : list) {
            const Item& i = *item;
            if (dated() && i.day != day) {
                if (!day.empty()) y += below + 4 * scale_;
                day = i.day;
                col = 0;
                if (ImGui::IsRectVisible({origin.x, y}, {origin.x + all, y + line})) dl->AddText({origin.x + 2 * scale_, y}, kMauve, dayName(day).c_str());
                y += line + 6 * scale_;
            } else if (col == columns) {
                col = 0;
                y += below;
            }
            const ImVec2 at{origin.x + float(col++) * (w + gap), y};
            if (!ImGui::IsRectVisible(at, {at.x + cell.x, at.y + cell.y})) continue;
            ImGui::PushID(utf8(i.file).c_str());
            const bool hover = clipButton(i, at, cell, clicks);
            ImGui::SetItemTooltip("%s", utf8(fs::path(i.file).filename()).c_str());
            drawCell(i, at, w, h, line, hover || ImGui::IsPopupOpen("menu"), want);
            const float s = 30 * scale_;
            if (markBox(at, s, marked_.contains(i.file), hover)) clicks.boxed = i.file;
            if (hover)  // or they are lost on a bright picture
                for (const int n : {1, 2})
                    if (n == 1 || i.indexed) dl->AddCircleFilled({at.x + w - s * (float(n) - 0.5f), at.y + s / 2}, 13 * scale_, IM_COL32(0, 0, 0, 110));
            drawClipIcons(i, {at.x + w - s, at.y}, {at.x + w - s * (i.indexed ? 2 : 1), at.y}, s, hover, IM_COL32(255, 255, 255, 220), clicks);
            drawCardMenu(i);
            ImGui::PopID();
        }
        ImGui::SetCursorScreenPos({origin.x, y});
        ImGui::Dummy(cell);  // all of it can be scrolled to, also what wasn't drawn
    }

    // The whole card or row; its icons go over it. True if the mouse is on it, also on one of its icons.
    bool clipButton(const Item& i, ImVec2 at, ImVec2 size, Clicks& clicks) {
        ImGui::SetCursorScreenPos(at);
        ImGui::SetNextItemAllowOverlap();
        if (ImGui::InvisibleButton("open", size)) clicks.opened = i.file;
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        // Also while an icon is held down, or it would go before it is let go.
        const bool hover = ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) &&
                           ImGui::IsMouseHoveringRect(at, {at.x + size.x, at.y + size.y});
        if (hover && ImGui::IsMouseReleased(ImGuiMouseButton_Right)) ImGui::OpenPopup("menu");
        return hover;
    }

    // The star shows on a clip that has one, the rest only under the mouse.
    void drawClipIcons(const Item& i, ImVec2 starAt, ImVec2 binAt, float s, bool hover, ImU32 colour, Clicks& clicks) {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const auto icon = [&](const char* id, ImVec2 at, const char* tip, auto&& paint) {
            ImGui::SetCursorScreenPos(at);
            const bool pressed = ImGui::InvisibleButton(id, {s, s});
            ImGui::SetItemTooltip("%s", tip);
            paint(ImVec2{at.x + s / 2, at.y + s / 2}, ImGui::IsItemHovered());
            return pressed;
        };
        if (i.indexed && icon("star", starAt, i.starred ? "Remove star" : "Star: never deleted by the storage limit", [&](ImVec2 c, bool on) {
                if (i.starred || hover) star(dl, c, s * 0.3f, i.starred || on ? kStar : colour, i.starred);
            }))
            clicks.starred = i.file;
        const bool held = beingExported(i.file);
        if (icon("delete", binAt, held ? kHeld : "Move to the Recycle Bin", [&](ImVec2 c, bool on) {
                if (hover) drawIcon(dl, Icon::Bin, c, s * 0.22f, held ? faded(colour, 90) : on ? kProblem : colour);
            }) && !held)
            discard_ = {.clips = {i}, .open = true};
    }

    // The right-click menu of a clip. On a selected one, it is about all that are selected.
    void drawCardMenu(const Item& i) {
        if (!ImGui::BeginPopup("menu")) return;
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) ImGui::CloseCurrentPopup();
        const bool marked = marked_.contains(i.file);
        std::vector<std::wstring> files;
        for (const auto& x : items_)
            if (x.indexed && (marked ? marked_.contains(x.file) : x.file == i.file)) files.push_back(x.file);
        const std::wstring game = wide(i.group);
        if (ImGui::MenuItem(marked ? "Star, or remove the stars" : i.starred ? "Remove star" : "Star", nullptr, false, !files.empty()))
            later_ = [this, marked, file = i.file] { marked ? starMarked() : toggleStar(file); };
        if (ImGui::MenuItem("Rename clip\xE2\x80\xA6"))
            later_ = [this, file = i.file] { askRename(Naming::Clip, {file}, fs::path(file).stem()); };
        // Other files, like exports, aren't filed under a game.
        const std::string which = files.size() > 1 ? "Reassign " + std::to_string(files.size()) + " clips" : "Reassign to another game";
        if (ImGui::MenuItem((which + "\xE2\x80\xA6###reassign").c_str(), nullptr, false, !files.empty()))
            later_ = [this, files, game] { askRename(Naming::Clips, files, game); };
        if (ImGui::MenuItem(("Rename or merge " + shortened(game, 40) + "\xE2\x80\xA6###game").c_str(), nullptr, false, i.indexed))
            later_ = [this, game] { askRename(Naming::Game, {}, game); };
        ImGui::Separator();
        const bool held = !marked && beingExported(i.file);
        const std::string discard = marked && marked_.size() > 1 ? "Delete " + std::to_string(marked_.size()) + " clips" : "Delete";
        if (ImGui::MenuItem((discard + "\xE2\x80\xA6###delete").c_str(), nullptr, false, !held))
            later_ = [this, marked, item = i] {
                if (marked) askDiscardMarked();
                else discard_ = {.clips = {item}, .open = true};
            };
        if (held) ImGui::SetItemTooltip("%s", kHeld);
        ImGui::EndPopup();
    }

    // The picture, or what is known instead. Asks for it if it isn't there yet.
    const Thumbnail* drawThumbnail(const Item& i, ImVec2 at, ImVec2 end, float round, Want& want) {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const Thumbnail* t = thumbs_->find(i.key);
        dl->AddRectFilled(at, end, kPanel, round);
        if (t && t->image) dl->AddImageRounded(ImTextureRef(ImTextureID(t->image.get())), at, end, {0, 0}, {1, 1}, IM_COL32_WHITE, round);
        else if (!t) want.emplace_back(i.key, library_.root() / i.file);
        return t;
    }

    // White on black in a corner of a picture, with its bottom at `low`.
    void drawBadge(const std::string& text, float x, float low, bool right) const {
        const ImVec2 s = ImGui::CalcTextSize(text.c_str()), pad{5 * scale_, 1 * scale_};
        const ImVec2 a{right ? x - s.x - pad.x * 2 : x, low - s.y - pad.y * 2};
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(a, {a.x + s.x + pad.x * 2, low}, IM_COL32(0, 0, 0, 180), 3 * scale_);
        dl->AddText({a.x + pad.x, a.y + pad.y}, IM_COL32_WHITE, text.c_str());
    }

    // How far the export of the clip in this picture is, if one runs.
    void drawExporting(const Item& i, ImVec2 at, ImVec2 end, bool brief) const {
        if (!beingExported(i.file)) return;
        const float part = std::clamp(progress_.load(), 0.f, 1.f), bar = std::floor(3 * scale_);
        const std::string percent = std::to_string(int(part * 100)) + "%";
        if (brief) drawBadge(percent, at.x, end.y - bar, false);
        else drawBadge("Exporting " + percent, at.x + 4 * scale_, end.y - bar - 3 * scale_, false);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled({at.x, end.y - bar}, end, IM_COL32(0, 0, 0, 180));
        dl->AddRectFilled({at.x, end.y - bar}, {at.x + (end.x - at.x) * part, end.y}, kText);
    }

    void drawCell(const Item& i, ImVec2 at, float w, float h, float line, bool hover, Want& want) {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const float round = 5 * scale_;
        const ImVec2 end{at.x + w, at.y + h};
        const Thumbnail* t = drawThumbnail(i, at, end, round, want);
        const bool on = marked_.contains(i.file);
        if (on) dl->AddRectFilled(at, end, faded(kBrown, 90), round);
        if (t && t->image) drawBadge(clock(t->seconds, false), end.x - 4 * scale_, end.y - 6 * scale_, true);
        else if (t) dl->AddText({at.x + 10 * scale_, at.y + 32 * scale_}, kMauve, "Can't be read");  // below the box
        drawExporting(i, at, end, false);
        if (on || i.file == selected_ || hover)
            dl->AddRect(at, end, i.file == selected_ ? kText : on ? kBrown : faded(kMauve, 150), round, 2 * scale_);
        const float x = at.x + 2 * scale_, y = end.y + 4 * scale_;
        textLine(x, y, end.x, kText, i.title);
        textLine(x, y + line, end.x, kMauve, (i.title == i.group ? "" : i.group + ", ") + savedAt(i) + "  \xC2\xB7  " + i.info);
    }

    // ---- the library as a list

    // Where the columns of the list start, from its left edge.
    struct Columns {
        float picture, name, game, saved, length, size, star, bin, end;
    };
    Columns columns(float all) const {
        all = std::floor(all);
        const float s = std::floor(28 * scale_);
        Columns c{};
        c.end = all;
        c.bin = c.end - s;
        c.star = c.bin - s;
        c.size = c.star - std::floor(84 * scale_);
        c.length = c.size - std::floor(76 * scale_);
        c.saved = c.length - std::floor(150 * scale_);
        c.game = c.saved - std::floor(std::clamp(all * 0.2f, 130 * scale_, 260 * scale_));
        c.picture = s;
        c.name = c.picture + std::floor(80 * scale_);
        return c;
    }

    void drawListHeader() {
        // The rows leave room for a scrollbar, whether it shows or not.
        const Columns c = columns(ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ScrollbarSize);
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const float height = std::floor(ImGui::GetTextLineHeight() + 8 * scale_);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const auto column = [&](const char* name, Sort by, float from, float to) {
            ImGui::SetCursorScreenPos({at.x + from, at.y});
            if (ImGui::InvisibleButton(name, {std::max(1.f, to - from), height})) {
                rising_ = sort_ == by ? !rising_ : by == Name || by == Game;
                sort_ = by;
            }
            const bool on = sort_ == by, hover = ImGui::IsItemHovered();
            if (hover) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            const float y = at.y + 3 * scale_;
            dl->AddText({at.x + from, y}, on || hover ? kText : kMauve, name);
            if (on)
                ImGui::RenderArrow(dl, {at.x + from + ImGui::CalcTextSize(name).x + 4 * scale_, y + 2 * scale_}, kTaupe,
                                   rising_ ? ImGuiDir_Up : ImGuiDir_Down, 0.75f);
        };
        column("Name", Name, c.name, c.game);
        column("Game", Game, c.game, c.saved);
        column("Saved", Saved, c.saved, c.length);
        column("Length", Length, c.length, c.size);
        column("Size", Size, c.size, c.star);
        dl->AddLine({at.x, at.y + height}, {at.x + ImGui::GetContentRegionAvail().x, at.y + height}, kHairline);
        ImGui::SetCursorScreenPos(at);
        ImGui::Dummy({1, height});
    }

    void drawList(const std::vector<const Item*>& list, Clicks& clicks, Want& want) {
        const Columns c = columns(ImGui::GetContentRegionAvail().x - (ImGui::GetCurrentWindow()->ScrollbarY ? 0 : ImGui::GetStyle().ScrollbarSize));
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const float line = ImGui::GetTextLineHeight(), high = std::floor(44 * scale_), gap = 10 * scale_, pad = 4 * scale_, s = std::floor(28 * scale_);
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        std::string day;
        float y = origin.y;
        for (const Item* item : list) {
            const Item& i = *item;
            if (dated() && i.day != day) {
                if (!day.empty()) y += 6 * scale_;
                day = i.day;
                if (ImGui::IsRectVisible({origin.x, y}, {origin.x + c.end, y + line})) dl->AddText({origin.x + 2 * scale_, y}, kMauve, dayName(day).c_str());
                y += line + 4 * scale_;
            }
            const ImVec2 at{origin.x, y}, end{origin.x + c.end, y + high};
            y += high;
            if (!ImGui::IsRectVisible(at, end)) continue;
            ImGui::PushID(utf8(i.file).c_str());
            const bool hover = clipButton(i, at, {c.end, high}, clicks), on = marked_.contains(i.file);
            const bool lit = hover || ImGui::IsPopupOpen("menu");
            if (on || lit) dl->AddRectFilled(at, end, on ? kBrown : kPanelHover, 4 * scale_);
            else dl->AddLine({at.x, end.y}, end, faded(kMauve, 24));
            if (markBox({at.x, at.y + (high - s) / 2}, s, on, hover)) clicks.boxed = i.file;
            const ImVec2 p{at.x + c.picture, at.y + pad}, q{p.x + std::floor((high - pad * 2) * 16 / 9), end.y - pad};
            const Thumbnail* t = drawThumbnail(i, p, q, 2 * scale_, want);
            drawExporting(i, p, q, true);
            const float text = at.y + std::floor((high - line) / 2);
            const ImU32 minor = on ? IM_COL32_WHITE : kMauve;
            const auto cell = [&](float from, float to, ImU32 colour, const std::string& value) { textLine(at.x + from, text, at.x + to - gap, colour, value); };
            cell(c.name, c.game, on ? IM_COL32_WHITE : kText, i.name);
            cell(c.game, c.saved, minor, i.group);
            cell(c.saved, c.length, minor, savedAt(i));
            const auto length = lengthOf(i);
            cell(c.length, c.size, minor, t && !t->image ? "Unreadable" : length ? clock(*length, false) : "");
            cell(c.size, c.star, minor, i.info);
            const float top = at.y + (high - s) / 2;
            drawClipIcons(i, {at.x + c.star, top}, {at.x + c.bin, top}, s, hover, minor, clicks);
            drawCardMenu(i);
            ImGui::PopID();
        }
        ImGui::SetCursorScreenPos(origin);
        ImGui::Dummy({1, y - origin.y});
    }

    // ---- several clips at once

    // Clips keep their place in the panel; new ones go last, the oldest of them first.
    void orderMarks() {
        std::erase_if(order_, [&](const auto& f) { return !marked_.contains(f); });
        if (order_.size() == marked_.size()) return;
        const std::set<std::wstring> known(order_.begin(), order_.end());
        for (auto i = items_.rbegin(); i != items_.rend(); ++i)
            if (marked_.contains(i->file) && !known.contains(i->file)) order_.push_back(i->file);
    }

    float mergeRow() const { return std::floor(ImGui::GetTextLineHeight() + 8 * scale_); }
    float mergeHeight() const {
        const float rows = float(std::clamp<size_t>(marked_.size(), 3, 5)) * mergeRow();
        const ImGuiStyle& style = ImGui::GetStyle();
        const float actions = ImGui::GetTextLineHeight() * 2 + ImGui::GetFrameHeight() + style.ItemSpacing.y * 2 + 6 * scale_;
        return std::ceil(std::max(rows, actions)) + style.WindowPadding.y * 2;
    }

    void drawMergePanel() {
        std::map<std::wstring, const Item*> items;
        for (const auto& i : items_)
            if (marked_.contains(i.file)) items[i.file] = &i;
        double seconds = 0;
        bool timed = true;
        for (const auto& [file, i] : items) {
            const auto length = lengthOf(*i);
            timed = timed && length;
            seconds += length.value_or(0);
        }
        const Marks m = marks();

        ImGui::PushStyleColor(ImGuiCol_ChildBg, kPanel);
        ImGui::BeginChild("merge", {0, mergeHeight()}, ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        ImGui::PopStyleColor();
        const float actions = std::floor(330 * scale_), gap = std::floor(20 * scale_);
        ImGui::BeginChild("order", {ImGui::GetContentRegionAvail().x - actions - gap, 0});
        drawOrder(items);
        ImGui::EndChild();

        ImGui::SameLine(0, gap);
        ImGui::BeginGroup();
        ImGui::Text("%d clips  \xC2\xB7  %s  \xC2\xB7  %s", int(marked_.size()), timed ? clock(seconds, false).c_str() : "\xE2\x80\xA6", megabytes(m.bytes).c_str());
        // Nothing in the app can join clips yet, so this only shows where that goes.
        ImGui::BeginDisabled();
        primaryButton("Merge into one clip", {actions, 0});
        ImGui::EndDisabled();
        ImGui::SetItemTooltip("Not available yet: joining clips still has to be built.");
        ImGui::PushStyleVarY(ImGuiStyleVar_FramePadding, std::floor(3 * scale_));
        ImGui::BeginDisabled(!m.indexed);
        if (ImGui::Button(m.unstar() ? "Remove stars###star" : "Star###star")) starMarked();
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button("Delete")) askDiscardMarked();
        ImGui::SetItemTooltip("Move to the Recycle Bin (Delete)");
        ImGui::SameLine();
        if (ImGui::Button("Clear")) marked_.clear();
        ImGui::SetItemTooltip("Clear the selection (Esc)");
        ImGui::PopStyleVar();
        ImGui::EndGroup();
        ImGui::EndChild();
    }

    // The clips in the order they are to be joined in. Drag one to move it.
    void drawOrder(const std::map<std::wstring, const Item*>& items) {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        const float high = mergeRow(), all = ImGui::GetContentRegionAvail().x, line = ImGui::GetTextLineHeight();
        size_t from = 0, to = 0;
        for (size_t n = 0; n < order_.size(); ++n) {
            const auto found = items.find(order_[n]);
            if (found == items.end()) continue;
            const Item& i = *found->second;
            const ImVec2 at{origin.x, origin.y + float(n) * high};
            ImGui::PushID(utf8(i.file).c_str());  // follows the clip, so a drag goes on after it moved
            ImGui::SetCursorScreenPos(at);
            ImGui::InvisibleButton("row", {all, high});
            const bool held = ImGui::IsItemActive(), hover = ImGui::IsItemHovered();
            if (held || hover) {
                ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNS);
                dl->AddRectFilled(at, {at.x + all, at.y + high}, held ? kPanelActive : kPanelHover, 4 * scale_);
            }
            if (held) {
                from = n;
                to = size_t(std::clamp((ImGui::GetIO().MousePos.y - origin.y) / high, 0.f, float(order_.size() - 1)));
            }
            const float y = at.y + std::floor((high - line) / 2), mid = at.y + high / 2;
            for (const float d : {-4.f, 0.f, 4.f})
                dl->AddLine({at.x + 6 * scale_, mid + d * scale_}, {at.x + 16 * scale_, mid + d * scale_}, faded(kMauve, 150), std::max(1.f, scale_));
            dl->AddText({at.x + 26 * scale_, y}, kTaupe, std::to_string(n + 1).c_str());
            const auto length = lengthOf(i);
            const float right = at.x + all - 60 * scale_;
            textLine(at.x + 54 * scale_, y, right - 10 * scale_, kText, i.name);
            if (length) dl->AddText({right, y}, kMauve, clock(*length, false).c_str());
            ImGui::PopID();
        }
        if (from != to) {
            const std::wstring file = order_[from];
            order_.erase(order_.begin() + ptrdiff_t(from));
            order_.insert(order_.begin() + ptrdiff_t(to), file);
        }
    }

    // ---- drawing the editor

    enum class Icon { Play, Pause, Back, Forward, Star, Bin, Sidebar };

    static void drawIcon(ImDrawList* dl, Icon icon, ImVec2 c, float r, ImU32 colour) {
        const auto at = [&](float x, float y) { return ImVec2{c.x + x * r, c.y + y * r}; };
        const auto bar = [&](float from, float to) { dl->AddRectFilled(at(from, -1), at(to, 1), colour); };
        const auto left = [&](float tip, float back) { dl->AddTriangleFilled(at(back, -1), at(back, 1), at(tip, 0), colour); };
        const auto right = [&](float tip, float back) { dl->AddTriangleFilled(at(back, -1), at(tip, 0), at(back, 1), colour); };
        const float thin = std::max(1.f, r * 0.2f);
        switch (icon) {
        case Icon::Play: right(1, -0.7f); break;
        case Icon::Pause: bar(-0.8f, -0.25f); bar(0.25f, 0.8f); break;
        case Icon::Back: left(-1, 0.4f); bar(0.6f, 0.9f); break;
        case Icon::Forward: bar(-0.9f, -0.6f); right(1, -0.4f); break;
        case Icon::Star: star(dl, c, r * 1.15f, colour, true); break;
        case Icon::Bin:
            dl->AddLine(at(-1, -0.65f), at(1, -0.65f), colour, thin);
            dl->AddLine(at(-0.35f, -1), at(0.35f, -1), colour, thin);
            dl->AddRect(at(-0.7f, -0.65f), at(0.7f, 1.05f), colour, 0, thin);
            dl->AddLine(at(-0.22f, -0.25f), at(-0.22f, 0.65f), colour, thin);
            dl->AddLine(at(0.22f, -0.25f), at(0.22f, 0.65f), colour, thin);
            break;
        case Icon::Sidebar:
            dl->AddRect(at(-1.2f, -1), at(1.2f, 1), colour, 0, thin);
            dl->AddRectFilled(at(-1.2f, -1), at(-0.4f, 1), colour);
            break;
        }
    }

    // on: brown, like other selected buttons.
    bool iconButton(const char* id, Icon icon, const char* tip, bool on = false) const {
        const float h = ImGui::GetFrameHeight();
        const ImVec2 size{std::floor(h * 1.3f), h};
        const bool pressed = on ? activeButton(id, size) : ImGui::Button(id, size);
        ImGui::SetItemTooltip("%s", tip);
        const ImVec2 a = ImGui::GetItemRectMin();
        drawIcon(ImGui::GetWindowDrawList(), icon, {a.x + size.x / 2, a.y + size.y / 2}, h * 0.22f,
                 on ? IM_COL32_WHITE : ImGui::GetColorU32(ImGuiCol_Text));
        return pressed;
    }

    // On the window's own background; hairlines tell panels apart. Ends with ImGui::EndChild().
    static void panel(const char* id, ImVec2 size, ImGuiWindowFlags flags = 0) {
        ImGui::BeginChild(id, size, ImGuiChildFlags_AlwaysUseWindowPadding, flags);
    }

    // A faint line between two parts of a panel, with room around it.
    void divider(float room) const {
        room = std::floor(room * scale_);
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const float width = ImGui::GetContentRegionAvail().x, y = at.y + room;
        ImGui::GetWindowDrawList()->AddLine({at.x, y}, {at.x + width, y}, kHairline);
        ImGui::Dummy({width, room * 2});
    }

    void heading(const char* text) const {
        ImGui::PushFont(titleFont_, ImGui::GetStyle().FontSizeBase * 1.06f);
        ImGui::TextUnformatted(text);
        ImGui::PopFont();
    }

    void drawEditor() {
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {std::floor(8 * scale_), std::floor(6 * scale_)});
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {std::floor(8 * scale_), std::floor(6 * scale_)});
        ImGui::PushStyleVarY(ImGuiStyleVar_FramePadding, std::floor(4 * scale_));
        const ImVec2 all = ImGui::GetContentRegionAvail(), gap = ImGui::GetStyle().ItemSpacing;
        const float top = std::floor(std::max(200 * scale_, all.y - timelineHeight() - gap.y));
        const float rail = railOpen_ ? std::floor(std::clamp(all.x * 0.18f, 210 * scale_, 280 * scale_)) : 0;
        const float side = std::floor(std::clamp(all.x * 0.19f, 270 * scale_, 290 * scale_));
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 at = ImGui::GetCursorScreenPos();
        if (railOpen_) {
            panel("rail", {rail, top});
            drawRail();
            ImGui::EndChild();
            ImGui::SameLine();
            dl->AddLine({at.x + rail + gap.x / 2, at.y}, {at.x + rail + gap.x / 2, at.y + top}, kHairline);
        }
        const ImGuiWindowFlags still = ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;
        panel("preview", {all.x - side - gap.x - (railOpen_ ? rail + gap.x : 0), top}, still);
        drawPreview();
        ImGui::EndChild();
        ImGui::SameLine();
        dl->AddLine({at.x + all.x - side - gap.x / 2, at.y}, {at.x + all.x - side - gap.x / 2, at.y + top}, kHairline);
        panel("export", {side, top});
        drawExport();
        ImGui::EndChild();
        const float under = ImGui::GetCursorScreenPos().y - gap.y / 2;
        dl->AddLine({at.x, under}, {at.x + all.x, under}, kHairline);
        panel("timeline", {0, timelineHeight()}, still);
        if (player_) drawTimeline();
        ImGui::EndChild();
        ImGui::PopStyleVar(3);
    }

    // ---- the clip rail

    // The clips the library shows, in its order, to switch between.
    void drawRail() {
        const auto list = view();
        ImGui::TextDisabled("%d clips%s", int(list.size()), list.size() < items_.size() ? ", filtered" : "");
        if (list.empty()) return;
        ImGui::BeginChild("list");
        const float line = ImGui::GetTextLineHeight(), pad = 6 * scale_, s = 26 * scale_;
        const ImVec2 row{ImGui::GetContentRegionAvail().x, std::floor(std::max(line * 2 + pad * 2, s * 2 + 4 * scale_))};
        Clicks clicks;
        Want want;
        ImGuiListClipper clip;
        clip.Begin(int(list.size()), row.y + ImGui::GetStyle().ItemSpacing.y);
        while (clip.Step())
            for (int n = clip.DisplayStart; n < clip.DisplayEnd; ++n) {
                const Item& i = *list[size_t(n)];
                ImGui::PushID(utf8(i.file).c_str());
                const ImVec2 at = ImGui::GetCursorScreenPos();
                const bool hover = clipButton(i, at, row, clicks);
                if (ImGui::IsItemHovered()) ImGui::SetItemTooltip("%s\n%s%s", i.name.c_str(), i.info.c_str(), i.starred ? "  \xC2\xB7  Starred" : "");
                drawRailRow(i, at, row, line, pad, hover ? s : 0, hover || ImGui::IsPopupOpen("menu"), want);
                if (hover) {
                    const float x = at.x + row.x - s - 2 * scale_;
                    drawClipIcons(i, {x, at.y + 2 * scale_}, {x, at.y + row.y - s - 2 * scale_}, s, true, i.file == selected_ ? IM_COL32_WHITE : kMauve, clicks);
                }
                drawCardMenu(i);
                // Leave the cursor where the row alone would have.
                ImGui::SetCursorScreenPos(at);
                ImGui::Dummy(row);
                ImGui::PopID();
            }
        ImGui::EndChild();
        if (sort_ == Length)
            for (const Item* i : list) wantLength(*i, want);
        thumbs_->want(std::move(want));
        if (!clicks.starred.empty()) toggleStar(clicks.starred);
        else if (!clicks.opened.empty() && clicks.opened != selected_) later_ = [this, file = clicks.opened] { open(file); };
    }

    void drawRailRow(const Item& i, ImVec2 at, ImVec2 row, float line, float pad, float icons, bool hover, Want& want) {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const float h = row.y - pad * 2, w = std::floor(std::min(h * 16 / 9, row.x * 0.36f));
        const ImVec2 end{at.x + row.x, at.y + row.y};
        const bool editing = i.file == selected_;
        if (editing || hover) dl->AddRectFilled(at, end, editing ? kBrown : kPanelHover, 4 * scale_);

        const float ph = std::floor(w * 9 / 16);
        const ImVec2 p{at.x + pad, std::floor(at.y + (row.y - ph) / 2)}, q{p.x + w, p.y + ph};
        const Thumbnail* t = drawThumbnail(i, p, q, 2 * scale_, want);
        drawExporting(i, p, q, true);

        // Clips are named after their game, which the second line has; the rest is what tells them apart.
        // A file name can't have all that a game's name can, so "Hades: II" starts one as "Hades - II".
        std::string title = i.name;
        for (const std::string& game : {i.group, utf8(ClipLibrary::folderName(wide(i.group)))})
            if (title.size() > game.size() + 1 && title.starts_with(game + " ")) {
                title.erase(0, game.size() + 1);
                break;
            }
        const float x = q.x + 8 * scale_, y = std::floor(at.y + (row.y - line * 2) / 2), right = end.x - icons - 4 * scale_;
        textLine(x, y, right, editing ? IM_COL32_WHITE : kText, title);
        const std::string length = !t ? "" : t->image ? clock(t->seconds, false) + "  \xC2\xB7  " : "Can't be read  \xC2\xB7  ";
        textLine(x, y + line, right, editing ? IM_COL32_WHITE : kMauve, length + i.group);

        if (i.starred) {
            // On the picture's corner, where it takes no room from the title.
            const ImVec2 c{p.x + 8 * scale_, p.y + 8 * scale_};
            dl->AddCircleFilled(c, 7.5f * scale_, faded(kWindow, 200));
            star(dl, c, 5.5f * scale_, kStarBadge, true);
        }
    }

    void drawDiscard() {
        if (std::exchange(discard_.open, false)) ImGui::OpenPopup("discard");
        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos({vp->Pos.x + vp->Size.x / 2, vp->Pos.y + vp->Size.y / 2}, ImGuiCond_Always, {0.5f, 0.5f});
        ImGui::SetNextWindowSize({440 * scale_, 0});
        const float pad = std::floor(20 * scale_);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {pad, pad});
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, ImGui::GetStyle().PopupRounding);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1);
        ImGui::PushStyleColor(ImGuiCol_Border, faded(kMauve, 70));
        const bool shows = ImGui::BeginPopupModal("discard", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove);
        ImGui::PopStyleColor();
        ImGui::PopStyleVar(3);
        if (!shows) return;
        // An export that starts while this is open takes its clip off the list, for good: the text has said so.
        if (std::erase_if(discard_.clips, [&](const Item& i) { return beingExported(i.file); })) discard_.skipped = true;
        if (discard_.clips.empty()) {
            problem_ = kHeld;
            ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
            return;
        }
        const auto starred = std::count_if(discard_.clips.begin(), discard_.clips.end(), [](const Item& i) { return i.starred; });
        const size_t count = discard_.clips.size();
        ImGui::PushFont(titleFont_, ImGui::GetStyle().FontSizeBase * 1.1f);
        ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32_WHITE);
        ImGui::TextWrapped("%s", count == 1 ? "Move clip to Recycle Bin?" : ("Move " + std::to_string(count) + " clips to Recycle Bin?").c_str());
        ImGui::PopStyleColor();
        ImGui::PopFont();

        ImGui::PushStyleColor(ImGuiCol_Text, kMauve);
        if (count == 1) {
            ImGui::TextWrapped("%s", discard_.clips[0].name.c_str());
            if (starred) ImGui::TextWrapped("It is starred.");
        } else {
            int64_t bytes = 0;
            for (const auto& i : discard_.clips) bytes += i.bytes;
            ImGui::TextWrapped("%s in total", megabytes(bytes).c_str());
            if (starred) ImGui::TextWrapped("Starred clips among them: %d", int(starred));
        }
        if (discard_.skipped) ImGui::TextWrapped("1 clip is being exported and will be skipped.");
        ImGui::PopStyleColor();

        ImGui::Dummy({0, std::floor(4 * scale_)});
        const ImVec2 size{std::floor(90 * scale_), 0};
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - size.x * 2 - ImGui::GetStyle().ItemSpacing.x);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0);
        // A step lighter than usual, as the box itself has the colour of a button.
        ImGui::PushStyleColor(ImGuiCol_Button, kPanelHover);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, kPanelActive);
        const bool cancel = ImGui::Button("Cancel", size) || ImGui::IsKeyPressed(ImGuiKey_Escape, false);
        ImGui::PopStyleColor(2);
        ImGui::SameLine();
        const bool confirm = primaryButton("Delete", size) || ImGui::IsKeyPressed(ImGuiKey_Enter, false) ||
                             ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false);
        ImGui::PopStyleVar();
        if (confirm && !cancel) {
            std::vector<std::wstring> files;
            for (const auto& i : discard_.clips) files.push_back(i.file);
            later_ = [this, files = std::move(files)] { discard(files); };
        }
        if (confirm || cancel) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }

    // ---- the preview

    // What plays now, or shows while paused.
    double shownTime() const { return player_->playing() ? player_->position() : player_->shownFrame().first; }

    // The clip's name; a click turns it into a box for a new one. Enter or a click elsewhere saves, Escape doesn't.
    void drawTitle(float room) {
        const std::wstring stem = fs::path(selected_).stem();
        if (titling_) {
            ImGui::SetNextItemWidth(room);
            if (std::exchange(titleFocus_, false)) ImGui::SetKeyboardFocusHere();
            ImGui::InputText("##title", title_, sizeof title_, ImGuiInputTextFlags_AutoSelectAll);
            if (!ImGui::IsItemDeactivated()) return;
            titling_ = false;
            const std::wstring name = trimmed(title_);  // after Escape, what it was before
            if (!name.empty() && name != stem) later_ = [this, file = selected_, name] { renameClip(file, name); };
            return;
        }
        const std::string text = utf8(stem);
        const ImVec2 at = ImGui::GetCursorScreenPos(), size{std::clamp(ImGui::CalcTextSize(text.c_str()).x, 1.f, room), ImGui::GetFrameHeight()};
        if (ImGui::InvisibleButton("title", size)) {
            titling_ = titleFocus_ = true;
            setText(title_, stem);
        }
        const bool hover = ImGui::IsItemHovered();
        if (hover) ImGui::SetMouseCursor(ImGuiMouseCursor_TextInput);
        ImGui::SetItemTooltip("Click to rename");
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const float y = at.y + ImGui::GetStyle().FramePadding.y;
        ImGui::RenderTextEllipsis(dl, {at.x, y}, {at.x + size.x, at.y + size.y}, at.x + size.x, text.c_str(), nullptr, nullptr);
        if (hover) dl->AddLine({at.x, y + ImGui::GetTextLineHeight()}, {at.x + size.x, y + ImGui::GetTextLineHeight()}, faded(kMauve, 150));
    }

    // The controls take one line if they fit, or two.
    float iconWidth() const { return std::floor(ImGui::GetFrameHeight() * 1.3f); }
    float transportWidth() const {
        const float gap = ImGui::GetStyle().ItemSpacing.x;
        return (iconWidth() + gap) * 3 + ImGui::CalcTextSize((clock(player_->duration()) + " / " + clock(player_->duration())).c_str()).x + gap;
    }
    static std::string tenths(double seconds) {
        char buf[32];
        snprintf(buf, sizeof buf, "%.1fs", seconds);
        return buf;
    }
    float trimButtonsWidth() const {
        const ImGuiStyle& s = ImGui::GetStyle();
        return ImGui::CalcTextSize("Reset trim").x + ImGui::CalcTextSize("?").x + s.FramePadding.x * 2 + s.ItemSpacing.x;
    }
    // At its widest, but without the ends of the trim, which only show during a drag and where they fit.
    float trimWidth() const {
        return ImGui::CalcTextSize("Trim:").x + 5 * scale_ + ImGui::CalcTextSize(tenths(player_->duration()).c_str()).x + 14 * scale_ + trimButtonsWidth();
    }

    void drawPreview() {
        if (!player_) return drawMessage();
        const ImGuiStyle& style = ImGui::GetStyle();
        const SIZE s = player_->size();
        // Everything below the picture has a fixed height; the picture gets the rest.
        const bool two = transportWidth() + 14 * scale_ + trimWidth() > ImGui::GetContentRegionAvail().x;
        const bool message = !problem_.empty() || !note_.empty();
        const float below = ImGui::GetFrameHeightWithSpacing() * float(1 + two + message) + kScrubBar * scale_ + style.ItemSpacing.y;
        const ImVec2 room{ImGui::GetContentRegionAvail().x, std::max(40 * scale_, ImGui::GetContentRegionAvail().y - below)};
        const ImVec2 at = ImGui::GetCursorScreenPos();
        if (ImGui::InvisibleButton("picture", room)) playPause();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(at, {at.x + room.x, at.y + room.y}, IM_COL32_BLACK);
        if (picture_->image()) {
            const float k = std::min(room.x / float(s.cx), room.y / float(s.cy));
            const ImVec2 z{std::floor(float(s.cx) * k), std::floor(float(s.cy) * k)};
            const ImVec2 p{std::floor(at.x + (room.x - z.x) / 2), std::floor(at.y + (room.y - z.y) / 2)};
            dl->AddImage(ImTextureRef(ImTextureID(picture_->image())), p, {p.x + z.x, p.y + z.y});
        }
        if (const std::string e = player_->error(); !e.empty())
            dl->AddText({at.x + 12 * scale_, at.y + 12 * scale_}, kProblem, ("Preview problem: " + e).c_str());
        drawScrubBar();
        drawTransport();
        if (!two) ImGui::SameLine(0, 14 * scale_);
        drawTrim();
        if (message) drawMessage();
    }

    void drawTransport() {
        const auto [from, to] = player_->shownFrame();
        const float left = ImGui::GetCursorPosX();
        ImGui::PushItemFlag(ImGuiItemFlags_ButtonRepeat, true);
        if (iconButton("##back", Icon::Back, "Previous frame (,)")) step(from - 0.002);
        ImGui::PopItemFlag();
        ImGui::SameLine();
        if (iconButton("##play", player_->playing() ? Icon::Pause : Icon::Play, player_->playing() ? "Pause (Space)" : "Play (Space)")) playPause();
        ImGui::SameLine();
        ImGui::PushItemFlag(ImGuiItemFlags_ButtonRepeat, true);
        if (iconButton("##forward", Icon::Forward, "Next frame (.)")) step(to + 0.002);
        ImGui::PopItemFlag();
        ImGui::SameLine();
        // As wide as it ever gets, so that what follows never moves.
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const float width = left + transportWidth() - ImGui::GetStyle().ItemSpacing.x - ImGui::GetCursorPosX();
        ImGui::Dummy({width, ImGui::GetFrameHeight()});
        const std::string now = clock(shownTime());
        const float y = at.y + ImGui::GetStyle().FramePadding.y;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddText({at.x, y}, kText, now.c_str());
        dl->AddText({at.x + ImGui::CalcTextSize(now.c_str()).x, y}, kMauve, (" / " + clock(player_->duration())).c_str());
    }

    // How long the trim is and what to do about it, at the right. While a handle is dragged, also where it starts and ends.
    void drawTrim() {
        const float space = 5 * scale_, gap = 14 * scale_, room = ImGui::GetContentRegionAvail().x - trimButtonsWidth();
        using Parts = std::vector<std::pair<const char*, std::string>>;
        const auto width = [&](const Parts& parts) {
            float w = 0;
            for (const auto& [name, value] : parts) w += ImGui::CalcTextSize(name).x + space + ImGui::CalcTextSize(value.c_str()).x + gap;
            return w;
        };
        Parts parts{{"Trim:", tenths(out_ - in_)}};
        if (dragging_ > 1)
            if (const Parts all{{"In", timestamp(in_)}, {"Out", timestamp(out_)}, {"Length", timestamp(out_ - in_)}}; width(all) <= room) parts = all;
        const float wide = width(parts);
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::floor(std::max(0.f, room - wide)));
        const ImVec2 at = ImGui::GetCursorScreenPos();
        ImGui::Dummy({wide - gap, ImGui::GetFrameHeight()});
        ImGui::SetItemTooltip("What the trim keeps: %s to %s.\nI and O set the start and end to the picture that shows.", timestamp(in_).c_str(), timestamp(out_).c_str());
        float x = at.x;
        for (const auto& [name, value] : parts) {
            const float y = at.y + ImGui::GetStyle().FramePadding.y;
            ImDrawList* dl = ImGui::GetWindowDrawList();
            dl->AddText({x, y}, kMauve, name);
            x += ImGui::CalcTextSize(name).x + space;
            dl->AddText({x, y}, kText, value.c_str());
            x += ImGui::CalcTextSize(value.c_str()).x + gap;
        }
        ImGui::SameLine(0, gap);
        ImGui::BeginDisabled(in_ <= 0 && out_ >= player_->duration());
        if (ImGui::Button("Reset trim")) resetTrim();
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("?");
        ImGui::SetItemTooltip("Space: play or pause\n"
                              "Left / Right: one second\n"
                              ", / . : one frame\n"
                              "I / O: start or end the trim here\n"
                              "Home / End: go to the start or end of the trim\n"
                              "S: star the clip\n"
                              "Ctrl+Shift+S: save the export as\n"
                              "Esc: close the clip\n"
                              "Shift while dragging a handle: slower\n"
                              "Double-click inside the trim: reset it\n"
                              "Double-click a volume or the zoom: reset it\n"
                              "Wheel on the timeline: zoom\n"
                              "Shift+wheel: move along");
    }

    // The whole clip, however far the timeline is zoomed in. Click or drag to go there.
    static constexpr float kScrubBar = 14;  // the height that takes the mouse; the bar itself is slimmer
    void drawScrubBar() {
        const ImVec2 at = ImGui::GetCursorScreenPos(), size{ImGui::GetContentRegionAvail().x, kScrubBar * scale_};
        const float knob = 5 * scale_, x0 = at.x + knob, span = std::max(1.f, size.x - knob * 2);
        const double length = std::max(player_->duration(), 0.001);
        ImGui::InvisibleButton("scrub", size);
        const bool active = ImGui::IsItemActive(), lit = active || ImGui::IsItemHovered();
        const double under = std::clamp(double(ImGui::GetIO().MousePos.x - x0) / span, 0.0, 1.0) * length;
        if (ImGui::IsItemActivated()) {
            resume_ = player_->playing();
            player_->pause();
            draggedTo_ = -1;
        }
        if (active && under != draggedTo_) player_->seek(draggedTo_ = under);
        if (ImGui::IsItemDeactivated()) resumeAfterDrag();

        const auto x = [&](double t) { return x0 + float(std::clamp(t / length, 0.0, 1.0) * span); };
        const float middle = at.y + size.y / 2, half = (lit ? 3 : 2) * scale_, top = middle - half, bottom = middle + half;
        const float px = x(player_->position()), xi = x(in_), xo = x(out_), x1 = x0 + span;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled({x0, top}, {x1, bottom}, kPanelActive, half);
        dl->AddRectFilled({x0, top}, {px, bottom}, kTaupe, half);
        // What the trim leaves out is dimmed, with a tick at each end that moved.
        const float tick = 5 * scale_;
        if (in_ > 0) {
            dl->AddRectFilled({x0, top}, {xi, bottom}, faded(kShade, 160), half, ImDrawFlags_RoundLeft);
            dl->AddRectFilled({xi - 1 * scale_, middle - tick}, {xi + 1 * scale_, middle + tick}, kMauve);
        }
        if (out_ < player_->duration()) {
            dl->AddRectFilled({xo, top}, {x1, bottom}, faded(kShade, 160), half, ImDrawFlags_RoundRight);
            dl->AddRectFilled({xo - 1 * scale_, middle - tick}, {xo + 1 * scale_, middle + tick}, kMauve);
        }
        dl->AddCircleFilled({px, middle}, knob, kText);
        if (lit) drawReadout(clock(under, true), x(under), at.y - 2 * scale_, at.x, at.x + size.x);
    }

    // A small time label above `low`, centred on `middle` but kept between the edges.
    void drawReadout(const std::string& text, float middle, float low, float from, float to) const {
        const float size = ImGui::GetFontSize() * 0.78f, pad = 5 * scale_;
        const ImVec2 t = ImGui::GetFont()->CalcTextSizeA(size, FLT_MAX, 0, text.c_str());
        const float width = t.x + pad * 2, high = low - t.y - 2 * scale_;
        const float left = std::floor(std::max(from, std::min(middle - width / 2, to - width)));
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled({left, high}, {left + width, low}, kPanelActive, 4 * scale_);
        dl->AddText(ImGui::GetFont(), size, {left + pad, high + 1 * scale_}, kText, text.c_str());
    }

    // A slim meter of what plays on some tracks, the loudest of them; faint while nothing does.
    void drawMeter(const std::vector<size_t>& tracks, float x0, float y, float width) {
        const float high = std::floor(3 * scale_);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        float level = Player::kQuiet;
        bool heard = false;
        if (player_->playing() && !silent_ && volume_ > 0)
            for (const size_t n : tracks)
                if (!player_->tracks()[n].muted) {
                    heard = true;
                    level = std::max(level, player_->level(n, shownTime()));
                }
        dl->AddRectFilled({x0, y}, {x0 + width, y + high}, faded(kPanelActive, heard ? 255 : 130), high / 2);
        const auto x = [&](float db) { return x0 + width * (1 - db / Player::kQuiet); };
        const auto part = [&](float from, float to, ImU32 colour) {
            if (level > from) dl->AddRectFilled({x(from), y}, {x(std::min(level, to)), y + high}, colour);
        };
        part(Player::kQuiet, -12, kTaupe);
        part(-12, -3, kMauve);
        part(-3, 0, kText);
    }

    std::string exportDetails() const { return utf8(exported_.native()) + (exportingAs_ != Preset::Original ? "\n" + encodeDetails(result_) : ""); }

    // How the open clip's last export went, and what to do with the file.
    void drawResult() {
        if (!exportFailed_.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, kProblem);
            ImGui::TextWrapped("%s", exportFailed_.c_str());
            ImGui::PopStyleColor();
            return;
        }
        if (exported_.empty()) return;
        const float all = ImGui::GetContentRegionAvail().x, gap = ImGui::GetStyle().ItemSpacing.x, half = std::floor((all - gap) / 2);
        const std::string summary = exportSaid_.empty() ? "Saved \xC2\xB7 " + clock(result_.seconds) + " \xC2\xB7 " + megabytes(result_.bytes) : exportSaid_;
        ImGui::TextDisabled("%s", summary.c_str());

        const std::string name = utf8(exported_.filename());
        const ImVec2 at = ImGui::GetCursorScreenPos(), size{all, ImGui::GetTextLineHeight()};
        ImGui::Dummy(size);
        ImGui::SetItemTooltip("%s", exportDetails().c_str());
        ImGui::RenderTextEllipsis(ImGui::GetWindowDrawList(), at, {at.x + size.x, at.y + size.y}, at.x + size.x, name.c_str(), nullptr, nullptr);

        if (ImGui::Button("Copy file", {half, 0})) exportSaid_ = copyFile(wnd_, exported_) ? "Copied, ready to paste" : "The clipboard is in use, try again";
        ImGui::SameLine();
        if (ImGui::Button("Open folder", {all - gap - half, 0})) exportSaid_ = showInFolder(exported_) ? "" : "The folder can't be opened";
    }

    void drawMessage() {
        if (!problem_.empty()) {
            ImGui::TextColored(ImColor(kProblem), "%s", problem_.c_str());
            ImGui::SetItemTooltip("%s", problem_.c_str());
        } else if (!note_.empty()) {
            ImGui::TextDisabled("%s", note_.c_str());
        }
    }

    std::string codecName() const {
        switch (player_->codec()) {
        case AV_CODEC_ID_H264: return "H.264";
        case AV_CODEC_ID_AV1: return "AV1";
        case AV_CODEC_ID_HEVC: return "HEVC";
        default: return avcodec_get_name(player_->codec());
        }
    }

    // ---- sound and export

    // By hand, which ends a solo with the tracks as they are.
    void setMuted(size_t track, bool muted) {
        player_->tracks()[track].muted = muted;
        solo_ = -1;
    }

    // Mutes all other tracks, or puts them back as they were.
    void toggleSolo(size_t track) {
        auto& tracks = player_->tracks();
        if (solo_ < 0) {
            soloWas_.clear();
            for (const auto& t : tracks) soloWas_.push_back(t.muted);
        }
        solo_ = solo_ == int(track) ? -1 : int(track);
        for (size_t i = 0; i < tracks.size(); ++i) tracks[i].muted = solo_ < 0 ? soloWas_[i] : i != track;
    }

    // The rows below the filmstrip. Mix is the preview as a whole; the others are the clip's own tracks.
    static constexpr int kMix = -1, kNone = -2;  // the second: not in this clip, and never in rows()
    struct Row {
        std::string name;
        int track;
    };
    std::vector<Row> rows() const {
        std::vector<Row> out{{"Mix", kMix}, {"Game", kNone}, {"Discord", kNone}, {"Mic", kNone}};
        std::vector<int> rest;
        for (int i = 0; player_ && i < int(player_->tracks().size()); ++i) {
            const std::string& title = player_->tracks()[size_t(i)].title;
            const size_t slot = title == "Game" ? 1 : title == "Discord" ? 2 : title == "Microphone" ? 3 : 0;
            if (slot && out[slot].track == kNone) out[slot].track = i;
            else rest.push_back(i);
        }
        // Others keep their names: the PC's whole sound, or whatever a file from elsewhere has.
        for (const int i : rest) {
            const std::string& title = player_->tracks()[size_t(i)].title;
            const Row row{title == "System audio" ? "System" : title == kMixTitle ? "Game+Mic" : shortened(wide(title), 24), i};
            const auto free = std::find_if(out.begin(), out.end(), [](const Row& r) { return r.track == kNone; });
            if (free != out.end()) *free = row;
            else out.push_back(row);
        }
        std::erase_if(out, [](const Row& r) { return r.track == kNone; });
        return out;
    }

    // Which of the usual tracks the clip lacks. Empty if none, or if they may be mixed into one.
    std::string missingTracks() const {
        const auto& tracks = player_->tracks();
        if (tracks.empty()) return "No sound in this clip";
        const auto has = [&](const char* title) { return std::any_of(tracks.begin(), tracks.end(), [&](const auto& t) { return t.title == title; }); };
        if (has(kMixTitle)) return "";
        const bool discord = has("Discord"), mic = has("Microphone");
        return discord && mic ? "" : discord ? "No Mic track" : mic ? "No Discord track" : "No Discord or Mic track";
    }

    // Room for the longest name in the column before the timeline.
    float trackNameWidth(const std::vector<Row>& rows) const {
        float widest = 0;
        for (const Row& r : rows) widest = std::max(widest, ImGui::CalcTextSize(r.name.c_str()).x);
        return std::floor(std::clamp(widest + 12 * scale_, kTrackName * scale_, 200 * scale_));
    }

    // Mute, solo, volume and meter of a row, in the column before the timeline.
    void drawTrackControls(const Row& r, float left, float name, float width, float top, float height) {
        auto& tracks = player_->tracks();
        const bool mix = r.track == kMix;
        const size_t track = size_t(std::max(r.track, 0));
        const bool muted = mix ? silent_ : tracks[track].muted.load();
        const float size = std::floor(std::min(20 * scale_, height)), y = std::floor(top + (height - size) / 2);
        const float mute = left + name, solo = mute + size + std::floor(3 * scale_);
        textLine(left, top + (height - ImGui::GetTextLineHeight()) / 2, mute - 4 * scale_, muted ? faded(kMauve, 110) : kText, r.name);

        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImGui::PushID(r.name.c_str());
        ImGui::PushID(r.track);
        const auto toggle = [&](const char* letter, float x, bool on, bool usable, const char* tip) {
            ImGui::SetCursorScreenPos({x, y});
            ImGui::BeginDisabled(!usable);
            const bool pressed = ImGui::InvisibleButton(letter, {size, size});
            ImGui::SetItemTooltip("%s", tip);
            const bool hover = ImGui::IsItemHovered();
            dl->AddRectFilled({x, y}, {x + size, y + size}, ImGui::GetColorU32(on ? hover ? kBrownHover : kBrown : hover ? kPanelHover : kPanel), 3 * scale_);
            const float font = size * 0.75f;
            const ImVec2 s = ImGui::GetFont()->CalcTextSizeA(font, FLT_MAX, 0, letter);
            dl->AddText(ImGui::GetFont(), font, {x + (size - s.x) / 2, y + (size - s.y) / 2}, ImGui::GetColorU32(on ? IM_COL32_WHITE : hover ? kText : kMauve), letter);
            ImGui::EndDisabled();
            return pressed;
        };
        if (mix) {
            if (toggle("M", mute, muted, true, muted ? "Unmute the preview" : "Mute the preview. Exports aren't affected.")) {
                silent_ = !silent_;
                player_->setVolume(silent_ ? 0 : volume_);
            }
            if (toggle("S", solo, false, solo_ >= 0, "End solo: hear all tracks again") && solo_ >= 0) toggleSolo(size_t(solo_));
        } else {
            const bool alone = solo_ == r.track;
            if (toggle("M", mute, muted, true, muted ? "Unmute, in the preview and the export" : "Mute, in the preview and the export")) setMuted(track, !muted);
            if (toggle("S", solo, alone, tracks.size() > 1, alone ? "End solo" : "Solo: mute all other tracks, in the preview and the export")) toggleSolo(track);
        }

        const float from = solo + size + std::floor(8 * scale_), room = left + width - from;
        ImGui::SetCursorScreenPos({from, top + std::floor((height - ImGui::GetFrameHeight()) / 2) - 2 * scale_});
        int percent = int(std::lround((mix ? volume_ : tracks[track].volume.load()) * 100));
        const int before = percent;
        ImGui::BeginDisabled(muted && !mix);
        slider("##volume", &percent, 0, mix ? 100 : 200, "%d%%", 0, nullptr, room);
        if (sliderReset()) percent = 100;
        ImGui::EndDisabled();
        ImGui::SetItemTooltip("%s", mix ? "Preview volume only. Exports aren't affected." : "For the preview and the export. At 100% the sound isn't touched.");
        if (percent != before) {
            if (mix) {
                volume_ = float(percent) / 100;
                silent_ = false;
                player_->setVolume(volume_);
            } else tracks[track].volume = float(percent) / 100;
        }
        ImGui::PopID();
        ImGui::PopID();
        std::vector<size_t> heard;
        if (mix)
            for (size_t i = 0; i < tracks.size(); ++i) heard.push_back(i);
        else heard.push_back(track);
        drawMeter(heard, from, top + height - 7 * scale_, room - sliderRoom());
    }

    // One of the choices for an export. True if it was clicked.
    bool exportChoice(const char* name, const std::string& about, bool on, float air) const {
        const float line = ImGui::GetTextLineHeight(), pad = std::floor(6 * scale_ + air), radius = 6 * scale_;
        const ImVec2 at = ImGui::GetCursorScreenPos(), size{ImGui::GetContentRegionAvail().x, line * 2 + pad * 2};
        const bool pressed = ImGui::InvisibleButton(name, size), hover = ImGui::IsItemHovered();
        if (hover) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(at, {at.x + size.x, at.y + size.y}, on ? kBrown : hover ? kPanelHover : kPanel, ImGui::GetStyle().FrameRounding);
        const ImVec2 c{at.x + pad + radius + 2 * scale_, at.y + pad + line / 2};
        dl->AddCircle(c, radius, on ? IM_COL32_WHITE : kMauve, 0, std::max(1.f, 1.3f * scale_));
        if (on) dl->AddCircleFilled(c, radius * 0.5f, IM_COL32_WHITE);
        const float x = c.x + radius + 8 * scale_, right = at.x + size.x - pad;
        textLine(x, at.y + pad, right, on ? IM_COL32_WHITE : kText, name);
        textLine(x, at.y + pad + line, right, on ? IM_COL32_WHITE : kMauve, about);
        return pressed;
    }

    // Two buttons of which one is on. Returns the one that is, after a click.
    static bool either(const char* first, const char* second, bool isSecond) {
        const float gap = std::floor(ImGui::GetStyle().ItemSpacing.x / 2), all = ImGui::GetContentRegionAvail().x, half = std::floor((all - gap) / 2);
        if (!isSecond) activeButton(first, {half, 0});
        else if (ImGui::Button(first, {half, 0})) isSecond = false;
        ImGui::SameLine(0, gap);
        if (isSecond) activeButton(second, {all - gap - half, 0});
        else if (ImGui::Button(second, {all - gap - half, 0})) isSecond = true;
        return isSecond;
    }

    void drawExport() {
        // A tall panel spreads out a little, instead of leaving all of its room below the buttons.
        const float air = std::floor(std::clamp((ImGui::GetContentRegionAvail().y - 520 * scale_) / 12, 0.f, 6 * scale_));
        const ImVec2 spacing = ImGui::GetStyle().ItemSpacing;
        heading("Export");
        if (!player_) return;
        const std::string length = clock(out_ - in_);
        ImGui::SameLine(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - ImGui::CalcTextSize(length.c_str()).x);
        ImGui::TextDisabled("%s", length.c_str());
        ImGui::SetItemTooltip("What the trim keeps");
        ImGui::PushStyleVarY(ImGuiStyleVar_ItemSpacing, spacing.y + std::floor(air / 2));

        const auto& tracks = player_->tracks();
        const auto unmuted = int(std::count_if(tracks.begin(), tracks.end(), [](const auto& t) { return !t.muted; }));
        const float column = 86;
        char about[64];
        snprintf(about, sizeof about, "Under %g MB \xC2\xB7 %s", double(limitBytes_) / 1e6, av1_ ? "AV1" : "H.264");
        if (exportChoice("Discord", about, preset_ == Preset::Discord, air)) preset_ = Preset::Discord;
        if (preset_ == Preset::Discord) {
            label("Size limit", column);
            // Later, as a new config can close the clip.
            if (const auto v = number("##exportLimit", cfg_.exportLimitMB, {10, 20, 50, 100}, "%g MB"))
                later_ = [this, mb = *v] { change([mb](Config& c) { c.exportLimitMB = mb; }); };
        }
        if (exportChoice("YouTube", "1440p, for a better codec there", preset_ == Preset::YouTube, air)) preset_ = Preset::YouTube;
        const bool custom = preset_ == Preset::Original || preset_ == Preset::Compressed;
        if (exportChoice("Custom", "Lossless, or compressed to a size", custom, air) && !custom) preset_ = compress_ ? Preset::Compressed : Preset::Original;
        if (preset_ == Preset::Original || preset_ == Preset::Compressed) {
            compress_ = either("Lossless", "Compress", preset_ == Preset::Compressed);
            preset_ = compress_ ? Preset::Compressed : Preset::Original;
            if (compress_) {
                customAv1_ = either("H.264", "AV1", customAv1_);
                label("Size limit", column);
                if (const auto v = number("##customLimit", customLimitMB_, {20, 50, 100, 250, 500}, "%g MB")) customLimitMB_ = std::clamp(*v, 1.0, 10000.0);
            } else {
                ImGui::BeginDisabled(unmuted < 2);
                checkbox("Keep separate tracks", &separate_);
                ImGui::EndDisabled();
                ImGui::SetItemTooltip("Off: one track with everything that isn't muted.\n"
                                      "On: the same, followed by each track on its own\nas it was recorded, for editing.");
            }
        }

        divider(3 + air / scale_);
        drawForecast(preset_ == Preset::Original  ? losslessForecast(unmuted)
                     : preset_ == Preset::YouTube ? youTubeForecast()
                                                  : sizedForecast());
        const ImVec2 wide{ImGui::GetContentRegionAvail().x, std::floor(ImGui::GetFrameHeight() * 1.25f)};
        if (exporting_) {
            if (ImGui::Button("Cancel export", wide)) cancel_ = true;
            thinBar(progress_);
            const std::string what = beingExported(selected_) ? "Exporting" : "Exporting " + utf8(exportFrom_.stem());
            ImGui::TextDisabled("%d%%  %s", int(progress_ * 100), what.c_str());
        } else {
            const char* go = preset_ == Preset::Discord   ? "Export for Discord"
                             : preset_ == Preset::YouTube ? "Export for YouTube"
                             : preset_ == Preset::Original ? "Export lossless"
                                                           : "Export compressed";
            if (primaryButton(go, wide)) startExport(preset_);
            if (ImGui::Button("Save as\xE2\x80\xA6  Ctrl+Shift+S", {wide.x, 0})) later_ = [this] { saveAs(preset_); };
        }
        ImGui::PopStyleVar();
        drawResult();
    }

    // ---- the timeline

    static constexpr float kTrackName = 62;  // before a row's controls, at least

    static float rowHeight(size_t rows) { return rows <= 5 ? 36 : std::max(18.f, 180.f / float(rows)); }
    float waveHeight() const { return std::floor(rowHeight(rows().size()) * scale_); }

    // The ruler, the filmstrip and the sound.
    float rowsHeight() const {
        return std::floor(18 * scale_) + std::floor(46 * scale_) + float(rows().size()) * (std::floor(3 * scale_) + waveHeight());
    }

    float timelineHeight() const {
        const ImGuiStyle& s = ImGui::GetStyle();
        return rowsHeight() + 8 * scale_ + s.ItemSpacing.y + s.WindowPadding.y * 2 + 2 * scale_;
    }

    double shortestView() const { return std::min(player_->duration(), 1.0); }

    // Shows `length` seconds, with t at that part of the width.
    void setView(double length, double t, double part) {
        const double all = player_->duration();
        viewLength_ = std::max(std::clamp(length, shortestView(), all), 0.001);
        viewFrom_ = std::clamp(t - part * viewLength_, 0.0, std::max(0.0, all - viewLength_));
    }

    void drawTimeline() {
        const float w = ImGui::GetContentRegionAvail().x, h = rowsHeight();
        const auto sound = rows();
        const float name = trackNameWidth(sound);
        // The column of names and controls. A longer name widens it, so that the sliders keep their size.
        const float names = std::floor(std::clamp(w * 0.22f, 270 * scale_, 320 * scale_) + name - kTrackName * scale_);
        const float grip = std::floor(12 * scale_), edge = grip + 2 * scale_;  // the handles sit outside what is kept
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const double length = std::max(player_->duration(), 0.001);
        const float x0 = at.x + names + edge, span = std::max(1.f, w - names - edge * 2);

        // Follows the playhead, but only when that moves, so the view can be moved away from it.
        double playhead = player_->position();
        if (playhead != followed_ && !dragging_ && (playhead < viewFrom_ || playhead > viewFrom_ + viewLength_)) setView(viewLength_, playhead, 0.1);
        followed_ = playhead;

        ImGui::SetCursorScreenPos({x0 - edge, at.y});
        ImGui::InvisibleButton("timeline", {span + edge * 2, h});
        const bool hovered = ImGui::IsItemHovered();
        const auto& io = ImGui::GetIO();
        const float mouse = io.MousePos.x;
        const auto x = [&](double t) { return x0 + float((t - viewFrom_) / viewLength_ * span); };
        const auto time = [&](float px) { return viewFrom_ + std::clamp(double(px - x0) / span, 0.0, 1.0) * viewLength_; };
        const float film = at.y + std::floor(18 * scale_), waves = film + std::floor(46 * scale_), bottom = at.y + h, x1 = x0 + span;
        if ((hovered || dragging_) && io.MouseWheel != 0) {
            const double zoomed = viewLength_ * std::pow(0.8, io.MouseWheel);
            // A handle being dragged stays where it is on the screen.
            if (const double held = dragging_ == 2 ? in_ : out_; dragging_ > 1) setView(zoomed, held, std::clamp((held - viewFrom_) / viewLength_, 0.0, 1.0));
            else if (io.KeyShift) setView(viewLength_, viewFrom_ - io.MouseWheel * viewLength_ * 0.15, 0);
            else setView(zoomed, time(mouse), std::clamp(double(mouse - x0) / span, 0.0, 1.0));
        }

        // Which handle is under the mouse. The ruler above them always moves the playhead.
        const float slop = 4 * scale_, din = std::abs(mouse - (x(in_) - grip / 2)), dout = std::abs(mouse - (x(out_) + grip / 2));
        const int over = !hovered || io.MousePos.y < film || std::min(din, dout) > grip / 2 + slop ? 0 : din < dout ? 2 : 3;
        const bool activated = ImGui::IsItemActivated();
        const bool inside = !over && io.MousePos.y >= film && mouse > x(in_) && mouse < x(out_);
        // Both clicks have to be inside the bracket, not on a handle or the ruler.
        const bool reset = activated && inside && pressedInside_ && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && (in_ > 0 || out_ < player_->duration());
        if (activated) pressedInside_ = inside;
        if (reset) {
            resetTrim();
        } else if (activated) {
            dragging_ = over ? over : 1;
            resume_ = dragging_ == 1 && player_->playing();
            player_->pause();
            draggedTo_ = -1;
            grabbed_ = over == 2 ? in_ : out_;
            grabX_ = mouse;
        }
        if (ImGui::IsItemActive() && dragging_ == 1) {
            const double t = std::min(time(mouse), length);
            if (t != draggedTo_) player_->seek(draggedTo_ = t);
        } else if (ImGui::IsItemActive() && dragging_) {
            // By how far the mouse moved, so that a handle doesn't jump to it when grabbed.
            double& end = dragging_ == 2 ? in_ : out_;
            if (mouse != grabX_) {
                const double frame = player_->frameTime();
                // Past a limit the mouse has to come back first, except at the slow speed.
                if (io.KeyShift) grabbed_ = end;
                grabbed_ += double(mouse - grabX_) / span * viewLength_ * (io.KeyShift ? 0.1 : 1);
                grabX_ = mouse;
                const double t = std::clamp(grabbed_, std::min(viewFrom_, end), std::max(viewFrom_ + viewLength_, end));
                if (dragging_ == 2) in_ = std::clamp(t, 0.0, std::max(0.0, out_ - frame));
                else out_ = std::clamp(t, std::min(in_ + frame, length), length);
            }
            // The playhead goes along, which also keeps it inside the trim.
            if (end != draggedTo_) {
                draggedTo_ = end;
                player_->seek(dragging_ == 2 ? in_ : lastKept());
            }
        } else if (dragging_) {
            resumeAfterDrag();
            dragging_ = 0;
        }
        if (dragging_) playhead = player_->position();
        if (dragging_ > 1 || (!dragging_ && over)) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
        const bool fine = dragging_ > 1 && io.KeyShift;  // has its own readout, above the handle
        if ((hovered || dragging_) && !fine) {
            const int end = dragging_ ? dragging_ : over;
            ImGui::SetTooltip("%s", timestamp(end == 2 ? in_ : end == 3 ? out_ : std::min(time(mouse), length)).c_str());
        }

        ImDrawList* dl = ImGui::GetWindowDrawList();
        const float gap = std::floor(3 * scale_), wave = waveHeight();
        dl->PushClipRect({x0, at.y}, {x1, bottom}, true);
        drawRuler(x0, span, at.y, film);
        dl->AddRectFilled({x0, film}, {x1, waves}, kPanel);
        drawFilm(x0, span, film, waves);
        player_->updatePeaks();
        float top = waves + gap;
        for (const Row& r : sound) {
            const bool off = r.track >= 0 && player_->tracks()[size_t(r.track)].muted;
            dl->AddRectFilled({x0, top}, {x1, top + wave}, off ? faded(kPanel, 110) : kPanel);
            drawWave(r, x0, span, top, wave);
            top += wave + gap;
        }

        // Dimmed: what the export leaves out. Less so: what a lossless one adds in front, back to the keyframe.
        const float xi = x(in_), xo = x(out_), xk = preset_ != Preset::Original ? xi : x(snapToKeyframe(player_->keyframes(), in_));
        dl->AddRectFilled({x0, film}, {xk, bottom}, faded(kShade, 232));
        dl->AddRectFilled({xk, film}, {xi, bottom}, faded(kShade, 150));
        dl->AddRectFilled({xo, film}, {x1, bottom}, faded(kShade, 232));
        dl->PopClipRect();

        // One bracket around what is kept: a handle outside each end, joined along the top and bottom of the film.
        dl->PushClipRect({x0 - edge, at.y}, {x1 + edge, bottom}, true);
        // Lighter than brown, which is hard to see on a dark picture.
        const ImU32 bracket = dragging_ > 1 || (!dragging_ && over) ? kText : kTaupe;
        const float bar = std::max(2.f, std::floor(3 * scale_)), round = 5 * scale_, mid = (film + waves) / 2;
        dl->AddRectFilled({xi - grip, film}, {xi, waves}, bracket, round, ImDrawFlags_RoundLeft);
        dl->AddRectFilled({xo, film}, {xo + grip, waves}, bracket, round, ImDrawFlags_RoundRight);
        // Not into the margins when an end is out of view.
        if (const float l = std::max(xi, x0), r = std::min(xo, x1); l < r) {
            dl->AddRectFilled({l, film}, {r, film + bar}, bracket);
            dl->AddRectFilled({l, waves - bar}, {r, waves}, bracket);
        }
        for (const float c : {xi - grip / 2, xo + grip / 2})
            dl->AddRectFilled({c - 1 * scale_, mid - 8 * scale_}, {c + 1 * scale_, mid + 8 * scale_}, kWindow, 1 * scale_);
        // The ends go on through the sound, thinly.
        dl->AddRectFilled({xi - 1 * scale_, waves}, {xi, bottom}, bracket);
        dl->AddRectFilled({xo, waves}, {xo + 1 * scale_, bottom}, bracket);
        const float px = x(playhead);
        dl->AddRectFilled({px - 1 * scale_, at.y}, {px + 1 * scale_, bottom}, IM_COL32_WHITE);
        dl->PopClipRect();
        if (fine) {
            const std::string text = timestamp(dragging_ == 2 ? in_ : out_) + " \xC2\xB7 fine";
            drawReadout(text, dragging_ == 2 ? xi - grip / 2 : xo + grip / 2, film - 2 * scale_, x0 - edge, x1 + edge);
        }
        top = waves + gap;
        const float column = names - std::floor(14 * scale_);
        for (const Row& r : sound) {
            drawTrackControls(r, at.x, name, column, top, wave);
            top += wave + gap;
        }
        drawZoom(at.x, column, film, waves - film);
        const float under = bottom + ImGui::GetStyle().ItemSpacing.y;
        // Next to the bar, so that it takes no height of its own.
        if (const std::string missing = missingTracks(); !missing.empty()) {
            const float size = ImGui::GetFontSize() * 0.78f;
            dl->AddText(ImGui::GetFont(), size, {at.x, std::floor(under + 4 * scale_ - size / 2)}, faded(kMauve, 170), missing.c_str());
        }
        drawViewBar(x0, span, under);
    }

    void drawRuler(float x0, float span, float top, float bottom) const {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        double step = 1200;
        for (const double s : {0.1, 0.2, 0.5, 1.0, 2.0, 5.0, 10.0, 15.0, 30.0, 60.0, 120.0, 300.0, 600.0})
            if (s / viewLength_ * span >= 70 * scale_) {
                step = s;
                break;
            }
        const float size = ImGui::GetFontSize() * 0.78f;
        for (int64_t n = int64_t(viewFrom_ / step); double(n) * step <= viewFrom_ + viewLength_; ++n) {
            const double t = double(n) * step;
            const float x = x0 + float((t - viewFrom_) / viewLength_ * span);
            dl->AddLine({x, top + 3 * scale_}, {x, bottom}, faded(kMauve, 120));
            const std::string text = clock(t, step < 1);
            const float w = ImGui::GetFont()->CalcTextSizeA(size, FLT_MAX, 0, text.c_str()).x, gap = 4 * scale_;
            float left = x + gap;
            if (left + w > x0 + span) {
                // Cut off at the edge, so it goes before its line, unless the label before it is in the way.
                left = x - gap - w;
                if (w * 2 + gap * 3 > float(step / viewLength_ * span)) continue;
            }
            dl->AddText(ImGui::GetFont(), size, {left, top}, kTaupe, text.c_str());
        }
    }

    // Tiles stay in place on the clip, so they don't swim when the view moves.
    void drawFilm(float x0, float span, float top, float bottom) const {
        const auto pictures = strip_->pictures();
        if (pictures.empty()) return;
        const SIZE s = player_->size();
        const float width = std::max(8.f, (bottom - top) * std::clamp(float(s.cx) / float(std::max(s.cy, 1L)), 0.2f, 4.f));
        const double tile = width / span * viewLength_;
        for (int64_t n = int64_t(viewFrom_ / tile); double(n) * tile < std::min(viewFrom_ + viewLength_, player_->duration()); ++n) {
            const double middle = (double(n) + 0.5) * tile;
            auto p = std::upper_bound(pictures.begin(), pictures.end(), middle, [](double t, const auto& q) { return t < q.at; });
            if (p == pictures.end() && middle > pictures.back().at && !strip_->finished()) break;  // still to come
            if (p != pictures.begin()) --p;
            const float x = x0 + float((double(n) * tile - viewFrom_) / viewLength_ * span);
            ImGui::GetWindowDrawList()->AddImage(ImTextureRef(ImTextureID(p->image.get())), {x, top}, {x + width, bottom});
        }
    }

    // Mix draws all that is heard, as loud together as they are at most.
    void drawWave(const Row& r, float x0, float span, float top, float height) const {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const float mid = top + height / 2;
        std::vector<std::pair<const std::vector<uint8_t>*, float>> parts;  // peaks and volume
        bool muted = false;
        for (int i = 0; const auto& t : player_->tracks()) {
            if (r.track == kMix ? !t.muted.load() : r.track == i) parts.emplace_back(&t.peaks, t.volume.load());
            if (r.track == i++) muted = t.muted;
        }
        const ImU32 colour = muted ? faded(kTaupe, 60) : kTaupe;
        const double each = viewLength_ / span * Player::kPeakRate;  // peaks per pixel
        if (parts.empty()) {  // no sound at all: a flat line
            dl->AddRectFilled({x0, mid - 0.5f}, {x0 + span, mid + 0.5f}, faded(kTaupe, 60));
            return;
        }
        for (int px = 0; px < int(span); ++px) {
            const double from = viewFrom_ * Player::kPeakRate + px * each;
            const size_t a = size_t(from);
            float loudest = 0;
            bool any = false;
            for (const auto& [peaks, volume] : parts) {
                const size_t b = std::min(peaks->size(), std::max(a + 1, size_t(from + each)));
                if (a >= b) continue;
                any = true;
                loudest += float(*std::max_element(peaks->begin() + ptrdiff_t(a), peaks->begin() + ptrdiff_t(b))) / 255 * volume;
            }
            if (!any) break;
            // The root, so that quiet parts can be seen too.
            const float half = std::max(0.5f, std::sqrt(std::min(1.f, loudest)) * (height / 2 - 1));
            dl->AddRectFilled({x0 + float(px), mid - half}, {x0 + float(px + 1), mid + half}, colour);
        }
    }

    // Which part of the clip shows; drag it to move along.
    void drawViewBar(float x0, float span, float top) {
        const float height = 8 * scale_;
        ImGui::SetCursorScreenPos({x0, top});
        ImGui::InvisibleButton("view", {span, height});
        const double length = std::max(player_->duration(), 0.001);
        if (ImGui::IsItemActive()) {
            const double t = std::clamp(double(ImGui::GetIO().MousePos.x - x0) / span, 0.0, 1.0) * length;
            if (ImGui::IsItemActivated()) panAt_ = t >= viewFrom_ && t <= viewFrom_ + viewLength_ ? (t - viewFrom_) / viewLength_ : 0.5;
            setView(viewLength_, t, panAt_);
        }
        if (viewLength_ >= length) return;  // all of it shows
        const float a = x0 + float(viewFrom_ / length * span), b = std::max(a + 10 * scale_, x0 + float((viewFrom_ + viewLength_) / length * span));
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled({x0, top}, {x0 + span, top + height}, kPanelActive, height / 2);
        dl->AddRectFilled({a, top}, {b, top + height}, ImGui::IsItemActive() || ImGui::IsItemHovered() ? kMauve : kTaupe, height / 2);
    }

    // Beside the filmstrip, lined up with the volumes below it.
    void drawZoom(float left, float width, float top, float height) {
        const float y = top + std::floor((height - ImGui::GetTextLineHeight()) / 2), name = left + std::floor(kTrackName * scale_);
        const float from = name + std::floor(20 * scale_) * 2 + std::floor(3 * scale_) + std::floor(8 * scale_);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddText({left, y}, kText, "Video");
        dl->AddText({name, y}, kMauve, "Zoom");
        ImGui::SetCursorScreenPos({from, y - ImGui::GetStyle().FramePadding.y});
        const double most = std::log(player_->duration() / shortestView());
        ImGui::BeginDisabled(!(most > 0));
        int percent = most > 0 ? int(std::lround(std::log(player_->duration() / viewLength_) / most * 100)) : 0;
        const int before = percent;
        // The slider's own percentage would mean nothing beside this, so it can't be typed.
        const double zoom = player_->duration() / viewLength_;
        char shown[32] = "Fit";
        if (viewLength_ < player_->duration()) snprintf(shown, sizeof shown, zoom < 99.95 ? "%.1fx" : "%.0fx", zoom);
        slider("##zoom", &percent, 0, 100, "%d%%", ImGuiSliderFlags_NoInput, shown, left + width - from);
        if (sliderReset()) {
            setView(player_->duration(), 0, 0);
        } else if (percent != before) {
            // Around the playhead if that shows, or else the middle.
            const double p = (player_->position() - viewFrom_) / viewLength_, part = p >= 0 && p <= 1 ? p : 0.5;
            setView(player_->duration() * std::exp(-most * percent / 100), viewFrom_ + part * viewLength_, part);
        }
        ImGui::EndDisabled();
    }

    // ---- drawing the settings

    static void hint(const char* text) {
        ImGui::PushStyleColor(ImGuiCol_Text, kMauve);
        ImGui::TextWrapped("%s", text);
        ImGui::PopStyleColor();
    }

    static void warning(const std::string& text) {
        ImGui::PushStyleColor(ImGuiCol_Text, kProblem);
        ImGui::TextWrapped("%s", text.c_str());
        ImGui::PopStyleColor();
    }

    // The next control fills the rest of the line.
    void label(const char* text, float column = 140) const {
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(text);
        ImGui::SameLine(ImGui::GetCurrentWindow()->WindowPadding.x + column * scale_);
        ImGui::SetNextItemWidth(-FLT_MIN);
    }

    float sliderRoom(const char* widest = "600 s") const { return ImGui::CalcTextSize(widest).x + 12 * scale_; }

    // ImGui's slider with its own drawing hidden: a slim bar, filled up to the thumb, and the value on
    // its right. The value is only drawn, so the slider is still the last item for the caller.
    // shown: drawn in place of the value. width: 0 = all there is. widest: the longest value there can be.
    void slider(const char* id, int* v, int min, int max, const char* format, ImGuiSliderFlags flags = 0, const char* shown = nullptr,
                float width = 0, const char* widest = "600 s") const {
        char text[32];
        const float room = sliderRoom(widest);
        const bool typing = ImGui::TempInputIsActive(ImGui::GetID(id));  // after a Ctrl+click
        if (!typing) {
            for (const ImGuiCol c : {ImGuiCol_FrameBg, ImGuiCol_FrameBgHovered, ImGuiCol_FrameBgActive, ImGuiCol_SliderGrab,
                                     ImGuiCol_SliderGrabActive, ImGuiCol_Border, ImGuiCol_Text})
                ImGui::PushStyleColor(c, IM_COL32_BLACK_TRANS);
        }
        ImGui::SetNextItemWidth(width > 0 ? std::max(1.f, width - room) : -room);
        ImGui::SliderInt(id, v, min, max, format, flags | ImGuiSliderFlags_AlwaysClamp);
        if (!typing) ImGui::PopStyleColor(7);

        const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        if (shown) snprintf(text, sizeof text, "%s", shown);
        else snprintf(text, sizeof text, format, *v);
        dl->AddText({b.x + room - ImGui::CalcTextSize(text).x, a.y + ImGui::GetStyle().FramePadding.y}, ImGui::GetColorU32(ImGuiCol_Text), text);
        if (ImGui::TempInputIsActive(ImGui::GetItemID())) return;

        // Where SliderBehavior() puts the grab, so that the thumb is under the mouse.
        const float inner = b.x - a.x - 4, grab = std::min(std::max(inner / float(max - min + 1), ImGui::GetStyle().GrabMinSize), inner);
        const float t = flags & ImGuiSliderFlags_Logarithmic ? std::log(float(*v) / float(min)) / std::log(float(max) / float(min))
                                                             : float(*v - min) / float(max - min);
        const float x = a.x + 2 + grab / 2 + (inner - grab) * std::clamp(t, 0.f, 1.f), y = (a.y + b.y) / 2, half = 3 * scale_;
        dl->AddRectFilled({a.x, y - half}, {b.x, y + half}, ImGui::GetColorU32(kPanelActive), half);
        dl->AddRectFilled({a.x, y - half}, {x, y + half}, ImGui::GetColorU32(kTaupe), half);
        const bool lit = ImGui::IsItemActive() || ImGui::IsItemHovered();
        dl->AddCircleFilled({x, y}, 6 * scale_, ImGui::GetColorU32(lit ? kText : kMauve));
    }

    // Whether the slider just drawn was double-clicked. Lets go of it, or it would follow the mouse again.
    static bool sliderReset() {
        if (!ImGui::IsItemActivated() || !ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) || ImGui::GetIO().KeyCtrl) return false;
        ImGui::ClearActiveID();
        return true;
    }

    // ImGui's checkbox with a smaller mark, as its own nearly touches the box.
    static bool checkbox(const char* text, bool* v) {
        ImGui::PushStyleColor(ImGuiCol_CheckMark, IM_COL32_BLACK_TRANS);
        const bool pressed = ImGui::Checkbox(text, v);
        ImGui::PopStyleColor();
        if (*v) {
            const ImVec2 p = ImGui::GetItemRectMin();
            const float box = ImGui::GetFrameHeight(), pad = std::floor(box * 0.28f);
            ImGui::RenderCheckMark(ImGui::GetWindowDrawList(), {p.x + pad, p.y + pad}, ImGui::GetColorU32(ImGuiCol_CheckMark), box - pad * 2);
        }
        return pressed;
    }

    using Options = std::vector<std::pair<std::wstring, std::string>>;  // value and name

    // Something else, typed into config.json by hand, shows as it is.
    static std::optional<std::wstring> choice(const char* id, const std::wstring& now, const Options& options) {
        std::optional<std::wstring> picked;
        const auto is = std::find_if(options.begin(), options.end(), [&](const auto& o) { return o.first == now; });
        if (ImGui::BeginCombo(id, (is == options.end() ? utf8(now) : is->second).c_str())) {
            for (const auto& [value, name] : options)
                if (listRow(name.c_str(), value == now) && value != now) picked = value;
            ImGui::EndCombo();
        }
        return picked;
    }

    // The usual values, and a box for any other. `zero` is the name of 0, if that means something.
    std::optional<double> number(const char* id, double now, std::vector<double> usual, const char* format, const char* zero = nullptr) {
        const auto text = [&](double v) {
            char buf[48];
            snprintf(buf, sizeof buf, format, v);
            return std::string(v == 0 && zero ? zero : buf);
        };
        std::optional<double> picked;
        if (ImGui::BeginCombo(id, text(now).c_str(), ImGuiComboFlags_HeightLarge)) {
            if (ImGui::IsWindowAppearing()) other_ = now;
            usual.push_back(now);
            std::sort(usual.begin(), usual.end());
            usual.erase(std::unique(usual.begin(), usual.end()), usual.end());
            for (const double v : usual)
                if (listRow(text(v).c_str(), v == now)) picked = v;
            ImGui::Separator();
            ImGui::SetNextItemWidth(90 * scale_);
            ImGui::InputDouble("##other", &other_, 0, 0, "%g");
            const bool enter = ImGui::IsItemDeactivated() &&
                               (ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false));
            ImGui::SameLine();
            if (ImGui::Button("Set") || enter) {
                picked = other_;
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndCombo();
        }
        return picked && *picked != now ? picked : std::nullopt;
    }

    // The name on the left, its controls on the right. framed: they start with a box or a button, not with text.
    template <class Draw>
    void section(const char* name, bool framed, Draw&& draw) const {
        if (framed) ImGui::AlignTextToFramePadding();
        heading(name);
        ImGui::SameLine(kSectionName * scale_);
        // Measured out of sight too, or the page would change its length while it scrolls.
        ImGui::BeginChild(name, {0, 0}, ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysAutoResize | ImGuiChildFlags_NavFlattened);
        draw();
        ImGui::EndChild();
    }

    // Two settings to a line, or one where it is narrow. Each starts with ImGui::TableNextColumn().
    template <class Draw>
    void pairs(const char* id, Draw&& draw) const {
        const int columns = ImGui::GetContentRegionAvail().x < 600 * scale_ ? 1 : 2;
        ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, {std::floor(12 * scale_), std::floor(ImGui::GetStyle().ItemSpacing.y / 2)});
        if (ImGui::BeginTable(id, columns, ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_NoPadOuterX | ImGuiTableFlags_NoSavedSettings)) {
            draw();
            ImGui::EndTable();
        }
        ImGui::PopStyleVar();
    }

    static constexpr float kSectionName = 150;  // the width of the names of the sections

    // A panel slightly lighter than the window. Controls on it are lighter still.
    template <class Draw>
    void card(const char* id, Draw&& draw) const {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, faded(kPanel, 130));
        ImGui::PushStyleColor(ImGuiCol_Border, kHairline);
        ImGui::BeginChild(id, {0, 0}, ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysAutoResize | ImGuiChildFlags_NavFlattened);
        ImGui::PopStyleColor(2);
        draw();
        ImGui::EndChild();
    }

    void drawSettings() {
        const float all = ImGui::GetContentRegionAvail().x, width = std::floor(std::min(all, 1040 * scale_));
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::floor((all - width) / 2));
        ImGui::BeginChild("form", {width, 0}, ImGuiChildFlags_AutoResizeY);
        if (!configProblem_.empty())
            warning("config.json can't be used, so nothing can be changed here: " + configProblem_ +
                    ". Fix it with \"Open config.json\" under Advanced, or delete the file.");
        if (!settingsProblem_.empty()) warning(settingsProblem_);
        ImGui::BeginDisabled(!configProblem_.empty());
        card("recorder card", [&] { section("Recorder", true, [&] { drawRecorderSection(); }); });
        card("length card", [&] { section("Replay length", true, [&] { drawLengthSection(); }); });
        card("sound card", [&] { section("PC sound", false, [&] { drawSoundSection(); }); });
        card("files card", [&] { section("Exports & files", true, [&] { drawFilesSection(); }); });
        ImGui::EndDisabled();
        card("advanced card", [&] { drawAdvanced(); });
        ImGui::EndChild();
    }

    // Closed whenever the window starts. It opens with a broken config.json too, for the button that opens the file.
    void drawAdvanced() {
        const ImVec2 at = ImGui::GetCursorScreenPos(), size{ImGui::GetContentRegionAvail().x, ImGui::GetTextLineHeight()};
        if (ImGui::InvisibleButton("advanced", size)) advanced_ = !advanced_;
        const bool hover = ImGui::IsItemHovered();
        if (hover) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        ImGui::RenderArrow(ImGui::GetWindowDrawList(), at, hover ? kText : kMauve, advanced_ ? ImGuiDir_Down : ImGuiDir_Right);
        ImGui::SetCursorScreenPos({at.x + ImGui::GetFontSize() + 6 * scale_, at.y});
        heading("Advanced");
        if (!advanced_) return;

        divider(6);
        ImGui::BeginDisabled(!configProblem_.empty());
        section("Video", true, [&] { drawVideoSection(); });
        divider(6);
        section("Volume", true, [&] { drawVolumeSection(); });
        divider(6);
        section("Games", true, [&] { drawGamesSection(); });
        ImGui::EndDisabled();
        divider(6);
        section("More", true, [&] { drawMoreSection(); });
    }

    void drawRecorderSection() {
        const RecorderState now = recorder_.value_or(RecorderState());
        pairs("recorder", [&] {
            ImGui::TableNextColumn();
            const ImVec2 at = ImGui::GetCursorScreenPos();
            const float dot = 4.5f * scale_, high = ImGui::GetFrameHeight(), inset = dot * 2 + 8 * scale_;
            const bool live = recorder_ && recorder_->phase == RecorderState::Buffering;
            if (live) ImGui::GetWindowDrawList()->AddCircleFilled({at.x + dot, at.y + high / 2}, dot, kRecording);
            else ImGui::GetWindowDrawList()->AddCircle({at.x + dot, at.y + high / 2}, dot, faded(kMauve, 150), 0, 1.5f * scale_);
            const std::string status = recorderStatus() + (now.path.empty() ? "" : "  \xC2\xB7  " + shortened(now.game, 40));
            const float room = ImGui::GetContentRegionAvail().x;
            const float text = recorder_ ? room : std::min(room, inset + ImGui::CalcTextSize(status.c_str()).x + 1);
            ImGui::Dummy({text, high});
            if (!now.path.empty()) ImGui::SetItemTooltip("%s", utf8(now.path).c_str());
            textLine(at.x + inset, at.y + ImGui::GetStyle().FramePadding.y, at.x + text, kText, status);
            if (!recorder_) {
                ImGui::SameLine();
                const bool starting = nowSec() < startingUntil_;
                ImGui::BeginDisabled(starting);
                if (primaryButton(starting ? "Starting\xE2\x80\xA6###start" : "Start recorder###start")) later_ = [this] { startRecorder(); };
                ImGui::EndDisabled();
            }

            ImGui::TableNextColumn();
            label("Save hotkey");
            const char* prompt = "Press the new keys, or Esc";
            const ImVec2 keys{ImGui::CalcTextSize(prompt).x + ImGui::GetStyle().FramePadding.x * 2, 0};  // the same for both
            if (listening_) {
                if (activeButton(prompt, keys)) listening_ = false;
            } else if (ImGui::Button((utf8(cfg_.hotkey) + "##hotkey").c_str(), keys)) {
                listening_ = true;
                hotkeyNote_.clear();
            }
            if (!hotkeyNote_.empty()) warning(hotkeyNote_);

            ImGui::TableNextColumn();
            bool start = cfg_.startWithWindows;
            if (checkbox("Start with Windows", &start)) startWithWindows(start);
            ImGui::SetItemTooltip("Minimized to the tray.");
            if (cfg_.startWithWindows && startupBlocked_)
                warning("Windows has this switched off. Turn Clips and Snips on under Startup apps in Task Manager.");
        });
    }

    void drawGamesSection() {
        const RecorderState now = recorder_.value_or(RecorderState());
        const bool active = !now.path.empty();
        pairs("record", [&] {
            ImGui::TableNextColumn();
            ImGui::BeginDisabled(!recorder_);
            label("Record");
            const std::string title = now.title.empty() ? utf8(fs::path(now.path).filename()) : shortened(now.title, 60);
            const std::string shown = !active ? "Automatic (games only)" : (now.manual ? "" : "Automatic: ") + title;
            if (ImGui::BeginCombo("##window", shown.c_str(), ImGuiComboFlags_HeightLarge)) {
                if (ImGui::IsWindowAppearing()) refreshWindows();
                if (listRow("Automatic (games only)", !now.manual) && now.manual) capture(nullptr);
                ImGui::Separator();
                for (size_t i = 0; i < windows_.size(); ++i) {
                    const Win& w = windows_[i];
                    ImGui::PushID(int(i));
                    const bool chosen = now.manual && w.hwnd == now.hwnd;
                    if (listRow((shortened(w.title, 50) + "  (" + shortened(w.exe, 30) + ")").c_str(), chosen) && !chosen) capture(w.hwnd);
                    ImGui::PopID();
                }
                ImGui::EndCombo();
            }
            ImGui::EndDisabled();
        });

        // With no game running, the last clip's app is the one to correct.
        const auto& last = storage_.last;
        const std::wstring path = active ? now.path : last ? last->exe : L"", game = active ? now.game : last ? last->game : L"";
        label(active ? "This game" : "Last clip's game");
        ImGui::BeginDisabled(path.empty());
        if (ImGui::Button("Rename / reassign\xE2\x80\xA6")) later_ = [this, path, game] { askRename(path, game); };
        if (!path.empty()) ImGui::SetItemTooltip("%s  (%s)", utf8(game).c_str(), utf8(fs::path(path).filename()).c_str());
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(path.empty() || cfg_.ignores(path));
        if (ImGui::Button("Ignore this app")) later_ = [this, path] { ignoreApp(path); };
        ImGui::EndDisabled();
        drawIgnored();

        pairs("switches", [&] {
            ImGui::TableNextColumn();
            bool pause = cfg_.pauseWhenMinimized;
            if (checkbox("Pause recording when game is minimized", &pause)) change([&](Config& c) { c.pauseWhenMinimized = pause; });
            ImGui::SetItemTooltip("A pause keeps the buffer, and clips skip the time in between.");
            ImGui::TableNextColumn();
            bool chime = cfg_.saveSound;
            if (checkbox("Play a sound when a clip is saved", &chime)) change([&](Config& c) { c.saveSound = chime; });
        });
    }

    void drawRename() {
        if (std::exchange(rename_.open, false)) ImGui::OpenPopup("rename");
        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos({vp->Pos.x + vp->Size.x / 2, vp->Pos.y + vp->Size.y / 2}, ImGuiCond_Always, {0.5f, 0.5f});
        ImGui::SetNextWindowSize({440 * scale_, 0});
        if (!ImGui::BeginPopupModal("rename", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove)) return;
        const Naming what = rename_.what;
        const size_t count = rename_.files.size();
        if (what == Naming::App) ImGui::TextWrapped("File clips from %s under this game, now and from now on:", utf8(fs::path(rename_.path).filename()).c_str());
        else if (what == Naming::Clip) ImGui::TextUnformatted("New name for this clip:");
        else if (what == Naming::Clips) ImGui::TextUnformatted(count == 1 ? "File this clip under:" : ("File these " + std::to_string(count) + " clips under:").c_str());
        else ImGui::TextWrapped("New name for %s, or another game to merge it with:", utf8(rename_.from).c_str());
        if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
        const float arrow = ImGui::GetFrameHeight(), gap = ImGui::GetStyle().ItemSpacing.x;
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - (rename_.games.empty() ? 0 : arrow + gap));
        const bool enter = ImGui::InputText("##name", rename_.name, sizeof rename_.name,
                                            ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll);
        if (!rename_.games.empty()) {
            ImGui::SameLine();
            if (ImGui::BeginCombo("##games", "", ImGuiComboFlags_NoPreview | ImGuiComboFlags_PopupAlignLeft)) {
                for (const auto& g : rename_.games)
                    if (listRow(utf8(g).c_str(), utf8(g) == rename_.name)) setRenameText(g);
                ImGui::EndCombo();
            }
        }
        if (what == Naming::App) {
            ImGui::BeginDisabled(!rename_.existing);
            ImGui::Checkbox(("Also move existing clips from this app (" + std::to_string(rename_.existing) + ")").c_str(), &rename_.move);
            ImGui::EndDisabled();
        } else if (what == Naming::Game && !rename_.apps.empty()) {
            const size_t apps = rename_.apps.size();
            const std::string from = apps == 1 ? shortened(fs::path(rename_.apps[0]).filename(), 30) : std::to_string(apps) + " apps";
            ImGui::Checkbox(("Also for new clips from " + from + "###follow").c_str(), &rename_.move);
            std::string all;
            for (const auto& a : rename_.apps) all += (all.empty() ? "" : "\n") + utf8(a);
            ImGui::SetItemTooltip("%s", all.c_str());
        }
        const std::wstring name = trimmed(rename_.name);
        ImGui::BeginDisabled(name.empty());
        const bool save = primaryButton("Save", {100 * scale_, 0});
        ImGui::EndDisabled();
        if ((save || enter) && !name.empty()) {
            later_ = [this, r = rename_, name] {
                if (r.what == Naming::App) rename(r.path, name, r.move);
                else if (r.what == Naming::Clip) renameClip(r.files[0], name);
                else if (r.what == Naming::Clips) reassign(r.files, name);
                else renameGame(r.from, name, r.move ? r.apps : std::vector<std::wstring>());
            };
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel", {100 * scale_, 0}) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }

    // Bits a second, as far as that is known: an automatic bitrate depends on the size of the game's picture.
    double videoRate() const {
        if (bitrate_ > 0) return bitrate_ * 1e6;
        const RecorderState now = recorder_.value_or(RecorderState());
        if (now.bufferSize && now.bufferKeep > 0) return double(now.bufferSize) / (now.bufferKeep + 3) * 8 / 1.4;  // as in ringSizeFor()
        // As the encoder picks it, for a game as large as the screen.
        const double pixels = double(GetSystemMetrics(SM_CXSCREEN)) * GetSystemMetrics(SM_CYSCREEN);
        return (cfg_.recordCodec == L"av1" ? kAv1Rate : 1) * 30e6 * std::pow(pixels / (1920.0 * 1080.0), 0.75) * cfg_.fps / 60.0;
    }

    void drawLengthSection() {
        label("Keep the last");
        if (!sliding_) seconds_ = cfg_.bufferSeconds;
        slider("##buffer", &seconds_, 5, 600, "%d s", ImGuiSliderFlags_Logarithmic);
        sliding_ = ImGui::IsItemActive();
        // Only once it is let go: each change starts the buffer over.
        if (ImGui::IsItemDeactivatedAfterEdit() && seconds_ != cfg_.bufferSeconds) change([&](Config& c) { c.bufferSeconds = seconds_; });

        if (!bitrateHeld_) bitrate_ = cfg_.bitrateMbps;
        const size_t limit = ringLimit();
        const double gb = double(limit) / (1 << 30), rate = videoRate();
        char text[128];
        try {
            const RingSize ring = ringSizeFor(int64_t(rate), seconds_, limit);
            const double size = double(ring.bytes);
            snprintf(text, sizeof text, size < (1 << 30) ? "About %.0f MB of RAM at %.0f Mbps, while a game is recorded." : "About %.1f GB of RAM at %.0f Mbps, while a game is recorded.",
                     size / (size < (1 << 30) ? 1 << 20 : 1 << 30), rate / 1e6);
            hint(text);
            if (ring.keep < seconds_) {
                snprintf(text, sizeof text, "Only %d s fit in %.1f GB at this bitrate. Lower it for longer clips.", ring.keep, gb);
                warning(text);
            }
        } catch (const std::exception&) {
            snprintf(text, sizeof text, "Not even 5 s fit in %.1f GB at this bitrate. Lower it.", gb);
            warning(text);
        }
        if (seconds_ > 300) {
            snprintf(text, sizeof text, "A long replay can reserve up to %.1f GB of RAM, which the game then can't use.", gb);
            hint(text);
        }
    }

    // How loud a track is, from -60 dB to full scale; nothing = not being recorded.
    void drawLevel(const std::optional<float>& level) {
        const ImVec2 a = ImGui::GetCursorScreenPos(), size{ImGui::GetContentRegionAvail().x, 6 * scale_};
        const ImVec2 b{a.x + size.x, a.y + size.y};
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(a, b, faded(kPanelActive, level ? 255 : 130), size.y / 2);
        const auto x = [&](float db) { return b.x - size.x * db / Player::kQuiet; };
        const auto part = [&](float from, float to, ImU32 colour) {
            if (level && *level > from) dl->AddRectFilled({x(from), a.y}, {x(std::min(*level, to)), b.y}, colour);
        };
        part(Player::kQuiet, -12, kTaupe);
        part(-12, -3, kMauve);
        part(-3, 0, kText);
        ImGui::Dummy(size);
        if (!level) ImGui::SetItemTooltip("Moves while a game is being recorded.");
    }

    // The slider and meter of track n: 0 = the PC's sound, 1 = the microphone.
    void drawVolume(int n, bool on, int Config::*setting) {
        ImGui::PushID(n);
        pairs("sound", [&] {
            ImGui::TableNextColumn();
            ImGui::BeginDisabled(!on);
            label(n ? "Mic volume" : "PC volume");
            int& value = recordVolume_[n];
            if (!volumeHeld_[n]) value = cfg_.*setting;
            slider("##volume", &value, 0, 200, "%d%%");
            volumeHeld_[n] = ImGui::IsItemActive();
            // Saved once it is let go, as each change writes config.json.
            if (ImGui::IsItemDeactivatedAfterEdit() && value != cfg_.*setting) change([&](Config& c) { c.*setting = value; });
            ImGui::EndDisabled();
            ImGui::TableNextColumn();
            if (on) {
                label(n ? "Mic level" : "PC level");
                ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (ImGui::GetFrameHeight() - 6 * scale_) / 2);
                drawLevel(meters_[size_t(n)]);
            }
        });
        ImGui::PopID();
    }

    // The four sources, and what is heard in clips with each.
    void drawSources() {
        struct Source {
            const wchar_t* value;
            const char* name;
            bool heard[3];
            const char* about;
        };
        static constexpr Source kSources[] = {
            {L"system", "System", {true, true, true}, "Everything you hear is recorded."},
            {L"game", "Game only", {true, false, false}, "Voice chat is left out too.\nOn older versions of Windows 10 this can be silent."},
            {L"game+discord", "Game + Discord", {true, true, false},
             "Discord gets its own track, with any stream you watch inside Discord.\nOn older versions of Windows 10 this can be silent."},
            {L"none", "None", {false, false, false}, "Clips have no PC sound."}};
        static constexpr const char* kHeads[] = {"Game", "Discord", "Browser and streams"};
        const float all = ImGui::GetContentRegionAvail().x, line = ImGui::GetTextLineHeight(), high = std::floor(line + 10 * scale_);
        const float middles[] = {all * 0.42f, all * 0.6f, all * 0.83f};
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 head = ImGui::GetCursorScreenPos();
        for (int i = 0; i < 3; ++i) dl->AddText({head.x + middles[i] - ImGui::CalcTextSize(kHeads[i]).x / 2, head.y}, kMauve, kHeads[i]);
        ImGui::Dummy({all, line});
        ImGui::PushStyleVarY(ImGuiStyleVar_ItemSpacing, std::floor(2 * scale_));
        for (const Source& s : kSources) {
            const bool on = cfg_.audio == s.value;
            const ImVec2 at = ImGui::GetCursorScreenPos();
            if (ImGui::InvisibleButton(s.name, {all, high}) && !on) change([&](Config& c) { c.audio = s.value; });
            const bool hover = ImGui::IsItemHovered();
            if (hover) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            ImGui::SetItemTooltip("%s", s.about);
            dl->AddRectFilled(at, {at.x + all, at.y + high}, on ? kBrown : hover ? kPanelHover : kPanel, 4 * scale_);
            const ImU32 colour = on ? IM_COL32_WHITE : kText;
            dl->AddText({at.x + 12 * scale_, at.y + (high - line) / 2}, colour, s.name);
            const float size = 12 * scale_, mid = at.y + high / 2;
            for (int i = 0; i < 3; ++i) {
                const float x = at.x + middles[i];
                if (s.heard[i]) ImGui::RenderCheckMark(dl, {x - size / 2, mid - size / 2}, colour, size);
                else dl->AddLine({x - 4 * scale_, mid}, {x + 4 * scale_, mid}, on ? IM_COL32_WHITE : faded(kMauve, 130), std::max(1.f, 1.5f * scale_));
            }
        }
        ImGui::PopStyleVar();
        ImGui::Spacing();
    }

    void drawSoundSection() {
        drawSources();
        bool mic = cfg_.microphone != L"none";
        if (mic) lastMic_ = cfg_.microphone;
        if (checkbox("Record my mic on its own track", &mic)) change([&](Config& c) { c.microphone = mic ? lastMic_ : L"none"; });
    }

    // The microphone's part only while it is recorded.
    void drawVolumeSection() {
        drawVolume(0, cfg_.audio != L"none", &Config::soundVolume);
        if (cfg_.microphone != L"none") {
            drawVolume(1, true, &Config::microphoneVolume);
            pairs("mic", [&] {
                ImGui::TableNextColumn();
                label("Microphone");
                Options mics{{L"default", "Windows default"}};
                for (const auto& m : mics_) mics.emplace_back(m, utf8(m));
                // The recorder takes any microphone whose name contains this one.
                const auto same = [&](const std::wstring& m) { return lower(m).find(lower(cfg_.microphone)) != std::wstring::npos; };
                if (cfg_.microphone != L"default" && std::find(mics_.begin(), mics_.end(), cfg_.microphone) == mics_.end())
                    mics.emplace_back(cfg_.microphone, utf8(cfg_.microphone) + (std::any_of(mics_.begin(), mics_.end(), same) ? "" : " (not connected)"));
                if (const auto v = choice("##mic", cfg_.microphone, mics)) change([&](Config& c) { c.microphone = *v; });
            });
        }
        hint("Volume changes apply within a second, to what is recorded from then on.");
    }

    void drawVideoSection() {
        pairs("video", [&] {
            ImGui::TableNextColumn();
            label("Resolution");
            // The recorder has no setting for this yet.
            ImGui::BeginDisabled();
            if (ImGui::BeginCombo("##resolution", "Same as game")) ImGui::EndCombo();
            ImGui::EndDisabled();
            ImGui::SetItemTooltip("Clips are always as large as the game's picture.\nOther sizes aren't available yet.");
            ImGui::TableNextColumn();
            ImGui::BeginDisabled(!cfg_.encoder.empty());  // a chosen encoder has its own codec
            label("Codec");
            if (const auto v = choice("##codec", cfg_.recordCodec, {{L"h264", "H.264"}, {L"av1", "AV1, if the GPU can"}}))
                change([&](Config& c) { c.recordCodec = *v; });
            ImGui::EndDisabled();
            ImGui::TableNextColumn();
            label("Bitrate");
            int mbps = int(std::lround(bitrate_));
            const int before = mbps;
            char shown[32] = "Automatic";
            if (bitrate_ > 0) snprintf(shown, sizeof shown, "%g Mbps", bitrate_);
            slider("##bitrate", &mbps, 0, std::max(120, before), "%d", 0, shown, 0, "Automatic");
            if (mbps != before) bitrate_ = mbps;
            bitrateHeld_ = ImGui::IsItemActive();
            // Once it is let go, as for the length above.
            if (ImGui::IsItemDeactivatedAfterEdit() && bitrate_ != cfg_.bitrateMbps) change([&](Config& c) { c.bitrateMbps = bitrate_; });
            ImGui::SetItemTooltip("All the way left: automatic, from the size of the game's picture.");
            ImGui::TableNextColumn();
            label("Frame rate");
            if (const auto v = number("##fps", cfg_.fps, {30, 60, 120}, "%g fps")) change([&](Config& c) { c.fps = int(std::clamp(*v, 0.0, 1e6)); });
            ImGui::TableNextColumn();
            label("Capture mode");
            if (const auto v = choice("##capture", cfg_.capture, {{L"auto", "Automatic"}, {L"wgc", "Window (WGC)"}, {L"dda", "Whole monitor (DDA)"}}))
                change([&](Config& c) { c.capture = *v; });
            ImGui::TableNextColumn();
            label("Encoder");
            if (const auto v = choice("##encoder", cfg_.encoder, {{L"", "Automatic"}, {L"libx264", "Processor (libx264)"}}))
                change([&](Config& c) { c.encoder = *v; });
        });
        hint("Changing these, the replay length or the sound sources while a game is being recorded starts its buffer over.");
    }

    void drawFilesSection() {
        label("Clips folder");
        const char* other = "Change\xE2\x80\xA6";
        const ImGuiStyle& style = ImGui::GetStyle();
        const float buttons = ImGui::CalcTextSize("Open").x + ImGui::CalcTextSize(other).x + style.FramePadding.x * 4 + style.ItemSpacing.x * 2;
        const ImVec2 p = ImGui::GetCursorScreenPos(), size{std::max(1.f, ImGui::GetContentRegionAvail().x - buttons), ImGui::GetFrameHeight()};
        ImGui::Dummy(size);
        ImGui::SetItemTooltip("%s", storage_.folder.c_str());
        textLine(p.x, p.y + style.FramePadding.y, p.x + size.x, kMauve, storage_.folder);
        ImGui::SameLine();
        // Dialogs wait until this frame is done.
        if (ImGui::Button("Open")) later_ = [f = wide(storage_.folder)] { ShellExecuteW(nullptr, L"open", f.c_str(), nullptr, nullptr, SW_SHOWNORMAL); };
        ImGui::SameLine();
        if (ImGui::Button(other)) later_ = [this] { pickFolder(); };
        ImGui::SetItemTooltip("For new clips only. Existing clips stay in the old folder and leave the library view.");
        if (!cfg_.clipFolder.empty()) {
            const fs::path wanted = (file_.path().parent_path() / cfg_.clipFolder).lexically_normal();
            if (utf8(wanted.native()) != storage_.folder) warning(utf8(wanted.native()) + " isn't available, so clips go here until it is.");
        }

        pairs("files", [&] {
            ImGui::TableNextColumn();
            label("Storage limit");
            if (const auto v = number("##limit", cfg_.storageLimitGB, {0, 10, 25, 50, 100, 250, 500}, "%g GB", "Off (never delete)"))
                later_ = [this, gb = *v] { setLimit(gb); };
            ImGui::SetItemTooltip("With a limit, the oldest unstarred clips are deleted to stay under it.\nExports and other files don't count.");
            const int64_t limit = cfg_.storageLimitBytes(), used = storage_.clips.total;
            if (limit > 0 && used > limit) warning("Over the limit by " + gigabytes(used - limit) + ".");
            ImGui::TableNextColumn();
            label("Recorded clips");
            ImGui::TextUnformatted((gigabytes(used) + "  \xC2\xB7  " + gigabytes(storage_.free) + " free").c_str());
            ImGui::SetItemTooltip("%s of it starred", gigabytes(storage_.clips.starred).c_str());

            ImGui::TableNextColumn();
            label("Discord size limit");
            if (const auto v = number("##exportLimit", cfg_.exportLimitMB, {10, 20, 50, 100}, "%g MB")) change([&](Config& c) { c.exportLimitMB = *v; });
            ImGui::TableNextColumn();
            bool copy = cfg_.copyAfterExport;
            if (checkbox("Copy Discord exports to clipboard", &copy)) change([&](Config& c) { c.copyAfterExport = copy; });
        });
    }

    void drawMoreSection() {
        ImGui::BeginDisabled(!configProblem_.empty());
        pairs("more", [&] {
            ImGui::TableNextColumn();
            label("Discord codec");
            if (const auto v = choice("##exportCodec", cfg_.exportCodec, {{L"h264", "H.264"}, {L"av1", "AV1"}})) change([&](Config& c) { c.exportCodec = *v; });
            ImGui::SetItemTooltip("AV1 is sharper at the same size, but some older phones and PCs can't play it.");
            if (!cfg_.clipFolder.empty()) {
                ImGui::TableNextColumn();
                label("Clips folder");
                if (ImGui::Button("Use default")) later_ = [this] { setFolder(L""); };
            }
        });
        hint("Only the 15 newest exports are kept.");
        ImGui::EndDisabled();
        // Works on a broken file too, which nothing else here can repair.
        if (ImGui::Button("Open config.json"))
            later_ = [f = L"\"" + file_.path().native() + L"\""] { ShellExecuteW(nullptr, L"open", L"notepad.exe", f.c_str(), nullptr, SW_SHOWNORMAL); };
    }

    void drawIgnored() {
        std::wstring stop;
        const float button = ImGui::CalcTextSize("Stop ignoring").x + ImGui::GetStyle().FramePadding.x * 2;
        const float right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - button;
        label("Ignored apps");
        const float left = ImGui::GetCursorPosX();
        if (ImGui::BeginCombo("##ignore", "Add an app\xE2\x80\xA6", ImGuiComboFlags_HeightLarge)) {
            if (ImGui::IsWindowAppearing()) refreshWindows();
            std::set<std::wstring> listed;
            for (const Win& w : windows_) {
                if (cfg_.ignores(w.path) || !listed.insert(lower(w.path)).second) continue;
                ImGui::PushID(utf8(w.path).c_str());
                if (listRow((shortened(w.exe, 30) + "  (" + shortened(w.title, 50) + ")").c_str(), false))
                    later_ = [this, path = w.path] { ignoreApp(path); };
                ImGui::PopID();
            }
            if (!listed.empty()) ImGui::Separator();
            if (listRow("Another program\xE2\x80\xA6", false)) later_ = [this] { pickIgnored(); };
            ImGui::EndCombo();
        }
        ImGui::SetItemTooltip("These are never recorded, unless you pick their window yourself.");
        for (const auto& a : cfg_.apps) {
            if (!a.ignore) continue;
            ImGui::PushID(utf8(a.exe).c_str());
            ImGui::SetCursorPosX(left);
            const ImVec2 p = ImGui::GetCursorScreenPos(), size{std::max(1.f, right - left - ImGui::GetStyle().ItemSpacing.x), ImGui::GetFrameHeight()};
            ImGui::Dummy(size);
            ImGui::SetItemTooltip("%s", utf8(a.exe).c_str());
            textLine(p.x, p.y + ImGui::GetStyle().FramePadding.y, p.x + size.x, kText, utf8(fs::path(a.exe).filename()));
            ImGui::SameLine(right);
            if (ImGui::Button("Stop ignoring")) stop = a.exe;
            ImGui::PopID();
        }
        if (!stop.empty()) change([&](Config& c) { c.removeRule(stop); });
    }

    HWND wnd_ = nullptr;
    com_ptr<ID3D11Device> dev_;
    com_ptr<ID3D11DeviceContext> ctx_;
    com_ptr<IDXGISwapChain1> swap_;
    com_ptr<ID3D11RenderTargetView> target_;
    SIZE back_{};
    float scale_ = 1;
    int busy_ = kSettle;  // frames still to draw
    bool fresh_ = false;  // the player's picture hasn't been drawn yet
    double drawnAt_ = 0;
    winrt::handle timer_{CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS)};
    bool inFrame_ = false, occluded_ = false;

    ConfigFile file_;
    Config cfg_;
    std::string configProblem_, settingsProblem_;  // the first: config.json is broken
    double configCheckAt_ = 0;
    std::function<void()> later_;  // for dialogs, which can't open in the middle of a frame
    struct {
        ClipLibrary::Usage clips;
        int64_t free = 0, total = 0;
        std::string folder;  // where new clips go
        std::optional<Clip> last;
    } storage_;
    std::vector<std::wstring> mics_;

    std::optional<RecorderState> recorder_;  // nothing = not running
    double startingUntil_ = 0;  // the start button waits this long for it
    std::wstring iconPath_;
    float iconScale_ = 0;
    com_ptr<ID3D11ShaderResourceView> largeIcon_;
    std::vector<Win> windows_;  // as of the last list that was opened
    struct {
        Naming what = Naming::App;
        std::wstring path;  // of the app
        std::vector<std::wstring> files, apps;  // the clips; the apps that belong to the game
        std::wstring from;  // the name so far
        std::vector<std::wstring> games;
        size_t existing = 0;
        NameText name = "";
        bool move = false, open = false;  // the first: the checkbox
    } rename_;
    bool titling_ = false, titleFocus_ = false;  // the clip's name is being typed in the editor's header
    NameText title_ = "";

    int seconds_ = 0;       // the buffer slider while it is held
    bool sliding_ = false;
    double bitrate_ = 0;    // likewise, 0 = automatic
    bool bitrateHeld_ = false;
    bool advanced_ = false;  // whether that part of the settings is open
    std::wstring lastMic_ = L"default";  // for when it is switched on again
    int recordVolume_[2] = {};  // likewise, of the PC's sound and the microphone
    bool volumeHeld_[2] = {};
    std::array<std::optional<float>, 2> meters_;  // dB; nothing = not being recorded
    double metersAt_ = 0;
    bool startupBlocked_ = false;
    double other_ = 0;      // the box in the open list of numbers
    bool listening_ = false, swallow_ = false;  // for a new hotkey
    std::string hotkeyNote_;

    ClipLibrary library_;
    HANDLE watch_ = INVALID_HANDLE_VALUE;
    double rescanAt_ = 0;
    std::vector<Item> items_;  // newest first
    std::set<std::string> groups_;
    std::string group_;  // empty = all
    bool starredOnly_ = false;
    bool railOpen_ = false, roomy_ = false;  // the editor's list of clips; the window is wide enough for it
    char search_[128] = "";
    int sort_ = Saved;
    bool rising_ = false, asList_ = false;
    bool hideExports_ = false;
    std::map<std::wstring, double> lengths_;  // seconds, by Item::key
    std::set<std::wstring> marked_;  // selected in the library, for all of them at once; selected_ is another matter
    std::vector<std::wstring> order_;  // the same clips, as they are to be joined
    std::wstring anchor_;            // where a Shift+click starts from
    struct Discard {
        std::vector<Item> clips;
        bool skipped = false;  // one more was selected, but it is being exported
        bool open = false;
    } discard_;
    ImFont* titleFont_ = nullptr;  // semibold; null = the usual one
    std::unique_ptr<Thumbnails> thumbs_;

    Tab tab_ = Tab::Library;
    std::wstring selected_;  // the clip in the editor
    std::unique_ptr<PictureView> picture_;
    std::unique_ptr<Player> player_;
    std::unique_ptr<Filmstrip> strip_;  // there whenever the player is
    double in_ = 0, out_ = 0;
    int solo_ = -1;              // the track that is alone; -1 = none
    std::vector<bool> soloWas_;  // which tracks were muted before that
    float volume_ = 1;  // of the preview, kept from clip to clip
    bool silent_ = false;
    double viewFrom_ = 0, viewLength_ = 1, followed_ = 0, panAt_ = 0;  // the part of the clip on the timeline
    int dragging_ = 0;  // 1 = playhead, 2 = start, 3 = end
    bool resume_ = false, pressedInside_ = false;  // the second: the last press on the timeline was inside the bracket
    double draggedTo_ = -1, grabbed_ = 0;  // grabbed_: where the mouse has taken a handle, before limits
    float grabX_ = 0;
    std::string problem_, note_;

    bool separate_ = false, exporting_ = false;
    std::thread exportThread_;
    std::atomic<bool> exportDone_{false};
    std::atomic<float> progress_{0};
    std::atomic<bool> cancel_{false};
    Preset preset_ = Preset::Original, exportingAs_ = Preset::Original;  // the second: the export that runs or ran last
    bool compress_ = false, customAv1_ = false;  // of the custom export
    double customLimitMB_ = 50;
    bool av1_;                                                           // these two are the settings, for Discord
    int64_t limitBytes_;
    TrimResult result_;        // these two belong to the export until exportDone_
    std::string exportError_;
    fs::path exportFrom_;      // the full path of the clip being exported
    fs::path exportTo_;
    // The result in the right panel, for the open clip only: the file or why there is none, and what a button there said.
    fs::path exported_;
    std::string exportFailed_, exportSaid_;
};

int runBrowser(HINSTANCE inst, int show, const wchar_t* folder) {
    const winrt::handle once(CreateMutexW(nullptr, TRUE, L"Local\\ClipperBrowserRunning"));
    bool first = GetLastError() != ERROR_ALREADY_EXISTS;
    // A window that isn't visible is still opening, or closing: then this one takes over as soon as it is gone.
    for (int i = 0; !first && i < 50; ++i) {
        if (const HWND h = FindWindowW(kClass, nullptr); h && IsWindowVisible(h)) break;
        const DWORD r = WaitForSingleObject(once.get(), 100);
        first = r == WAIT_OBJECT_0 || r == WAIT_ABANDONED;
    }
    if (!first) {
        if (const HWND h = FindWindowW(kClass, nullptr)) {
            // Async, because one that hangs would take this process with it.
            if (!IsWindowVisible(h)) ShowWindowAsync(h, SW_SHOW);
            if (IsIconic(h)) ShowWindowAsync(h, SW_RESTORE);
            SetForegroundWindow(h);
        }
        return 0;
    }
    av_log_set_level(AV_LOG_QUIET);
    std::wstring error;
    try {
        winrt::init_apartment(winrt::apartment_type::single_threaded);
        wchar_t exe[MAX_PATH * 4];
        exe[std::min(GetModuleFileNameW(nullptr, exe, DWORD(std::size(exe))), DWORD(std::size(exe) - 1))] = 0;
        ConfigFile file(fs::path(exe).parent_path() / L"config.json");
        Config cfg;
        std::string problem;
        try {
            cfg = file.load();
        } catch (const std::exception& e) {
            problem = e.what();
        }
        Browser b(inst, show, *folder ? fs::absolute(folder) : fs::path(), std::move(file), std::move(cfg), std::move(problem));
        b.run();
        return 0;
    } catch (const winrt::hresult_error& e) {
        error = e.message();
    } catch (const std::exception& e) {
        error = wide(e.what());
    }
    MessageBoxW(nullptr, error.c_str(), kAppName, MB_ICONERROR);
    return 1;
}

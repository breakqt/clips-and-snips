#include "browser_ui.h"
#include "app_icon.h"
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

// The theme; PLAN.md has the contrast of each pair. Brown is for fills only, never text.
static constexpr ImU32 kWindow = IM_COL32(0x25, 0x21, 0x2c, 255), kPanel = IM_COL32(0x33, 0x2e, 0x3c, 255),
                       kPanelHover = IM_COL32(0x43, 0x3d, 0x50, 255), kPanelActive = IM_COL32(0x52, 0x4a, 0x60, 255),
                       kText = IM_COL32(0xd8, 0xd4, 0xf2, 255), kMauve = IM_COL32(0xc4, 0xb2, 0xbc, 255),
                       kTaupe = IM_COL32(0xa2, 0x95, 0x87, 255), kBrown = IM_COL32(0x84, 0x6c, 0x5b, 255),
                       // Darker, as white text on a lighter brown would be hard to read.
                       kBrownHover = IM_COL32(0x77, 0x5f, 0x50, 255), kBrownActive = IM_COL32(0x6a, 0x54, 0x47, 255);
static constexpr ImU32 kProblem = IM_COL32(240, 138, 138, 255), kStar = IM_COL32(255, 200, 60, 255),
                       kStarBadge = IM_COL32(0xd2, 0xb0, 0x6a, 255);
// Over what the trim leaves out. Darker than the timeline's rows, so that it also shows where they are empty.
static constexpr ImU32 kShade = IM_COL32(0x14, 0x11, 0x19, 255);

static ImU32 faded(ImU32 colour, int alpha) {
    return (colour & ~IM_COL32_A_MASK) | (ImU32(alpha) << IM_COL32_A_SHIFT);
}

static constexpr char kHeld[] = "Can't delete while exporting";

// A selected or primary button: brown with white text.
static bool brownButton(const char* label, ImVec2 size = {0, 0}) {
    ImGui::PushStyleColor(ImGuiCol_Button, kBrown);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, kBrownHover);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, kBrownActive);
    ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32_WHITE);
    const bool pressed = ImGui::Button(label, size);
    ImGui::PopStyleColor(4);
    return pressed;
}

enum class Tab { Library, Editor, Settings };

// A .mp4 in the clip folder. Only indexed ones can have a star: nothing else
// is ever deleted, so there is nothing to protect.
struct Item {
    std::wstring file, key;  // key also changes when the file does
    std::string name, group, info, day;  // the last: as in localTime()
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

static std::string localTime(fs::file_time_type time) {
    const auto ticks = uint64_t(time.time_since_epoch().count());  // the same as a FILETIME's
    const FILETIME f{DWORD(ticks), DWORD(ticks >> 32)};
    SYSTEMTIME utc, t;
    if (!FileTimeToSystemTime(&f, &utc) || !SystemTimeToTzSpecificLocalTime(nullptr, &utc, &t)) return "";
    char buf[32];
    snprintf(buf, sizeof buf, "%04d-%02d-%02d %02d:%02d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute);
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
            const bool metering = !hidden && tab_ == Tab::Settings && recorder_ && recorder_->phase == RecorderState::Buffering;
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
        s.FramePadding = {10, 6};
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
        set({ImGuiCol_PopupBg, ImGuiCol_FrameBg, ImGuiCol_CheckboxSelectedBg, ImGuiCol_Button}, kPanel);
        set({ImGuiCol_FrameBgHovered, ImGuiCol_ButtonHovered, ImGuiCol_HeaderHovered}, kPanelHover);
        set({ImGuiCol_FrameBgActive, ImGuiCol_ButtonActive, ImGuiCol_HeaderActive}, kPanelActive);
        set({ImGuiCol_Text, ImGuiCol_CheckMark, ImGuiCol_SliderGrabActive, ImGuiCol_NavCursor}, kText);
        set({ImGuiCol_TextDisabled, ImGuiCol_Border, ImGuiCol_ScrollbarGrabActive}, kMauve);
        set({ImGuiCol_SliderGrab, ImGuiCol_ScrollbarGrab, ImGuiCol_ScrollbarGrabHovered}, kTaupe);
        set({ImGuiCol_Header, ImGuiCol_PlotHistogram}, kBrown);
        set({ImGuiCol_ScrollbarBg}, IM_COL32_BLACK_TRANS);
        set({ImGuiCol_TextSelectedBg}, kPanelActive);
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

    // Two sizes, as one scaled down would look rough.
    void loadIcon() {
        const std::wstring path = recorder_ ? recorder_->path : L"";
        if (path == iconPath_ && scale_ == iconScale_) return;
        iconPath_ = path;
        iconScale_ = scale_;
        smallIcon_ = iconImage(dev_.get(), path, int(18 * scale_));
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
        if (io.WantTextInput || io.KeyCtrl || io.KeyAlt || !player_ || tab_ != Tab::Editor) return;
        if (ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup)) return;  // Escape and the like are for that
        const auto hit = [](ImGuiKey k, bool repeat = false) { return ImGui::IsKeyPressed(k, repeat); };
        const auto [from, to] = player_->shownFrame();
        if (hit(ImGuiKey_Space)) playPause();
        if (hit(ImGuiKey_LeftArrow, true)) jump(from - 1);
        if (hit(ImGuiKey_RightArrow, true)) jump(from + 1);
        if (hit(ImGuiKey_Comma, true)) step(from - 0.002);
        if (hit(ImGuiKey_Period, true)) step(to + 0.002);
        if (hit(ImGuiKey_Home)) jump(in_);
        if (hit(ImGuiKey_End)) jump(lastKept());
        if (hit(ImGuiKey_S)) toggleStar(selected_);
        if (hit(ImGuiKey_Escape) && (marked_.empty() || !binOpen_)) close();  // else the list unmarks its clips
    }

    enum class Preset { Original, Discord, YouTube };  // copied as it is, under the size limit, at least 1440p

    // An unused name in the folder for exports.
    fs::path exportPath(Preset preset) const {
        const std::wstring suffix = preset == Preset::Original  ? L"trim"
                                    : preset == Preset::YouTube ? L"YouTube"
                                                                : wide(limitText()) + (av1_ ? L" AV1" : L"");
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
            exportThread_ = std::thread([this, job, preset, av1 = av1_, limit = limitBytes_, h = wnd_] {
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

    std::string limitText() const {
        char buf[32];
        snprintf(buf, sizeof buf, "%gMB", double(limitBytes_) / 1e6);
        return buf;
    }

    // How large an export would be as the trim stands now, and what it does to the clip. The second is for the tooltip.
    using Forecast = std::pair<std::string, std::string>;

    static constexpr char kOutput[] = "Output: ";

    // What the trim keeps: from, to and how long that is.
    std::string trimLabel() const {
        char length[32];
        snprintf(length, sizeof length, " \xC2\xB7 %.1fs", std::max(0.0, out_ - in_));
        return clock(in_) + " \xE2\x86\x92 " + clock(out_) + length;
    }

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

    Forecast discordForecast() const {
        const SIZE s = player_->size();
        const auto p = planSized(s.cx, s.cy, player_->frameRate(), player_->videoRate(in_, out_), out_ - in_, limitBytes_, av1_);
        char buf[64];
        if (!p) {
            snprintf(buf, sizeof buf, "Too long for %g MB \xC2\xB7 trim it first", double(limitBytes_) / 1e6);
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
        text += "~" + megabytes(std::min(bytes, limitBytes_));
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
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + std::max(0.f, room - height));
        ImGui::TextUnformatted(trimLabel().c_str());
        ImGui::SetItemTooltip("What the trim keeps: start, end and length.");
        ImGui::TextWrapped("%s", forecast.first.c_str());
        if (!forecast.second.empty()) ImGui::SetItemTooltip("%s", forecast.second.c_str());
    }

    // ---- drawing

    void draw() {
        finishExport();
        keys();
        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(vp->Pos);
        ImGui::SetNextWindowSize(vp->Size);
        ImGui::Begin("main", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                          ImGuiWindowFlags_NoBringToFrontOnFocus);
        drawTabs(vp);
        if (tab_ == Tab::Library) {
            ImGui::BeginChild("library");
            drawClips();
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

    void drawTabs(const ImGuiViewport* vp) {
        const float pad = 8 * scale_, height = ImGui::GetFrameHeight() + pad * 2;
        ImGui::GetWindowDrawList()->AddRectFilled(vp->Pos, {vp->Pos.x + vp->Size.x, vp->Pos.y + height}, kPanel);
        ImGui::SetCursorPosY(pad);
        const ImVec2 size{100 * scale_, 0};
        const auto tab = [&](const char* name, Tab t) {
            if (tab_ == t) brownButton(name, size);
            else if (ImGui::Button(name, size)) show(t);
        };
        tab("Library", Tab::Library);
        ImGui::SameLine();
        tab("Editor", Tab::Editor);
        ImGui::SameLine();
        tab("Settings", Tab::Settings);
        ImGui::SameLine();
        drawPill(vp->Pos.x + vp->Size.x - ImGui::GetStyle().WindowPadding.x);
        ImGui::SetCursorPosY(height + pad);
    }

    // What the recorder is doing, up to the right edge of the tab bar.
    std::string recorderStatus() const {
        if (!recorder_) return "Recorder not running";
        switch (recorder_->phase) {
        case RecorderState::Starting: return "Starting";
        case RecorderState::Buffering: return "Buffering";
        case RecorderState::Stopping: return "Stopping";
        case RecorderState::Interrupted: return "Interrupted";
        case RecorderState::Paused: return "Paused, game minimized";
        default: return "Waiting for a game";
        }
    }

    void drawPill(float right) {
        const std::string status = recorderStatus(), game = recorder_ ? shortened(recorder_->game, 40) : "";
        const float h = ImGui::GetFrameHeight(), pad = 12 * scale_, dot = 5 * scale_, gap = 8 * scale_, icon = float(int(18 * scale_));
        const bool image = smallIcon_ && !game.empty();
        const ImVec2 from = ImGui::GetCursorScreenPos();
        const float statusWidth = ImGui::CalcTextSize(status.c_str()).x;
        const float fixed = pad * 2 + dot * 2 + gap + statusWidth + (image ? gap + icon : 0) + (game.empty() ? 0 : gap);
        const float gameWidth = std::clamp(right - from.x - fixed, 0.f, ImGui::CalcTextSize(game.c_str()).x);
        const ImVec2 size{fixed + gameWidth, h}, at{right - size.x, from.y};
        ImGui::SetCursorScreenPos(at);
        if (ImGui::InvisibleButton("recorder", size)) show(Tab::Settings);
        const bool hover = ImGui::IsItemHovered();
        if (hover) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 end{at.x + size.x, at.y + h};
        dl->AddRectFilled(at, end, hover ? kPanelHover : kWindow, h / 2);
        dl->AddRect(at, end, kMauve, h / 2);
        // Filled only while there is something to save.
        const bool live = recorder_ && recorder_->phase == RecorderState::Buffering;
        const ImVec2 mid{at.x + pad + dot, at.y + h / 2};
        if (live) dl->AddCircleFilled(mid, dot, kText);
        else dl->AddCircle(mid, dot, kMauve, 0, 1.5f * scale_);
        const float y = at.y + (h - ImGui::GetTextLineHeight()) / 2;
        float x = mid.x + dot + gap;
        dl->AddText({x, y}, live ? kText : kMauve, status.c_str());
        x += statusWidth + gap;
        if (image) {
            const float top = std::floor(at.y + (h - icon) / 2);
            x = std::floor(x);
            dl->AddImage(ImTextureRef(ImTextureID(smallIcon_.get())), {x, top}, {x + icon, top + icon});
            x += icon + gap;
        }
        if (!game.empty()) {
            dl->PushClipRect({x, at.y}, {end.x - pad / 2, end.y}, true);
            dl->AddText({x, y}, kText, game.c_str());
            dl->PopClipRect();
        }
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

    enum Sort { Newest, Oldest, Largest, Name };
    static void sortCombo(int& sort, int choices) {
        static constexpr const char* kSorts[] = {"Newest", "Oldest", "Largest", "Name"};
        if (!ImGui::BeginCombo("##sort", kSorts[sort])) return;
        for (int i = 0; i < choices; ++i)
            if (listRow(kSorts[i], i == sort)) sort = i;
        ImGui::EndCombo();
    }

    // What the search and the filters leave, in this order.
    std::vector<const Item*> found(int sort) const {
        const std::wstring find = lower(wide(search_));
        std::vector<const Item*> list;
        for (const auto& i : items_)
            if (listed(i) && (find.empty() || lower(wide(i.name + "\n" + i.group)).find(find) != std::wstring::npos)) list.push_back(&i);
        if (sort == Oldest) std::reverse(list.begin(), list.end());
        if (sort == Largest) std::stable_sort(list.begin(), list.end(), [](auto* a, auto* b) { return a->bytes > b->bytes; });
        if (sort == Name) std::stable_sort(list.begin(), list.end(), [](auto* a, auto* b) { return a->name < b->name; });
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

    void drawMarkBar(const std::vector<const Item*>& list) {
        const Marks m = marks();
        ImGui::AlignTextToFramePadding();
        ImGui::Text("%d selected  \xC2\xB7  %s", int(marked_.size()), megabytes(m.bytes).c_str());
        ImGui::SameLine();
        ImGui::BeginDisabled(!m.indexed);
        if (ImGui::Button(m.unstar() ? "Remove stars###star" : "Star###star")) starMarked();
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button("Delete")) askDiscardMarked();
        ImGui::SetItemTooltip("Move to the Recycle Bin");
        ImGui::SameLine();
        if (ImGui::Button("Select all")) markAll(list);
        ImGui::SameLine();
        if (ImGui::Button("Clear")) marked_.clear();
    }

    void drawClips() {
        ImGui::SetNextItemWidth(200 * scale_);
        ImGui::InputTextWithHint("##search", "Search clips", search_, sizeof search_);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(200 * scale_);
        gameCombo();
        ImGui::SameLine();
        if (marked_.empty()) {
            ImGui::SetNextItemWidth(110 * scale_);
            sortCombo(gridSort_, 3);
            ImGui::SameLine();
            ImGui::Checkbox("Starred only", &starredOnly_);
            ImGui::SameLine();
            if (ImGui::Checkbox("Hide exports", &hideExports_) && hideExports_ && group_ == "Exports") group_.clear();
        }
        auto list = found(gridSort_);
        if (hideExports_) std::erase_if(list, [](const Item* i) { return i->exported; });
        const bool marking = !marked_.empty();
        keepMarks(list);
        markKeys(list);
        // In place of the filters, as a small window has no room for both.
        if (marking) drawMarkBar(list);
        // The open clip's export can fail while the library shows.
        if (const std::string& problem = problem_.empty() ? exportFailed_ : problem_; !problem.empty()) {
            ImGui::TextColored(ImColor(kProblem), "%s", problem.c_str());
            ImGui::SetItemTooltip("%s", problem.c_str());
        }

        if (list.empty()) {
            ImGui::TextDisabled(items_.empty() ? "No clips yet." : "No clips match.");
            return;
        }
        ImGui::BeginChild("grid");
        const float gap = ImGui::GetStyle().ItemSpacing.x, all = ImGui::GetContentRegionAvail().x;
        const int columns = std::max(1, int((all + gap) / (230 * scale_ + gap)));
        const float w = std::floor((all - gap * float(columns - 1)) / float(columns)), h = std::floor(w * 9 / 16);
        const float line = ImGui::GetTextLineHeight();
        const ImVec2 cell{w, h + line * 2 + 8 * scale_};
        const float below = cell.y + ImGui::GetStyle().ItemSpacing.y;

        std::wstring opened, starred, boxed;
        std::vector<std::pair<std::wstring, fs::path>> want;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        const bool dated = gridSort_ != Largest;  // by size, nearly every clip would get a date of its own
        std::string day;
        float y = origin.y;
        int col = 0;
        for (const Item* item : list) {
            const Item& i = *item;
            if (dated && i.day != day) {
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
            ImGui::SetCursorScreenPos(at);
            ImGui::SetNextItemAllowOverlap();
            if (ImGui::InvisibleButton("open", cell)) opened = i.file;
            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            // Also while the mouse is over an icon, so that they all stay.
            const bool hover = ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) &&
                               ImGui::IsMouseHoveringRect(at, {at.x + cell.x, at.y + cell.y});
            if (hover && ImGui::IsMouseReleased(ImGuiMouseButton_Right)) ImGui::OpenPopup("menu");
            drawCell(i, at, w, h, line, hover || ImGui::IsPopupOpen("menu"), want);
            const float s = 30 * scale_;
            if (markBox(at, s, marked_.contains(i.file), hover)) boxed = i.file;
            const auto icon = [&](const char* id, float x, const char* tip, auto&& paint) {
                ImGui::SetCursorScreenPos({x, at.y});
                const bool pressed = ImGui::InvisibleButton(id, {s, s});
                ImGui::SetItemTooltip("%s", tip);
                const ImVec2 c{x + s / 2, at.y + s / 2};
                if (hover) dl->AddCircleFilled(c, 13 * scale_, IM_COL32(0, 0, 0, 110));  // or they are lost on a bright picture
                paint(c, ImGui::IsItemHovered());
                return pressed;
            };
            static constexpr ImU32 kIcon = IM_COL32(255, 255, 255, 220);
            if (i.indexed && icon("star", at.x + w - s, i.starred ? "Remove star" : "Star: never deleted by the storage limit", [&](ImVec2 c, bool on) {
                    if (i.starred || hover) star(dl, c, 9 * scale_, i.starred || on ? kStar : kIcon, i.starred);
                }))
                starred = i.file;
            const bool held = beingExported(i.file);
            if (icon("delete", at.x + w - s * (i.indexed ? 2 : 1), held ? kHeld : "Move to the Recycle Bin", [&](ImVec2 c, bool on) {
                    if (hover) drawIcon(dl, Icon::Bin, c, 6.5f * scale_, held ? faded(kIcon, 90) : on ? kProblem : kIcon);
                }) && !held)
                discard_ = {.clips = {i}, .open = true};
            drawCardMenu(i);
            ImGui::PopID();
        }
        ImGui::SetCursorScreenPos({origin.x, y});
        ImGui::Dummy(cell);  // all of it can be scrolled to, also what wasn't drawn
        ImGui::EndChild();
        thumbs_->want(std::move(want));
        if (!starred.empty()) toggleStar(starred);
        else if (!boxed.empty()) mark(list, boxed, true);
        else if (!opened.empty() && mark(list, opened, false)) return;
        else if (!opened.empty() && opened == selected_) show(Tab::Editor);
        else if (!opened.empty()) open(opened);
    }

    // The right-click menu of a card. On a selected one, it is about all that are selected.
    void drawCardMenu(const Item& i) {
        if (!ImGui::BeginPopup("menu")) return;
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) ImGui::CloseCurrentPopup();
        std::vector<std::wstring> files;
        for (const auto& x : items_)
            if (x.indexed && (marked_.contains(i.file) ? marked_.contains(x.file) : x.file == i.file)) files.push_back(x.file);
        const std::wstring game = wide(i.group);
        if (ImGui::MenuItem("Rename clip\xE2\x80\xA6"))
            later_ = [this, file = i.file] { askRename(Naming::Clip, {file}, fs::path(file).stem()); };
        // Other files, like exports, aren't filed under a game.
        const std::string which = files.size() > 1 ? "Reassign " + std::to_string(files.size()) + " clips" : "Reassign to another game";
        if (ImGui::MenuItem((which + "\xE2\x80\xA6###reassign").c_str(), nullptr, false, !files.empty()))
            later_ = [this, files, game] { askRename(Naming::Clips, files, game); };
        if (ImGui::MenuItem(("Rename or merge " + shortened(game, 40) + "\xE2\x80\xA6###game").c_str(), nullptr, false, i.indexed))
            later_ = [this, game] { askRename(Naming::Game, {}, game); };
        ImGui::EndPopup();
    }

    void drawCell(const Item& i, ImVec2 at, float w, float h, float line, bool hover,
                  std::vector<std::pair<std::wstring, fs::path>>& want) {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const float round = 5 * scale_;
        const ImVec2 end{at.x + w, at.y + h};
        const Thumbnail* t = thumbs_->find(i.key);
        dl->AddRectFilled(at, end, kPanel, round);
        if (t && t->image) {
            dl->AddImageRounded(ImTextureRef(ImTextureID(t->image.get())), at, end, {0, 0}, {1, 1}, IM_COL32_WHITE, round);
            const std::string len = clock(t->seconds, false);
            const ImVec2 s = ImGui::CalcTextSize(len.c_str());
            const ImVec2 p{end.x - s.x - 8 * scale_, end.y - s.y - 5 * scale_};
            dl->AddRectFilled({p.x - 5 * scale_, p.y - 1 * scale_}, {p.x + s.x + 5 * scale_, p.y + s.y + 1 * scale_},
                              IM_COL32(0, 0, 0, 180), 3 * scale_);
            dl->AddText(p, IM_COL32_WHITE, len.c_str());
        } else if (t) {
            dl->AddText({at.x + 10 * scale_, at.y + 32 * scale_}, kMauve, "Can't be read");  // below the box
        } else {
            want.emplace_back(i.key, library_.root() / i.file);
        }
        const bool on = marked_.contains(i.file);
        if (on) dl->AddRectFilled(at, end, faded(kBrown, 90), round);
        if (on || i.file == selected_ || hover)
            dl->AddRect(at, end, i.file == selected_ ? kText : on ? kBrown : faded(kMauve, 150), round, 2 * scale_);
        dl->PushClipRect(at, {end.x, end.y + line * 2 + 8 * scale_}, true);
        dl->AddText({at.x + 2 * scale_, end.y + 4 * scale_}, kText, i.name.c_str());
        dl->AddText({at.x + 2 * scale_, end.y + 4 * scale_ + line}, kMauve, (i.group + "  \xC2\xB7  " + i.info).c_str());
        dl->PopClipRect();
    }

    // ---- drawing the editor

    enum class Icon { Play, Pause, Back, Forward, First, Last, Sound, Silent, Star, Bin, Sidebar, Cross };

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
        case Icon::First: bar(-1, -0.7f); left(-0.5f, 0.9f); break;
        case Icon::Last: right(0.5f, -0.9f); bar(0.7f, 1); break;
        case Icon::Sound:
        case Icon::Silent:
            dl->AddRectFilled(at(-1, -0.4f), at(-0.5f, 0.4f), colour);
            dl->AddQuadFilled(at(-0.5f, -0.4f), at(0, -0.95f), at(0, 0.95f), at(-0.5f, 0.4f), colour);
            if (icon == Icon::Sound) {
                dl->PathArcTo(at(0.1f, 0), r * 0.75f, -0.9f, 0.9f);
                dl->PathStroke(colour, thin);
            } else {
                dl->AddLine(at(0.3f, -0.4f), at(1, 0.4f), colour, thin);
                dl->AddLine(at(0.3f, 0.4f), at(1, -0.4f), colour, thin);
            }
            break;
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
        case Icon::Cross:
            dl->AddLine(at(-0.8f, -0.8f), at(0.8f, 0.8f), colour, thin);
            dl->AddLine(at(-0.8f, 0.8f), at(0.8f, -0.8f), colour, thin);
            break;
        }
    }

    // on: brown, like other selected buttons.
    bool iconButton(const char* id, Icon icon, const char* tip, bool on = false) const {
        const float h = ImGui::GetFrameHeight();
        const ImVec2 size{std::floor(h * 1.3f), h};
        const bool pressed = on ? brownButton(id, size) : ImGui::Button(id, size);
        ImGui::SetItemTooltip("%s", tip);
        const ImVec2 a = ImGui::GetItemRectMin();
        drawIcon(ImGui::GetWindowDrawList(), icon, {a.x + size.x / 2, a.y + size.y / 2}, h * 0.22f,
                 on ? IM_COL32_WHITE : ImGui::GetColorU32(ImGuiCol_Text));
        return pressed;
    }

    // Flat, told apart by its background alone. Ends with ImGui::EndChild().
    static void panel(const char* id, ImVec2 size, ImGuiWindowFlags flags = 0) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, kPanel);
        ImGui::BeginChild(id, size, ImGuiChildFlags_AlwaysUseWindowPadding, flags);
        ImGui::PopStyleColor();
    }

    // A faint line between two parts of a panel, with room around it.
    void divider() const {
        const float room = std::floor(6 * scale_);
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const float width = ImGui::GetContentRegionAvail().x, y = at.y + room;
        ImGui::GetWindowDrawList()->AddLine({at.x, y}, {at.x + width, y}, faded(kMauve, 45));
        ImGui::Dummy({width, room * 2});
    }

    static void heading(const char* text) {
        ImGui::PushStyleColor(ImGuiCol_Text, kMauve);
        ImGui::TextUnformatted(text);
        ImGui::PopStyleColor();
    }

    void drawEditor() {
        // As tight and with the same softer border on controls as Settings.
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {std::floor(8 * scale_), std::floor(6 * scale_)});
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {std::floor(10 * scale_), std::floor(8 * scale_)});
        ImGui::PushStyleVarY(ImGuiStyleVar_FramePadding, std::floor(4 * scale_));
        ImGui::PushStyleColor(ImGuiCol_Border, faded(kMauve, 153));
        const ImVec2 all = ImGui::GetContentRegionAvail(), gap = ImGui::GetStyle().ItemSpacing;
        const float top = std::floor(std::max(200 * scale_, all.y - timelineHeight() - gap.y));
        const float bin = std::floor(std::clamp(all.x * 0.22f, 210 * scale_, 320 * scale_));
        const float studio = std::floor(std::clamp(all.x * 0.25f, 260 * scale_, 340 * scale_));
        const bool binShows = binOpen_ || selected_.empty();  // without a clip there is nothing else to do here
        if (binShows) {
            panel("bin", {bin, top});
            drawBin();
            ImGui::EndChild();
            ImGui::SameLine();
        }
        const ImGuiWindowFlags still = ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;
        panel("preview", {all.x - studio - gap.x - (binShows ? bin + gap.x : 0), top}, still);
        drawPreview(binShows);
        ImGui::EndChild();
        ImGui::SameLine();
        panel("studio", {studio, top});
        drawStudio();
        ImGui::EndChild();
        panel("timeline", {0, timelineHeight()}, still);
        if (player_) drawTimeline();
        else ImGui::TextDisabled("The timeline of the clip you pick shows here.");
        ImGui::EndChild();
        ImGui::PopStyleColor();
        ImGui::PopStyleVar(3);
    }

    // ---- the clip bin

    void drawBin() {
        const float gap = ImGui::GetStyle().ItemSpacing.x, all = ImGui::GetContentRegionAvail().x;
        ImGui::SetNextItemWidth(all - (gap + std::floor(ImGui::GetFrameHeight() * 1.3f)) * 2);
        ImGui::InputTextWithHint("##search", "Search clips", search_, sizeof search_);
        ImGui::SameLine();
        if (iconButton("##starred", Icon::Star, starredOnly_ ? "Show all clips" : "Show only starred clips", starredOnly_)) starredOnly_ = !starredOnly_;
        ImGui::SameLine();
        ImGui::BeginDisabled(selected_.empty());
        if (iconButton("##hide", Icon::Sidebar, "Hide the clip list")) binOpen_ = false;
        ImGui::EndDisabled();
        if (marked_.empty()) {
            const float half = std::floor((all - gap) / 2);
            ImGui::SetNextItemWidth(half);
            gameCombo();
            ImGui::SameLine();
            ImGui::SetNextItemWidth(all - gap - half);
            sortCombo(sort_, 4);
        } else {
            // In the same place, so that the list doesn't move under the mouse.
            const Marks m = marks();
            const float left = ImGui::GetCursorPosX(), icon = std::floor(ImGui::GetFrameHeight() * 1.3f);
            ImGui::AlignTextToFramePadding();
            ImGui::Text("%d selected", int(marked_.size()));
            ImGui::SetItemTooltip("%s", megabytes(m.bytes).c_str());
            ImGui::SameLine(left + all - icon * 3 - gap * 2);
            ImGui::BeginDisabled(!m.indexed);
            if (iconButton("##starmarked", Icon::Star, m.unstar() ? "Remove the stars" : "Star: never deleted by the storage limit")) starMarked();
            ImGui::EndDisabled();
            ImGui::SameLine();
            if (iconButton("##deletemarked", Icon::Bin, "Move to the Recycle Bin (Delete)")) askDiscardMarked();
            ImGui::SameLine();
            if (iconButton("##unmark", Icon::Cross, "Clear the selection (Esc)")) marked_.clear();
        }

        const auto list = found(sort_);
        keepMarks(list);
        markKeys(list);
        if (list.empty()) {
            ImGui::TextDisabled(items_.empty() ? "No clips yet." : "No clips match.");
            return;
        }

        ImGui::BeginChild("list");
        const float line = ImGui::GetTextLineHeight(), pad = 6 * scale_, s = 26 * scale_;
        const ImVec2 row{ImGui::GetContentRegionAvail().x, std::floor(std::max(line * 2 + pad * 2, s * 2 + 4 * scale_))};
        std::wstring opened, starred, boxed;
        std::vector<std::pair<std::wstring, fs::path>> want;
        ImGuiListClipper clip;
        clip.Begin(int(list.size()), row.y + ImGui::GetStyle().ItemSpacing.y);
        while (clip.Step())
            for (int n = clip.DisplayStart; n < clip.DisplayEnd; ++n) {
                const Item& i = *list[size_t(n)];
                ImGui::PushID(utf8(i.file).c_str());
                const ImVec2 at = ImGui::GetCursorScreenPos();
                ImGui::SetNextItemAllowOverlap();
                if (ImGui::InvisibleButton("open", row)) opened = i.file;
                if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                ImGui::SetItemTooltip("%s\n%s%s", i.name.c_str(), i.info.c_str(), i.starred ? "  \xC2\xB7  Starred" : "");
                // Also while the mouse is over an icon or holds it down, or the icon would go before it is let go.
                const bool hover = ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) &&
                                   ImGui::IsMouseHoveringRect(at, {at.x + row.x, at.y + row.y});
                const bool icons = hover || i.file == selected_;
                const ImVec2 picture = drawBinRow(i, at, row, line, pad, icons ? s : 0, hover, want);
                const float box = 22 * scale_;
                if (markBox({picture.x, picture.y - box}, box, marked_.contains(i.file), hover)) boxed = i.file;
                const auto icon = [&](const char* id, float y, const char* tip, auto&& paint) {
                    ImGui::SetCursorScreenPos({at.x + row.x - s - 2 * scale_, y});
                    const bool pressed = ImGui::InvisibleButton(id, {s, s});
                    ImGui::SetItemTooltip("%s", tip);
                    paint(ImVec2{at.x + row.x - s / 2 - 2 * scale_, y + s / 2}, ImGui::IsItemHovered());
                    return pressed;
                };
                ImDrawList* dl = ImGui::GetWindowDrawList();
                if (icons && i.indexed && icon("star", at.y + 2 * scale_, i.starred ? "Remove star" : "Star: never deleted by the storage limit",
                                      [&](ImVec2 c, bool on) { star(dl, c, 8 * scale_, i.starred || on ? kStar : kMauve, i.starred); }))
                    starred = i.file;
                const bool held = beingExported(i.file);
                if (icons && icon("delete", at.y + row.y - s - 2 * scale_, held ? kHeld : "Move to the Recycle Bin",
                         [&](ImVec2 c, bool on) { drawIcon(dl, Icon::Bin, c, 6 * scale_, held ? faded(kMauve, 90) : on ? kProblem : kMauve); }) && !held)
                    discard_ = {.clips = {i}, .open = true};
                // Leave the cursor where the row alone would have.
                ImGui::SetCursorScreenPos(at);
                ImGui::Dummy(row);
                ImGui::PopID();
            }
        ImGui::EndChild();
        thumbs_->want(std::move(want));
        if (!starred.empty()) toggleStar(starred);
        else if (!boxed.empty()) mark(list, boxed, true);
        else if (!opened.empty() && !mark(list, opened, false) && opened != selected_) open(opened);
    }

    // Returns the bottom left corner of the picture.
    ImVec2 drawBinRow(const Item& i, ImVec2 at, ImVec2 row, float line, float pad, float icons, bool hover,
                    std::vector<std::pair<std::wstring, fs::path>>& want) {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const float round = 4 * scale_, h = row.y - pad * 2, w = std::floor(std::min(h * 16 / 9, row.x * 0.36f));
        const ImVec2 end{at.x + row.x, at.y + row.y};
        const bool editing = i.file == selected_;
        if (editing || hover) dl->AddRectFilled(at, end, editing ? kPanelActive : kPanelHover, round);
        if (marked_.contains(i.file)) dl->AddRectFilled(at, end, faded(kBrown, 90), round);

        const float ph = std::floor(w * 9 / 16);
        const ImVec2 p{at.x + pad, std::floor(at.y + (row.y - ph) / 2)}, q{p.x + w, p.y + ph};
        const Thumbnail* t = thumbs_->find(i.key);
        dl->AddRectFilled(p, q, kWindow);
        if (t && t->image) dl->AddImage(ImTextureRef(ImTextureID(t->image.get())), p, q);
        else if (!t) want.emplace_back(i.key, library_.root() / i.file);

        // Clips are named after their game, which the second line has; the rest is what tells them apart.
        // A file name can't have all that a game's name can, so "Hades: II" starts one as "Hades - II".
        std::string title = i.name;
        for (const std::string& game : {i.group, utf8(ClipLibrary::folderName(wide(i.group)))})
            if (title.size() > game.size() + 1 && title.starts_with(game + " ")) {
                title.erase(0, game.size() + 1);
                break;
            }
        const float x = q.x + 8 * scale_, y = std::floor(at.y + (row.y - line * 2) / 2), right = end.x - icons - 4 * scale_;
        const auto text = [&](float top, ImU32 colour, const std::string& s) {
            ImGui::PushStyleColor(ImGuiCol_Text, colour);
            ImGui::RenderTextEllipsis(dl, {x, top}, {right, top + line}, right, s.c_str(), s.c_str() + s.size(), nullptr);
            ImGui::PopStyleColor();
        };
        text(y, kText, title);
        const std::string length = !t ? "" : t->image ? clock(t->seconds, false) + "  \xC2\xB7  " : "Can't be read  \xC2\xB7  ";
        text(y + line, kMauve, length + i.group);

        if (i.starred) {
            // On the picture's corner, where it takes no room from the title.
            const ImVec2 c{p.x + 8 * scale_, p.y + 8 * scale_};
            dl->AddCircleFilled(c, 7.5f * scale_, faded(kWindow, 200));
            star(dl, c, 5.5f * scale_, kStarBadge, true);
        }
        return {p.x, q.y};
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
        const bool confirm = brownButton("Delete", size) || ImGui::IsKeyPressed(ImGuiKey_Enter, false) ||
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

    void drawPreview(bool binShows) {
        if (selected_.empty()) {
            ImGui::TextDisabled("Pick a clip on the left to edit it.");
            drawMessage();
            return;
        }
        const auto item = std::find_if(items_.begin(), items_.end(), [&](const Item& i) { return i.file == selected_; });
        const ImGuiStyle& style = ImGui::GetStyle();
        const float right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
        const float closeWidth = ImGui::CalcTextSize("Close").x + style.FramePadding.x * 2;
        if (!binShows) {
            if (iconButton("##show", Icon::Sidebar, "Show the clip list")) binOpen_ = true;
            ImGui::SameLine();
            // In place of the one on the clip's row.
            const bool known = item != items_.end() && item->indexed, starred = known && item->starred;
            ImGui::BeginDisabled(!known);
            if (iconButton("##star", Icon::Star, starred ? "Remove star (S)" : "Star: never deleted by the storage limit (S)", starred))
                later_ = [this] { toggleStar(selected_); };
            ImGui::EndDisabled();
            ImGui::SameLine();
        }
        drawTitle(std::max(1.f, ImGui::GetContentRegionAvail().x - closeWidth - style.ItemSpacing.x));
        ImGui::SameLine(right - closeWidth);
        if (ImGui::Button("Close")) later_ = [this] { close(); };
        if (!player_) return drawMessage();

        const SIZE s = player_->size();
        char buf[128];
        snprintf(buf, sizeof buf, "%ldx%ld  \xC2\xB7  %d fps  \xC2\xB7  %s", s.cx, s.cy, player_->frameRate(), codecName().c_str());
        ImGui::TextDisabled("%s", (buf + (item == items_.end() ? "" : "  \xC2\xB7  " + localTime(item->time))).c_str());

        // Everything below the picture has a fixed height; the picture gets the rest.
        const bool sound = !player_->tracks().empty();
        const float below = ImGui::GetFrameHeightWithSpacing() * 2 + kScrubBar * scale_ + style.ItemSpacing.y;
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

        if (iconButton("##first", Icon::First, "To the start of the trim (Home)")) jump(in_);
        ImGui::SameLine();
        const auto [from, to] = player_->shownFrame();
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
        if (iconButton("##last", Icon::Last, "To the end of the trim (End)")) jump(lastKept());
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        // In a small window the length makes way for the volume.
        const bool tight = sound && right < 540 * scale_;
        ImGui::TextUnformatted((clock(shownTime()) + (tight ? "" : " / " + clock(player_->duration()))).c_str());
        if (sound) {
            // Never moves as the time gets wider or narrower.
            ImGui::SameLine(std::max(right - 240 * scale_, (tight ? 275 : 335) * scale_));
            if (iconButton("##mute", silent_ ? Icon::Silent : Icon::Sound, silent_ ? "Unmute the preview" : "Mute the preview")) {
                silent_ = !silent_;
                player_->setVolume(silent_ ? 0 : volume_);
            }
            ImGui::SameLine();
            int percent = int(std::lround(volume_ * 100));
            const int before = percent;
            slider("##volume", &percent, 0, 100, "%d%%");
            if (sliderReset()) percent = 100;
            ImGui::SetItemTooltip("Preview volume only. Exports aren't affected.");
            if (percent != before) {
                volume_ = float(percent) / 100;
                silent_ = false;
                player_->setVolume(volume_);
            }
        }
        drawExportStatus();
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
        dl->AddRectFilled({x0, top}, {x1, bottom}, kWindow, half);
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
        dl->AddRectFilled({left, high}, {left + width, low}, kWindow, 4 * scale_);
        dl->AddText(ImGui::GetFont(), size, {left + pad, high + 1 * scale_}, kText, text.c_str());
    }

    // A slim meter of what plays on a track, in the theme's colours; faint while nothing does.
    void drawMeter(size_t track) {
        const ImVec2 a = ImGui::GetCursorScreenPos(), size{ImGui::GetContentRegionAvail().x, 4 * scale_};
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const bool heard = player_->playing() && !silent_ && volume_ > 0 && !player_->tracks()[track].muted;
        dl->AddRectFilled(a, {a.x + size.x, a.y + size.y}, faded(kWindow, heard ? 255 : 110), size.y / 2);
        if (heard) {
            const float level = player_->level(track, shownTime());
            const auto x = [&](float db) { return a.x + size.x * (1 - db / Player::kQuiet); };
            const auto part = [&](float from, float to, ImU32 colour) {
                if (level > from) dl->AddRectFilled({x(from), a.y}, {x(std::min(level, to)), a.y + size.y}, colour);
            };
            part(Player::kQuiet, -12, kBrown);
            part(-12, -3, kMauve);
            part(-3, 0, kText);
        }
        ImGui::Dummy(size);
    }

    // The export that runs, or a message. How the open clip's export went shows in the right panel.
    void drawExportStatus() {
        if (exporting_) {
            const float cancelWidth = ImGui::CalcTextSize("Cancel").x + ImGui::GetStyle().FramePadding.x * 2 + ImGui::GetStyle().ItemSpacing.x;
            ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32_WHITE);  // it runs over the brown
            ImGui::ProgressBar(progress_, {-cancelWidth, 0});
            ImGui::PopStyleColor();
            ImGui::SameLine();
            if (ImGui::Button("Cancel")) cancel_ = true;
        } else {
            drawMessage();
        }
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

    void drawStudio() {
        if (!player_) return ImGui::TextDisabled("Sound and export");
        const int unmuted = drawTracks();
        divider();
        drawExport(unmuted);
    }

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

    // Mute and solo beside a track's name on the timeline, up to `right`.
    void drawTrackToggles(size_t track, float right, float top, float height) {
        const float size = std::floor(std::min(20 * scale_, height)), y = std::floor(top + (height - size) / 2);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const auto toggle = [&](const char* id, float x, bool on, const char* tip, auto&& paint) {
            ImGui::SetCursorScreenPos({x, y});
            const bool pressed = ImGui::InvisibleButton(id, {size, size});
            ImGui::SetItemTooltip("%s", tip);
            const bool hover = ImGui::IsItemHovered();
            if (on || hover) dl->AddRectFilled({x, y}, {x + size, y + size}, on ? hover ? kBrownHover : kBrown : kPanelHover, 3 * scale_);
            paint(ImVec2{x + size / 2, y + size / 2}, on ? IM_COL32_WHITE : hover ? kText : kMauve);
            return pressed;
        };
        ImGui::PushID(int(track));
        const bool muted = player_->tracks()[track].muted, single = player_->tracks().size() < 2;
        const float solo = right - size, mute = single ? solo : solo - size - std::floor(2 * scale_);
        if (toggle("mute", mute, muted, muted ? "Unmute, in the preview and the export" : "Mute, in the preview and the export",
                   [&](ImVec2 c, ImU32 colour) { drawIcon(dl, muted ? Icon::Silent : Icon::Sound, c, size * 0.3f, colour); }))
            setMuted(track, !muted);
        if (!single && toggle("solo", solo, solo_ == int(track), solo_ == int(track) ? "End solo" : "Solo: mute all other tracks, in the preview and the export",
                              [&](ImVec2 c, ImU32 colour) {
                                  const float font = size * 0.8f;
                                  const ImVec2 s = ImGui::GetFont()->CalcTextSizeA(font, FLT_MAX, 0, "S");
                                  dl->AddText(ImGui::GetFont(), font, {c.x - s.x / 2, c.y - s.y / 2}, colour, "S");
                              }))
            toggleSolo(track);
        ImGui::PopID();
    }

    // Returns how many tracks aren't muted.
    int drawTracks() {
        heading("Audio tracks");
        if (player_->tracks().empty()) ImGui::TextDisabled("No sound in this clip");
        int unmuted = 0;
        for (size_t i = 0; i < player_->tracks().size(); ++i) {
            auto& k = player_->tracks()[i];
            ImGui::PushID(int(i));
            bool on = !k.muted;
            if (checkbox(shortened(wide(k.title), 14).c_str(), &on)) setMuted(i, !on);
            ImGui::SetItemTooltip("%s", k.title.c_str());
            unmuted += on;
            ImGui::BeginDisabled(!on);
            ImGui::SameLine(std::floor(std::max(ImGui::GetWindowWidth() * 0.48f, 150 * scale_)));
            int percent = int(std::lround(k.volume * 100));
            const int before = percent;
            slider("##volume", &percent, 0, 200, "%d%%");
            if (sliderReset()) percent = 100;
            if (percent != before) k.volume = float(percent) / 100;
            ImGui::EndDisabled();
            ImGui::SetItemTooltip("For the preview and the export. At 100%% the sound isn't touched.");
            drawMeter(i);
            ImGui::PopID();
        }
        return unmuted;
    }

    void drawExport(int unmuted) {
        const float all = ImGui::GetContentRegionAvail().x;
        heading("Export & sharing");

        if (ImGui::RadioButton("Original", preset_ == Preset::Original)) preset_ = Preset::Original;
        ImGui::SetItemTooltip("Lossless: the video is copied as it is.");
        char discord[64];
        snprintf(discord, sizeof discord, "Discord (%g MB \xC2\xB7 %s)###discord", double(limitBytes_) / 1e6, av1_ ? "AV1" : "H.264");
        if (ImGui::RadioButton(discord, preset_ == Preset::Discord)) preset_ = Preset::Discord;
        ImGui::SetItemTooltip("Under %g MB, in %s. Both can be changed in Settings.", double(limitBytes_) / 1e6, av1_ ? "AV1" : "H.264");
        if (ImGui::RadioButton("YouTube (1440p)", preset_ == Preset::YouTube)) preset_ = Preset::YouTube;
        ImGui::SetItemTooltip("Scaled up to 1440p if the clip is smaller,\nso YouTube gives it a better codec.");
        if (preset_ == Preset::Original) {
            ImGui::BeginDisabled(unmuted < 2);
            checkbox("Keep separate tracks", &separate_);
            ImGui::EndDisabled();
            ImGui::SetItemTooltip("Off: one track with everything that isn't muted.\n"
                                  "On: the same, followed by each track on its own\nas it was recorded, for editing.");
        }

        drawForecast(preset_ == Preset::Original  ? losslessForecast(unmuted)
                     : preset_ == Preset::Discord ? discordForecast()
                                                  : youTubeForecast());
        ImGui::BeginDisabled(exporting_);
        if (brownButton("Export", {all, std::floor(ImGui::GetFrameHeight() * 1.2f)})) startExport(preset_);
        if (ImGui::Button("Save as\xE2\x80\xA6", {all, 0})) later_ = [this] { saveAs(preset_); };
        ImGui::EndDisabled();
        drawResult();
    }

    // ---- the timeline

    float waveHeight() const {
        const size_t n = player_ ? player_->tracks().size() : 2;
        return std::floor((n <= 2 ? 28 : std::max(14.f, 56.f / float(n))) * scale_);
    }

    // The ruler, the filmstrip and a row for each track.
    float rowsHeight() const {
        const size_t n = player_ ? player_->tracks().size() : 2;
        return std::floor(18 * scale_) + std::floor(46 * scale_) + float(n) * (std::floor(3 * scale_) + waveHeight());
    }

    float timelineHeight() const {
        const ImGuiStyle& s = ImGui::GetStyle();
        return rowsHeight() + 8 * scale_ + ImGui::GetFrameHeight() + s.ItemSpacing.y * 2 + s.WindowPadding.y * 2 + 2 * scale_;
    }

    double shortestView() const { return std::min(player_->duration(), 1.0); }

    // Shows `length` seconds, with t at that part of the width.
    void setView(double length, double t, double part) {
        const double all = player_->duration();
        viewLength_ = std::max(std::clamp(length, shortestView(), all), 0.001);
        viewFrom_ = std::clamp(t - part * viewLength_, 0.0, std::max(0.0, all - viewLength_));
    }

    void drawTimeline() {
        const float w = ImGui::GetContentRegionAvail().x, names = std::floor(142 * scale_), h = rowsHeight();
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
        const float toggles = std::floor(46 * scale_);  // room for a track's mute and solo
        const auto name = [&](const char* text, float top, float height, ImU32 colour) {
            dl->PushClipRect({at.x, top}, {at.x + names - toggles, top + height}, true);
            dl->AddText({at.x, top + (height - ImGui::GetTextLineHeight()) / 2}, colour, text);
            dl->PopClipRect();
        };
        name("Video", film, waves - film, kMauve);
        dl->PushClipRect({x0, at.y}, {x1, bottom}, true);
        drawRuler(x0, span, at.y, film);
        dl->AddRectFilled({x0, film}, {x1, waves}, kWindow);
        drawFilm(x0, span, film, waves);
        player_->updatePeaks();
        float top = waves + gap;
        for (const auto& t : player_->tracks()) {
            dl->AddRectFilled({x0, top}, {x1, top + wave}, t.muted ? faded(kWindow, 110) : kWindow);
            drawWave(t, x0, span, top, wave);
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
        // Mauve, as brown is hard to see on a dark picture.
        const ImU32 bracket = dragging_ > 1 || (!dragging_ && over) ? kText : kMauve;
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
        for (size_t i = 0; i < player_->tracks().size(); ++i) {
            const auto& t = player_->tracks()[i];
            name(t.title.c_str(), top, wave, t.muted ? faded(kMauve, 110) : kMauve);
            drawTrackToggles(i, at.x + names - std::floor(2 * scale_), top, wave);
            top += wave + gap;
        }

        drawViewBar(x0, span, bottom + ImGui::GetStyle().ItemSpacing.y);
        ImGui::SetCursorScreenPos({at.x, bottom + 8 * scale_ + ImGui::GetStyle().ItemSpacing.y * 2});
        drawTimelineControls();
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

    void drawWave(const Player::Track& t, float x0, float span, float top, float height) const {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImU32 colour = t.muted ? faded(kTaupe, 60) : kMauve;
        const float mid = top + height / 2, volume = t.volume;
        const double each = viewLength_ / span * Player::kPeakRate;  // peaks per pixel
        for (int px = 0; px < int(span); ++px) {
            const double from = viewFrom_ * Player::kPeakRate + px * each;
            const size_t a = size_t(from), b = std::min(t.peaks.size(), std::max(a + 1, size_t(from + each)));
            if (a >= b) break;
            // The root, so that quiet parts can be seen too.
            const float loud = std::sqrt(std::min(1.f, float(*std::max_element(t.peaks.begin() + ptrdiff_t(a), t.peaks.begin() + ptrdiff_t(b))) / 255 * volume));
            const float half = std::max(0.5f, loud * (height / 2 - 1));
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
        dl->AddRectFilled({x0, top}, {x0 + span, top + height}, kWindow, height / 2);
        dl->AddRectFilled({a, top}, {b, top + height}, ImGui::IsItemActive() || ImGui::IsItemHovered() ? kMauve : kTaupe, height / 2);
    }

    void drawTimelineControls() {
        const float right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(ImColor(kTaupe), " ? ");
        ImGui::SetItemTooltip("Space: play or pause\n"
                              "Left / Right: one second\n"
                              ", / . : one frame\n"
                              "Home / End: go to the start or end\n"
                              "S: star the clip\n"
                              "Esc: close the clip\n"
                              "Shift while dragging a handle: slower\n"
                              "Double-click inside the trim: reset it\n"
                              "Double-click a volume or the zoom: reset it\n"
                              "Wheel on the timeline: zoom\n"
                              "Shift+wheel: move along");
        ImGui::SameLine();
        ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(), right - 300 * scale_));
        const double most = std::log(player_->duration() / shortestView());
        ImGui::BeginDisabled(!(most > 0));
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Zoom");
        ImGui::SameLine();
        int percent = most > 0 ? int(std::lround(std::log(player_->duration() / viewLength_) / most * 100)) : 0;
        const int before = percent;
        // The slider's own percentage would mean nothing beside this, so it can't be typed.
        const double zoom = player_->duration() / viewLength_;
        char shown[32] = "Fit";
        if (viewLength_ < player_->duration()) snprintf(shown, sizeof shown, zoom < 99.95 ? "%.1fx" : "%.0fx", zoom);
        slider("##zoom", &percent, 0, 100, "%d%%", ImGuiSliderFlags_NoInput, shown);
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
        ImGui::PushStyleColor(ImGuiCol_Text, kTaupe);
        ImGui::TextWrapped("%s", text);
        ImGui::PopStyleColor();
    }

    static void warning(const std::string& text) {
        ImGui::PushStyleColor(ImGuiCol_Text, kProblem);
        ImGui::TextWrapped("%s", text.c_str());
        ImGui::PopStyleColor();
    }

    // The next control fills the rest of the line.
    void label(const char* text) const {
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(text);
        ImGui::SameLine(140 * scale_);
        ImGui::SetNextItemWidth(-FLT_MIN);
    }

    static void card(const char* title, float width) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, kPanel);
        ImGui::BeginChild(title, {width, 0}, ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding);
        ImGui::PopStyleColor();
        ImGui::PushStyleColor(ImGuiCol_Text, kMauve);
        ImGui::TextUnformatted(title);
        ImGui::PopStyleColor();
    }

    // ImGui's slider with its own drawing hidden: a slim bar, filled up to the thumb, and the value on
    // its right. The value is only drawn, so the slider is still the last item for the caller.
    // shown: drawn in place of the value.
    void slider(const char* id, int* v, int min, int max, const char* format, ImGuiSliderFlags flags = 0, const char* shown = nullptr) const {
        char text[32];
        const float room = ImGui::CalcTextSize("600 s").x + 12 * scale_;
        const bool typing = ImGui::TempInputIsActive(ImGui::GetID(id));  // after a Ctrl+click
        if (!typing) {
            for (const ImGuiCol c : {ImGuiCol_FrameBg, ImGuiCol_FrameBgHovered, ImGuiCol_FrameBgActive, ImGuiCol_SliderGrab,
                                     ImGuiCol_SliderGrabActive, ImGuiCol_Border, ImGuiCol_Text})
                ImGui::PushStyleColor(c, IM_COL32_BLACK_TRANS);
        }
        ImGui::SetNextItemWidth(-room);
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
        dl->AddRectFilled({a.x, y - half}, {b.x, y + half}, ImGui::GetColorU32(kWindow), half);
        dl->AddRectFilled({a.x, y - half}, {x, y + half}, ImGui::GetColorU32(kBrown), half);
        dl->AddRect({a.x, y - half}, {b.x, y + half}, ImGui::GetColorU32(ImGuiCol_Border), half);
        const bool lit = ImGui::IsItemActive() || ImGui::IsItemHovered();
        dl->AddCircleFilled({x, y}, 7 * scale_, ImGui::GetColorU32(lit ? kText : kMauve));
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

    void drawSettings() {
        if (!configProblem_.empty())
            warning("config.json can't be used, so nothing can be changed here: " + configProblem_ +
                    ". Fix it with the button at the bottom, or delete the file.");
        if (!settingsProblem_.empty()) warning(settingsProblem_);
        // Tighter rows than elsewhere, as this tab is the tallest. The softer border is still 3.4 on panels.
        ImGui::PushStyleVarY(ImGuiStyleVar_ItemSpacing, std::floor(6 * scale_));
        ImGui::PushStyleVarY(ImGuiStyleVar_FramePadding, std::floor(4 * scale_));
        ImGui::PushStyleColor(ImGuiCol_Border, faded(kMauve, 153));
        ImGui::BeginDisabled(!configProblem_.empty());
        const float gap = ImGui::GetStyle().ItemSpacing.x, all = ImGui::GetContentRegionAvail().x;
        const bool two = all >= 760 * scale_;
        const float width = two ? std::floor((all - gap) / 2) : all;
        ImGui::BeginGroup();
        drawRecorderCard(width);
        drawRecordingCard(width);
        drawSoundCard(width);
        ImGui::EndGroup();
        if (two) ImGui::SameLine();
        ImGui::BeginGroup();
        drawGeneralCard(width);
        drawSavingCard(width);
        drawStorageCard(width);
        drawIgnoredCard(width);
        drawExportCard(width);
        ImGui::EndDisabled();
        // Works on a broken file too, which nothing above can repair.
        if (ImGui::Button("Edit config.json"))
            later_ = [f = L"\"" + file_.path().native() + L"\""] { ShellExecuteW(nullptr, L"open", L"notepad.exe", f.c_str(), nullptr, SW_SHOWNORMAL); };
        ImGui::EndGroup();
        ImGui::PopStyleColor();
        ImGui::PopStyleVar(2);
    }

    void drawRecorderCard(float width) {
        card("Now recording", width);
        const RecorderState now = recorder_.value_or(RecorderState());
        const bool active = !now.path.empty();
        if (active) {
            const float icon = float(int(40 * scale_));
            if (largeIcon_) {
                ImGui::Image(ImTextureRef(ImTextureID(largeIcon_.get())), {icon, icon});
                ImGui::SameLine();
            }
            ImGui::BeginGroup();
            ImGui::TextUnformatted(utf8(now.game).c_str());
            ImGui::TextDisabled("%s", (recorderStatus() + "  \xC2\xB7  " + utf8(fs::path(now.path).filename())).c_str());
            ImGui::EndGroup();
            ImGui::SetItemTooltip("%s", utf8(now.path).c_str());
        } else {
            ImGui::TextUnformatted(recorderStatus().c_str());
            if (recorder_) {
                hint("A game is picked up a few seconds after it comes to the front.");
            } else {
                const bool starting = nowSec() < startingUntil_;
                ImGui::BeginDisabled(starting);
                if (brownButton(starting ? "Starting\xE2\x80\xA6###start" : "Start recorder###start")) later_ = [this] { startRecorder(); };
                ImGui::EndDisabled();
                hint("It runs in the tray, also after this window is closed.");
            }
        }

        label("Buffer memory");
        const auto mb = [](int64_t bytes) { return (long long)(bytes >> 20); };
        if (now.bufferSize) {
            char text[96];
            snprintf(text, sizeof text, "%lld of %lld MB, %d of %d s", mb(now.bufferUsed), mb(now.bufferSize), now.bufferSeconds, now.bufferKeep);
            // No border, as it can't be changed; the dark track shows how long it is.
            ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0);
            ImGui::PushStyleColor(ImGuiCol_FrameBg, kWindow);
            ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32_WHITE);  // it runs over the brown
            ImGui::ProgressBar(float(double(now.bufferUsed) / double(now.bufferSize)), {-FLT_MIN, 0}, text);
            ImGui::PopStyleColor(2);
            ImGui::PopStyleVar();
            ImGui::SetItemTooltip("All %lld MB are reserved in RAM while a game is recorded.", mb(now.bufferSize));
        } else {
            ImGui::TextUnformatted("Nothing buffered");
        }

        ImGui::BeginDisabled(!recorder_);
        label("Target window");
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

        // With no game running, the last clip's app is the one to correct.
        const auto& last = storage_.last;
        const std::wstring path = active ? now.path : last ? last->exe : L"", game = active ? now.game : last ? last->game : L"";
        if (!active && !path.empty())
            ImGui::TextDisabled("Last clip: %s", (shortened(game, 40) + "  (" + shortened(fs::path(path).filename(), 30) + ")").c_str());
        ImGui::BeginDisabled(path.empty());
        if (ImGui::Button("Rename / reassign\xE2\x80\xA6")) later_ = [this, path, game] { askRename(path, game); };
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(path.empty() || cfg_.ignores(path));
        if (ImGui::Button("Ignore this app")) later_ = [this, path] { ignoreApp(path); };
        ImGui::EndDisabled();
        ImGui::EndChild();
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
        const bool save = brownButton("Save", {100 * scale_, 0});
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

    void drawBufferNotes() const {
        const size_t limit = ringLimit();
        const double gb = double(limit) / (1 << 30);
        char text[128];
        const RecorderState now = recorder_.value_or(RecorderState());
        // Full means that one more second wouldn't fit. A buffer that is merely shorter than
        // the slider is about to be replaced by a longer one.
        const bool full = now.bufferKeep > 0 && size_t(now.bufferSize + now.bufferSize / (now.bufferKeep + 3)) > limit;
        if (full && now.bufferKeep < seconds_) {
            snprintf(text, sizeof text, "Only %d s fit in %.1f GB at this bitrate. Lower it for longer clips.", now.bufferKeep, gb);
            warning(text);
        }
        if (seconds_ > 300) {
            snprintf(text, sizeof text, "Reserves up to %.1f GB of RAM while a game is recorded.", gb);
            hint(text);
        }
    }

    void drawRecordingCard(float width) {
        card("Recording", width);
        label("Capture mode");
        if (const auto v = choice("##capture", cfg_.capture, {{L"auto", "Automatic"}, {L"wgc", "Window (WGC)"}, {L"dda", "Whole monitor (DDA)"}}))
            change([&](Config& c) { c.capture = *v; });
        label("Buffer length");
        if (!sliding_) seconds_ = cfg_.bufferSeconds;
        slider("##buffer", &seconds_, 5, 600, "%d s", ImGuiSliderFlags_Logarithmic);
        sliding_ = ImGui::IsItemActive();
        // Only once it is let go: each change starts the buffer over.
        if (ImGui::IsItemDeactivatedAfterEdit() && seconds_ != cfg_.bufferSeconds) change([&](Config& c) { c.bufferSeconds = seconds_; });
        drawBufferNotes();
        label("Frame rate");
        if (const auto v = number("##fps", cfg_.fps, {30, 60, 120}, "%g fps")) change([&](Config& c) { c.fps = int(std::clamp(*v, 0.0, 1e6)); });
        label("Bitrate");
        if (const auto v = number("##bitrate", cfg_.bitrateMbps, {0, 15, 30, 50, 80}, "%g Mbps", "Automatic"))
            change([&](Config& c) { c.bitrateMbps = *v; });
        label("Encoder");
        if (const auto v = choice("##encoder", cfg_.encoder, {{L"", "Automatic"}, {L"libx264", "Processor (libx264)"}}))
            change([&](Config& c) { c.encoder = *v; });
        ImGui::BeginDisabled(!cfg_.encoder.empty());  // a chosen encoder has its own codec
        label("Codec");
        if (const auto v = choice("##codec", cfg_.recordCodec, {{L"h264", "H.264"}, {L"av1", "AV1, if the GPU can"}}))
            change([&](Config& c) { c.recordCodec = *v; });
        ImGui::EndDisabled();
        hint("Changing these or the sound sources while a game is being recorded starts its buffer over.");
        ImGui::EndChild();
    }

    void drawGeneralCard(float width) {
        card("General", width);
        bool start = cfg_.startWithWindows;
        if (checkbox("Start with Windows (minimized to tray)", &start)) startWithWindows(start);
        if (cfg_.startWithWindows && startupBlocked_)
            warning("Windows has this switched off. Turn Clips and Snips on under Startup apps in Task Manager.");
        bool pause = cfg_.pauseWhenMinimized;
        if (checkbox("Pause recording when game is minimized", &pause)) change([&](Config& c) { c.pauseWhenMinimized = pause; });
        hint("A pause keeps the buffer, and clips skip the time in between.");
        ImGui::EndChild();
    }

    // How loud a track is, from -60 dB to full scale; nothing = not being recorded.
    void drawLevel(const std::optional<float>& level) {
        const ImVec2 a = ImGui::GetCursorScreenPos(), size{ImGui::GetContentRegionAvail().x, 8 * scale_};
        const ImVec2 b{a.x + size.x, a.y + size.y};
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(a, b, kWindow);
        const auto x = [&](float db) { return b.x - size.x * db / Player::kQuiet; };
        const auto part = [&](float from, float to, ImU32 colour) {
            if (level && *level > from) dl->AddRectFilled({x(from), a.y}, {x(std::min(*level, to)), b.y}, colour);
        };
        part(Player::kQuiet, -12, kBrown);
        part(-12, -3, kMauve);
        part(-3, 0, kText);
        dl->AddRect(a, b, faded(kMauve, level ? 153 : 90));
        ImGui::Dummy(size);
        if (!level) ImGui::SetItemTooltip("Moves while a game is being recorded.");
    }

    // The slider and meter of track n: 0 = the PC's sound, 1 = the microphone.
    void drawVolume(int n, bool on, int Config::*setting) {
        ImGui::PushID(n);
        ImGui::BeginDisabled(!on);
        label("Volume");
        int& value = recordVolume_[n];
        if (!volumeHeld_[n]) value = cfg_.*setting;
        slider("##volume", &value, 0, 200, "%d%%");
        volumeHeld_[n] = ImGui::IsItemActive();
        // Saved once it is let go, as each change writes config.json.
        if (ImGui::IsItemDeactivatedAfterEdit() && value != cfg_.*setting) change([&](Config& c) { c.*setting = value; });
        ImGui::EndDisabled();
        if (on) {
            label("Level");
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (ImGui::GetFrameHeight() - 8 * scale_) / 2);
            drawLevel(meters_[size_t(n)]);
        }
        ImGui::PopID();
    }

    void drawSoundCard(float width) {
        card("Sound", width);
        label("PC sound");
        const float gap = ImGui::GetStyle().ItemSpacing.x, w = std::floor((ImGui::GetContentRegionAvail().x - gap) / 2);
        const std::pair<const wchar_t*, const char*> sources[] = {{L"system", "System"}, {L"game", "Game only"}, {L"game+discord", "Game + Discord"}, {L"none", "Off"}};
        ImGui::BeginGroup();  // two rows of two, both beside the label
        for (int i = 0; const auto& [value, name] : sources) {
            if (i++ % 2) ImGui::SameLine();
            if (cfg_.audio == value) brownButton(name, {w, 0});
            else if (ImGui::Button(name, {w, 0})) change([&, v = value](Config& c) { c.audio = v; });
        }
        ImGui::EndGroup();
        drawVolume(0, cfg_.audio != L"none", &Config::soundVolume);
        ImGui::Spacing();
        label("Microphone");
        Options mics{{L"default", "Windows default"}, {L"none", "Off"}};
        for (const auto& m : mics_) mics.emplace_back(m, utf8(m));
        // The recorder takes any microphone whose name contains this one.
        const auto same = [&](const std::wstring& m) { return lower(m).find(lower(cfg_.microphone)) != std::wstring::npos; };
        if (cfg_.microphone != L"default" && cfg_.microphone != L"none" && std::find(mics_.begin(), mics_.end(), cfg_.microphone) == mics_.end())
            mics.emplace_back(cfg_.microphone, utf8(cfg_.microphone) + (std::any_of(mics_.begin(), mics_.end(), same) ? "" : " (not connected)"));
        if (const auto v = choice("##mic", cfg_.microphone, mics)) change([&](Config& c) { c.microphone = *v; });
        drawVolume(1, cfg_.microphone != L"none", &Config::microphoneVolume);
        hint("Volume changes apply within a second, to what is recorded from then on. They don't start the buffer over.");
        hint("Game only leaves out voice chat and music. Game + Discord also records the Discord app on its own track, with any stream you watch in it. "
             "On older versions of Windows 10 both can be silent.");
        ImGui::EndChild();
    }

    void drawExportCard(float width) {
        card("Discord exports", width);
        label("Size limit");
        if (const auto v = number("##exportLimit", cfg_.exportLimitMB, {10, 20, 50, 100}, "%g MB")) change([&](Config& c) { c.exportLimitMB = *v; });
        label("Codec");
        if (const auto v = choice("##exportCodec", cfg_.exportCodec, {{L"h264", "H.264"}, {L"av1", "AV1"}})) change([&](Config& c) { c.exportCodec = *v; });
        hint("AV1 is sharper at the same size, but some older phones and PCs can't play it.");
        bool copy = cfg_.copyAfterExport;
        if (checkbox("Copy to clipboard when done", &copy)) change([&](Config& c) { c.copyAfterExport = copy; });
        hint("Only the 15 newest exports are kept.");
        ImGui::EndChild();
    }

    void drawSavingCard(float width) {
        card("Saving clips", width);
        label("Hotkey");
        const char* prompt = "Press the new keys, or Esc";
        const ImVec2 keys{ImGui::CalcTextSize(prompt).x + ImGui::GetStyle().FramePadding.x * 2, 0};  // the same for both
        if (listening_) {
            if (brownButton(prompt, keys)) listening_ = false;
        } else if (ImGui::Button((utf8(cfg_.hotkey) + "##hotkey").c_str(), keys)) {
            listening_ = true;
            hotkeyNote_.clear();
        }
        if (!hotkeyNote_.empty()) warning(hotkeyNote_);
        bool chime = cfg_.saveSound;
        if (checkbox("Play a sound when a clip is saved", &chime)) change([&](Config& c) { c.saveSound = chime; });
        ImGui::Spacing();
        ImGui::TextUnformatted("Clip folder");
        ImGui::PushStyleColor(ImGuiCol_Text, kMauve);
        ImGui::TextWrapped("%s", storage_.folder.c_str());
        ImGui::PopStyleColor();
        // Dialogs wait until this frame is done.
        if (ImGui::Button("Change\xE2\x80\xA6")) later_ = [this] { pickFolder(); };
        ImGui::SameLine();
        if (ImGui::Button("Open")) later_ = [f = wide(storage_.folder)] { ShellExecuteW(nullptr, L"open", f.c_str(), nullptr, nullptr, SW_SHOWNORMAL); };
        if (!cfg_.clipFolder.empty()) {
            ImGui::SameLine();
            if (ImGui::Button("Use default")) later_ = [this] { setFolder(L""); };
            const fs::path wanted = (file_.path().parent_path() / cfg_.clipFolder).lexically_normal();
            if (utf8(wanted.native()) != storage_.folder) warning(utf8(wanted.native()) + " isn't available, so clips go here until it is.");
        }
        hint("A new folder is for new clips only. Existing clips stay in the old folder and leave the library view.");
        ImGui::EndChild();
    }

    void drawStorageCard(float width) {
        card("Storage", width);
        const float r = 54 * scale_, thick = 13 * scale_;
        const ImVec2 at = ImGui::GetCursorScreenPos(), mid{at.x + r, at.y + r};
        ImDrawList* dl = ImGui::GetWindowDrawList();
        // The ring is the storage limit, or the whole drive without one. What is free is the part left empty.
        const int64_t limit = cfg_.storageLimitBytes();
        const double total = double(std::max<int64_t>(limit > 0 ? limit : storage_.total, 1)), clips = double(storage_.clips.total);
        // Even a few clips stay visible on a large drive.
        const float ofClips = clips > 0 ? std::clamp(float(clips / total), 0.04f, 1.f) : 0;
        const float used = limit <= 0 && storage_.total ? std::clamp(float(1 - double(storage_.free) / total), ofClips, 1.f) : 0;
        const auto arc = [&](float from, float to, ImU32 colour) {
            if (to <= from) return;
            constexpr float kTurn = 6.2831853f;
            dl->PathArcTo(mid, r - thick / 2, (from - 0.25f) * kTurn, (to - 0.25f) * kTurn);
            dl->PathStroke(colour, thick);
        };
        arc(0, ofClips, kText);
        arc(ofClips, used, kTaupe);
        dl->AddCircle(mid, r, kMauve);
        dl->AddCircle(mid, r - thick, kMauve);
        char middle[32];
        if (limit > 0) snprintf(middle, sizeof middle, "%.0f%%", clips / total * 100);
        else snprintf(middle, sizeof middle, "%.0f GB", double(storage_.free) / (1024.0 * 1024 * 1024));
        const float line = ImGui::GetTextLineHeight();
        const auto centred = [&](const char* text, float y, ImU32 colour) {
            dl->AddText({mid.x - ImGui::CalcTextSize(text).x / 2, y}, colour, text);
        };
        centred(limit > 0 || storage_.total ? middle : "?", mid.y - line, kText);
        centred(limit > 0 ? "of limit" : "free", mid.y, kMauve);
        ImGui::Dummy({r * 2, r * 2});
        ImGui::SameLine(0, 16 * scale_);
        ImGui::BeginGroup();
        const auto legend = [&](ImU32 colour, bool outline, const std::string& text) {
            const ImVec2 p = ImGui::GetCursorScreenPos();
            const float s = 10 * scale_;
            const ImVec2 c{p.x + s / 2, p.y + line / 2};
            dl->AddCircleFilled(c, s / 2, colour);
            if (outline) dl->AddCircle(c, s / 2, faded(kMauve, 110));
            ImGui::Dummy({s, line});
            ImGui::SameLine();
            ImGui::TextUnformatted(text.c_str());
        };
        legend(kText, false, "Clips " + gigabytes(storage_.clips.total));
        ImGui::TextDisabled("%s of it starred", gigabytes(storage_.clips.starred).c_str());
        if (limit > 0) {
            const int64_t left = limit - storage_.clips.total;
            legend(kWindow, true, (left < 0 ? "Over the limit by " : "Left until the limit ") + gigabytes(std::abs(left)));
            ImGui::TextDisabled("%s free on the drive", gigabytes(storage_.free).c_str());
        } else {
            const double other = double(storage_.total - storage_.free) - clips;
            legend(kTaupe, false, "Other files " + gigabytes(int64_t(std::max(other, 0.0))));
            legend(kWindow, true, "Free " + gigabytes(storage_.free));
        }
        ImGui::EndGroup();
        ImGui::Spacing();
        label("Storage limit");
        if (const auto v = number("##limit", cfg_.storageLimitGB, {0, 10, 25, 50, 100, 250, 500}, "%g GB", "Off (never delete)"))
            later_ = [this, gb = *v] { setLimit(gb); };
        hint(cfg_.storageLimitGB > 0 ? "Oldest unstarred clips are deleted" : "With a limit, the oldest unstarred clips are deleted");
        ImGui::EndChild();
    }

    void drawIgnoredCard(float width) {
        card("Ignored apps", width);
        std::wstring stop;
        bool any = false;
        const float button = ImGui::CalcTextSize("Stop ignoring").x + ImGui::GetStyle().FramePadding.x * 2;
        const float right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - button;
        for (const auto& a : cfg_.apps) {
            if (!a.ignore) continue;
            any = true;
            ImGui::PushID(utf8(a.exe).c_str());
            ImGui::AlignTextToFramePadding();
            const ImVec2 p = ImGui::GetCursorScreenPos();
            const float end = p.x + right - ImGui::GetCursorPosX() - ImGui::GetStyle().ItemSpacing.x;
            ImGui::PushClipRect(p, {end, p.y + ImGui::GetFrameHeight()}, true);
            ImGui::TextUnformatted(utf8(fs::path(a.exe).filename()).c_str());
            ImGui::PopClipRect();
            ImGui::SetItemTooltip("%s", utf8(a.exe).c_str());
            ImGui::SameLine(right);
            if (ImGui::Button("Stop ignoring")) stop = a.exe;
            ImGui::PopID();
        }
        if (!any) ImGui::TextDisabled("None");
        ImGui::SetNextItemWidth(-FLT_MIN);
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
        hint("These are never recorded, unless you pick their window as the target yourself.");
        ImGui::EndChild();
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
    com_ptr<ID3D11ShaderResourceView> smallIcon_, largeIcon_;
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
    bool binOpen_ = true;    // the editor's list of clips
    char search_[128] = "";  // like the two filters above, for the library and the editor's list
    int sort_ = Newest, gridSort_ = Newest;  // of the editor's list and of the library
    bool hideExports_ = false;  // in the library only
    std::set<std::wstring> marked_;  // selected in the lists, for all of them at once; selected_ is another matter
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

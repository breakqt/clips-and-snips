#include "browser_ui.h"
#include "app_icon.h"
#include "audio_wasapi.h"
#include "clip_library.h"
#include "config.h"
#include "exporter.h"
#include "hotkey.h"
#include "player.h"
#include "recorder_link.h"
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
static constexpr ImU32 kProblem = IM_COL32(240, 138, 138, 255), kStar = IM_COL32(255, 200, 60, 255);

static ImU32 faded(ImU32 colour, int alpha) {
    return (colour & ~IM_COL32_A_MASK) | (ImU32(alpha) << IM_COL32_A_SHIFT);
}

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
    std::string name, group, info;
    fs::file_time_type time;
    bool indexed = false, starred = false;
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

// What a small export came out as, and what fitting it took.
static std::string encodeDetails(const TrimResult& r) {
    char buf[96];
    snprintf(buf, sizeof buf, "%dx%d at %.4g fps  \xC2\xB7  %.2f Mbps %s", r.width, r.height, r.fps, double(r.videoRate) / 1e6,
             r.av1 ? "AV1" : "H.264");
    std::string text = buf;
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
                               int(1280 * dpi), int(800 * dpi), nullptr, nullptr, inst, nullptr);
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
        cancel_ = true;  // stops a small export; a lossless one takes a moment, so it finishes
        if (exportThread_.joinable()) exportThread_.join();
        SetWindowLongPtrW(wnd_, GWLP_USERDATA, 0);
        unwatchFolder();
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
                FindNextChangeNotification(watch_);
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
            const bool hidden = IsIconic(wnd_) || occluded_;
            const bool metering = !hidden && tab_ == Tab::Settings && recorder_ && recorder_->phase == RecorderState::Buffering;
            if (updateMeters(metering)) busy_ = std::max(busy_, 1);
            const bool playing = player_ && player_->playing();
            if (player_ && player_->update() && player_->picture()) {
                picture_->set(player_->picture(), player_->size());
                busy_ = std::max(busy_, 1);
            }
            if (!hidden && (playing || exporting_ || busy_ > 0)) {
                if (busy_ > 0) --busy_;
                frame();
                continue;
            }
            // Nothing moves: sleep until something happens.
            const DWORD nap = hidden ? (playing ? 15 : 200) : metering ? 33 : rescanAt_ ? 50 : 500;
            MsgWaitForMultipleObjectsEx(watch_ != INVALID_HANDLE_VALUE, &watch_, nap, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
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
    }

    // 1280x800 at 150% is taller than a 1080p screen, and the default position can push it off an edge.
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
            reinterpret_cast<MINMAXINFO*>(l)->ptMinTrackSize = {LONG(820 * scale_), LONG(560 * scale_)};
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
            PostQuitMessage(0);
            return 0;
        default:
            return DefWindowProcW(h, m, w, l);
        }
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
        exported_.clear();
        note_.clear();
        unwatchFolder();
        library_ = std::move(next);
        watchFolder();
        scan();
    }

    void scan() {
        try {
            library_.refresh();
        } catch (const std::exception& e) {
            problem_ = std::string("Stars can't be read right now: ") + e.what();
        }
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
            i.info = megabytes(bytes);
            i.time = time;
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
    }

    void open(const std::wstring& file) {
        close();
        problem_.clear();
        exported_.clear();
        note_.clear();
        selected_ = file;
        tab_ = Tab::Editor;
        try {
            player_ = std::make_unique<Player>(dev_.get(), library_.root() / file, [h = wnd_] { PostMessageW(h, WM_WAKE, 0, 0); });
            player_->setVolume(volume_);
            in_ = 0;
            out_ = player_->duration();
        } catch (const std::exception& e) {
            problem_ = "Can't open this clip: " + std::string(e.what());
        }
    }

    void close() {
        player_.reset();
        picture_->clear();
        selected_.clear();
        dragging_ = 0;
        tab_ = Tab::Library;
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
        if (old.exportCodec != cfg_.exportCodec) av1_ = cfg_.exportCodec == L"av1";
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
        if (folder == library_.root()) return f(library_);
        ClipLibrary other(folder);
        f(other);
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
        for (const auto& r : cfg_.apps)
            if (!r.ignore && std::find(rename_.games.begin(), rename_.games.end(), r.name) == rename_.games.end()) rename_.games.push_back(r.name);
        rename_.move = rename_.existing > 0;
        setRenameText(game);
        rename_.open = true;
    }

    void setRenameText(const std::wstring& name) {
        // Three bytes at most for each of these, so nothing is cut in the middle of a letter.
        snprintf(rename_.name, sizeof rename_.name, "%s", utf8(name.substr(0, 127)).c_str());
    }

    // The recorder reads the new name from config.json; the clips are moved from here.
    void rename(const std::wstring& path, const std::wstring& name, bool move) {
        if (!change([&](Config& c) { c.setRule({path, name, false}); }) || !move) return;
        // The clip in the editor is held open, which would keep it from moving.
        const auto open = std::find_if(library_.clips().begin(), library_.clips().end(), [&](const Clip& c) { return c.file == selected_; });
        if (open != library_.clips().end() && lower(open->exe) == lower(path) && open->game != name && !(exporting_ && exportFrom_ == selected_)) {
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
        const double at = player_->shownFrame().first;
        const double last = player_->shownFrame().second;
        // Inside the trim it stops at the end of it; from that end it starts over.
        double stop = player_->duration();
        if (at < out_ - 0.001) stop = out_;
        if (last >= stop - 0.001) {
            player_->seek(in_);
            stop = out_;
        }
        player_->play(stop);
    }

    void jump(double t) {
        const bool was = player_->playing();
        player_->pause();
        player_->seek(t);
        if (was) player_->play(t < out_ - 0.001 ? out_ : player_->duration());
    }

    void setIn(double t) {
        in_ = std::clamp(t, 0.0, std::max(0.0, player_->duration() - player_->frameTime()));
        if (out_ <= in_) out_ = player_->duration();
    }

    void setOut(double t) {
        out_ = std::clamp(t, player_->frameTime(), player_->duration());
        if (in_ >= out_) in_ = 0;
    }

    void keys() {
        const auto& io = ImGui::GetIO();
        if (io.WantTextInput || io.KeyCtrl || io.KeyAlt || !player_ || tab_ != Tab::Editor) return;
        const auto hit = [](ImGuiKey k, bool repeat = false) { return ImGui::IsKeyPressed(k, repeat); };
        const auto [from, to] = player_->shownFrame();
        if (hit(ImGuiKey_Space)) playPause();
        if (hit(ImGuiKey_I)) setIn(from);
        if (hit(ImGuiKey_O)) setOut(to);  // the picture showing is the last one kept
        if (hit(ImGuiKey_LeftArrow, true)) jump(from - 1);
        if (hit(ImGuiKey_RightArrow, true)) jump(from + 1);
        if (hit(ImGuiKey_Comma, true)) {
            player_->pause();
            player_->seek(from - 0.002);
        }
        if (hit(ImGuiKey_Period, true)) {
            player_->pause();
            player_->seek(to + 0.002);
        }
        if (hit(ImGuiKey_Home)) jump(in_);
        if (hit(ImGuiKey_End)) jump(out_ - player_->frameTime() / 2);
        if (hit(ImGuiKey_S)) toggleStar(selected_);
        if (hit(ImGuiKey_Escape)) close();
    }

    void startExport(bool sized) {
        if (exporting_) return;
        if (exportThread_.joinable()) exportThread_.join();
        TrimJob job;
        job.from = library_.root() / selected_;
        job.in = in_;
        job.out = out_;
        job.separate = separate_;
        for (const auto& t : player_->tracks()) job.muted.push_back(t.muted);
        problem_.clear();
        exported_.clear();
        note_.clear();
        progress_ = 0;
        exportError_.clear();
        cancel_ = false;
        smallExport_ = sized;
        try {
            job.to = ClipLibrary::exportPath(library_.root(), job.from, sized ? wide(limitText()) + (av1_ ? L" AV1" : L"") : L"trim");
            exporting_ = true;
            // A running game goes first. The window keeps up, being the higher thread of the two.
            if (sized) {
                SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
            }
            exportThread_ = std::thread([this, job, sized, av1 = av1_, limit = limitBytes_, h = wnd_] {
                try {
                    result_ = sized ? exportSized(job, limit, progress_, cancel_, av1) : exportTrim(job, progress_);
                } catch (const std::exception& e) {
                    exportError_ = e.what();
                }
                exportDone_ = true;
                PostMessageW(h, WM_WAKE, 0, 0);
            });
            exportTo_ = job.to;
            exportFrom_ = selected_;
        } catch (const std::exception& e) {
            exporting_ = false;
            normalPriority();
            problem_ = "Export failed: " + std::string(e.what());
        }
    }

    void finishExport() {
        if (!exportDone_.exchange(false)) return;
        exportThread_.join();
        exporting_ = false;
        normalPriority();
        // Another clip may be open by now. Copy and Open folder are only for the open clip's own export.
        const bool own = selected_ == exportFrom_;
        if (!exportError_.empty()) {
            if (!cancel_) problem_ = "Export " + (own ? "" : "of " + utf8(fs::path(exportFrom_).stem()) + " ") + "failed: " + exportError_;
        } else if (own) exported_ = exportTo_;
        else note_ = "Exported " + utf8(exportTo_.filename());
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

    // What the small export would look like, as the trim stands now.
    std::string smallForecast() const {
        const SIZE s = player_->size();
        const auto p = planSized(s.cx, s.cy, player_->frameRate(), player_->videoRate(in_, out_), out_ - in_, limitBytes_, av1_);
        if (!p) return "Too long to fit in " + limitText() + ". Trim it first.";
        // What the export gives up shows as "from -> to"; anything kept is just the value.
        char size[64], rate[32], buf[256];
        if (p->width < s.cx || p->height < s.cy) snprintf(size, sizeof size, "%ldx%ld -> %dx%d", s.cx, s.cy, p->width, p->height);
        else snprintf(size, sizeof size, "%dx%d", p->width, p->height);
        if (p->every > 1) snprintf(rate, sizeof rate, "%d -> %.0f fps", p->fps, double(p->fps) / p->every);
        else snprintf(rate, sizeof rate, "%d fps", p->fps);
        snprintf(buf, sizeof buf, "%s: exactly %s to %s, %s at %s, %.1f Mbps. %s", limitText().c_str(), clock(in_).c_str(),
                 clock(out_).c_str(), size, rate, double(p->videoRate) / 1e6,
                 p->quality >= 1.8    ? "Should look sharp."
                 : p->quality >= 1.25 ? "Fast motion will soften a little."
                 : p->quality >= 0.7  ? "Fast motion will look soft."
                                      : "Will look poor; a shorter trim helps.");
        return buf;
    }

    // Room for the longest forecast at this width, so the picture and buttons stay put while the trim is dragged.
    float forecastHeight() const {
        const std::string longest = limitText() + ": exactly 00:00.0 to 00:00.0, 0000x0000 -> 0000x0000 at 000 -> 00 fps, 00.0 Mbps. "
                                                  "Will look poor; a shorter trim helps.";
        return ImGui::CalcTextSize(longest.c_str(), nullptr, false, ImGui::GetContentRegionAvail().x).y + ImGui::GetStyle().ItemSpacing.y;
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
            ImGui::BeginChild("clips", {std::max(250 * scale_, ImGui::GetContentRegionAvail().x * 0.24f), 0});
            drawClips();
            ImGui::EndChild();
            ImGui::SameLine();
            ImGui::BeginChild("editor", {0, 0}, 0, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
            drawEditor();
            ImGui::EndChild();
        } else {
            ImGui::BeginChild("settings");
            drawSettings();
            ImGui::EndChild();
        }
        drawRename();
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

    void drawClips() {
        const bool full = tab_ == Tab::Library;
        ImGui::SetNextItemWidth(full ? 260 * scale_ : ImGui::GetContentRegionAvail().x);
        if (ImGui::BeginCombo("##game", group_.empty() ? "All games" : group_.c_str())) {
            if (listRow("All games", group_.empty())) group_.clear();
            ImGui::PushID("games");  // one could be called "All games"
            for (const auto& g : groups_)
                if (listRow(g.c_str(), g == group_)) group_ = g;
            ImGui::PopID();
            ImGui::EndCombo();
        }
        if (full) ImGui::SameLine();
        ImGui::Checkbox("Starred only", &starredOnly_);
        if (full && !problem_.empty()) {
            ImGui::SameLine();
            ImGui::TextColored(ImColor(kProblem), "%s", problem_.c_str());
        }

        std::vector<const Item*> list;
        for (const auto& i : items_)
            if ((group_.empty() || i.group == group_) && (!starredOnly_ || i.starred)) list.push_back(&i);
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

        std::wstring opened, starred;
        std::vector<std::pair<std::wstring, fs::path>> want;
        ImGuiListClipper clip;
        clip.Begin((int(list.size()) + columns - 1) / columns, cell.y + ImGui::GetStyle().ItemSpacing.y);
        while (clip.Step())
            for (int row = clip.DisplayStart; row < clip.DisplayEnd; ++row)
                for (int col = 0; col < columns && size_t(row * columns + col) < list.size(); ++col) {
                    const Item& i = *list[size_t(row * columns + col)];
                    if (col) ImGui::SameLine();
                    ImGui::PushID(utf8(i.file).c_str());
                    const ImVec2 at = ImGui::GetCursorScreenPos();
                    ImGui::SetNextItemAllowOverlap();
                    if (ImGui::InvisibleButton("open", cell)) opened = i.file;
                    const bool hover = ImGui::IsItemHovered();
                    if (hover) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                    drawCell(i, at, w, h, line, hover, want);
                    if (i.indexed) {
                        const float s = 30 * scale_;
                        ImGui::SetCursorScreenPos({at.x + w - s, at.y});
                        if (ImGui::InvisibleButton("star", {s, s})) starred = i.file;
                        const bool on = ImGui::IsItemHovered();
                        if (on) ImGui::SetTooltip("%s", i.starred ? "Remove star" : "Star: never deleted by the storage limit");
                        if (i.starred || hover || on)
                            star(ImGui::GetWindowDrawList(), {at.x + w - s / 2, at.y + s / 2}, 9 * scale_,
                                 i.starred || on ? kStar : IM_COL32(255, 255, 255, 220), i.starred);
                        // Leave the cursor where the cell alone would have.
                        ImGui::SetCursorScreenPos(at);
                        ImGui::Dummy(cell);
                    }
                    ImGui::PopID();
                }
        ImGui::EndChild();
        thumbs_->want(std::move(want));
        if (!starred.empty()) toggleStar(starred);
        else if (!opened.empty() && opened == selected_) show(Tab::Editor);
        else if (!opened.empty()) open(opened);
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
            dl->AddText({at.x + 10 * scale_, at.y + 10 * scale_}, kMauve, "Can't be read");
        } else {
            want.emplace_back(i.key, library_.root() / i.file);
        }
        if (i.file == selected_ || hover)
            dl->AddRect(at, end, i.file == selected_ ? kText : faded(kMauve, 150), round, 2 * scale_);
        dl->PushClipRect(at, {end.x, end.y + line * 2 + 8 * scale_}, true);
        dl->AddText({at.x + 2 * scale_, end.y + 4 * scale_}, kText, i.name.c_str());
        dl->AddText({at.x + 2 * scale_, end.y + 4 * scale_ + line}, kMauve, (i.group + "  \xC2\xB7  " + i.info).c_str());
        dl->PopClipRect();
    }

    void drawMeter(ImVec2 a, ImVec2 b, float level, bool dim) {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(a, b, kPanel);
        const auto y = [&](float db) { return a.y + (b.y - a.y) * db / Player::kQuiet; };
        const int alpha = dim ? 90 : 255;
        const auto part = [&](float from, float to, ImU32 colour) {
            if (level > from) dl->AddRectFilled({a.x, y(std::min(level, to))}, {b.x, y(from)}, colour);
        };
        part(Player::kQuiet, -12, IM_COL32(80, 190, 110, alpha));
        part(-12, -3, IM_COL32(235, 190, 70, alpha));
        part(-3, 0, IM_COL32(230, 70, 70, alpha));
    }

    float columnWidth(const char* name) const {
        return std::clamp(ImGui::CalcTextSize(name).x + 14 * scale_, 48 * scale_, 110 * scale_);
    }

    float mixerWidth() const {
        float w = columnWidth("Master");
        for (const auto& t : player_->tracks()) w += columnWidth(t.title.c_str());
        return w;
    }

    // A meter per track and the master with the playback volume, names underneath.
    void drawMixer(float height) {
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const double t = player_->playing() ? player_->position() : player_->shownFrame().first;
        const float bar = 12 * scale_, bottom = at.y + height - ImGui::GetTextLineHeight() - 4 * scale_;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        float x = at.x;
        const auto column = [&](const char* name, float level, bool dim, float shift) {
            const float w = columnWidth(name), mid = x + w / 2 + shift;
            drawMeter({mid - bar / 2, at.y}, {mid + bar / 2, bottom}, level, dim);
            const float text = std::min(ImGui::CalcTextSize(name).x, w - 4 * scale_);
            dl->PushClipRect({x, bottom}, {x + w - 2 * scale_, at.y + height}, true);
            dl->AddText({x + (w - text) / 2, bottom + 4 * scale_}, ImGui::GetColorU32(dim ? ImGuiCol_TextDisabled : ImGuiCol_Text), name);
            dl->PopClipRect();
            x += w;
        };
        for (size_t i = 0; i < player_->tracks().size(); ++i) {
            const auto& k = player_->tracks()[i];
            column(k.title.c_str(), player_->level(int(i), t), k.muted, 0);
        }
        const float slider = 16 * scale_;
        ImGui::SetCursorScreenPos({x + columnWidth("Master") / 2 + 2 * scale_, at.y});
        if (ImGui::VSliderFloat("##volume", {slider, bottom - at.y}, &volume_, 0, 1, "", ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_NoInput))
            player_->setVolume(volume_);
        ImGui::SetItemTooltip("Playback volume %.0f%%. Exports keep their full volume.", volume_ * 100);
        column("Master", player_->level(-1, t), false, -bar / 2 - 2 * scale_);
        ImGui::SetCursorScreenPos(at);
        ImGui::Dummy({x - at.x, height});
    }

    void drawEditor() {
        if (selected_.empty()) {
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("Pick a clip on the left to edit it.");
            if (!problem_.empty()) ImGui::TextColored(ImColor(kProblem), "%s", problem_.c_str());
            return;
        }
        const auto item = std::find_if(items_.begin(), items_.end(), [&](const Item& i) { return i.file == selected_; });
        const float right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
        const float closeWidth = ImGui::CalcTextSize("Close").x + ImGui::GetStyle().FramePadding.x * 2;
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(utf8(fs::path(selected_).stem()).c_str());
        if (item != items_.end() && item->indexed) {
            const char* text = item->starred ? "Unstar" : "Star";
            ImGui::SameLine(right - closeWidth - ImGui::GetStyle().ItemSpacing.x - ImGui::CalcTextSize("Unstar").x -
                            ImGui::GetStyle().FramePadding.x * 2);
            if (ImGui::Button(text)) toggleStar(selected_);
        }
        ImGui::SameLine(right - closeWidth);
        if (ImGui::Button("Close")) return close();
        if (!player_) {
            ImGui::TextColored(ImColor(kProblem), "%s", problem_.c_str());
            return;
        }

        // Everything below the picture has a fixed height; the picture gets the rest.
        const float rowH = ImGui::GetFrameHeightWithSpacing();
        const float below = 46 * scale_ + rowH * 5 + ImGui::GetTextLineHeightWithSpacing() * 2 + forecastHeight();
        const bool sound = !player_->tracks().empty();
        const float mixer = sound ? mixerWidth() + ImGui::GetStyle().ItemSpacing.x : 0;
        const ImVec2 room{ImGui::GetContentRegionAvail().x - mixer, std::max(80 * scale_, ImGui::GetContentRegionAvail().y - below)};
        const ImVec2 at = ImGui::GetCursorScreenPos();
        if (ImGui::InvisibleButton("picture", room)) playPause();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(at, {at.x + room.x, at.y + room.y}, IM_COL32_BLACK);
        if (picture_->image()) {
            const SIZE s = player_->size();
            const float k = std::min(room.x / float(s.cx), room.y / float(s.cy));
            const ImVec2 z{std::floor(float(s.cx) * k), std::floor(float(s.cy) * k)};
            const ImVec2 p{std::floor(at.x + (room.x - z.x) / 2), std::floor(at.y + (room.y - z.y) / 2)};
            dl->AddImage(ImTextureRef(ImTextureID(picture_->image())), p, {p.x + z.x, p.y + z.y});
        }
        if (const std::string e = player_->error(); !e.empty())
            dl->AddText({at.x + 12 * scale_, at.y + 12 * scale_}, kProblem, ("Preview problem: " + e).c_str());

        if (sound) {
            ImGui::SameLine();
            ImGui::BeginGroup();
            drawMixer(room.y);
            ImGui::EndGroup();
        }

        drawTimeline();

        if (ImGui::Button(player_->playing() ? "Pause" : "Play", {80 * scale_, 0})) playPause();
        ImGui::SameLine();
        if (ImGui::Button("Set start (I)")) setIn(player_->shownFrame().first);
        ImGui::SameLine();
        if (ImGui::Button("Set end (O)")) setOut(player_->shownFrame().second);
        ImGui::SameLine();
        if (ImGui::Button("Whole clip")) {
            in_ = 0;
            out_ = player_->duration();
        }
        ImGui::SameLine();
        ImGui::Text("%s / %s", clock(player_->playing() ? player_->position() : player_->shownFrame().first).c_str(),
                    clock(player_->duration()).c_str());

        ImGui::AlignTextToFramePadding();
        if (player_->tracks().empty()) ImGui::TextDisabled("No sound in this clip");
        else ImGui::TextUnformatted("Sound:");
        int unmuted = 0;
        for (size_t i = 0; i < player_->tracks().size(); ++i) {
            auto& t = player_->tracks()[i];
            bool on = !t.muted;
            ImGui::SameLine();
            ImGui::PushID(int(i));
            if (ImGui::Checkbox(t.title.c_str(), &on)) t.muted = !on;
            ImGui::PopID();
            unmuted += on;
        }

        const double start = snapToKeyframe(player_->keyframes(), in_);
        std::string text = "Lossless: " + clock(start) + " to " + clock(out_) + " (" + clock(out_ - start) + ")";
        if (in_ - start >= 0.05) {
            char buf[96];
            snprintf(buf, sizeof buf, ". Starts %.1f s before your mark: a lossless cut needs a keyframe.", in_ - start);
            text += buf;
        }
        ImGui::TextDisabled("%s", text.c_str());
        const float afterForecast = ImGui::GetCursorPosY() + forecastHeight();
        ImGui::TextWrapped("%s", smallForecast().c_str());
        ImGui::SetCursorPosY(std::max(ImGui::GetCursorPosY(), afterForecast));

        ImGui::BeginDisabled(exporting_);
        if (brownButton("Export lossless")) startExport(false);
        ImGui::SameLine();
        if (brownButton(("Export under " + limitText()).c_str())) startExport(true);
        ImGui::SameLine();
        ImGui::Checkbox("AV1", &av1_);
        ImGui::SetItemTooltip("Small export only. Sharper at the same size,\n"
                              "but some older phones and PCs can't play it.");
        ImGui::EndDisabled();
        if (unmuted > 1) {
            ImGui::SameLine();
            ImGui::Checkbox("Keep separate tracks too", &separate_);
            ImGui::SetItemTooltip("Lossless export only.\n"
                                  "Off: one track with everything that isn't muted.\n"
                                  "On: the same, followed by each track on its own, for editing.");
        }

        if (exporting_) {
            const float cancelWidth = ImGui::CalcTextSize("Cancel").x + ImGui::GetStyle().FramePadding.x * 2 + ImGui::GetStyle().ItemSpacing.x;
            ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32_WHITE);  // it runs over the brown
            ImGui::ProgressBar(progress_, {smallExport_ ? -cancelWidth : -1, 0});
            ImGui::PopStyleColor();
            if (smallExport_) {
                ImGui::SameLine();
                if (ImGui::Button("Cancel")) cancel_ = true;
            }
        } else if (!problem_.empty()) {
            ImGui::TextColored(ImColor(kProblem), "%s", problem_.c_str());
        } else if (!exported_.empty()) {
            if (ImGui::Button("Copy file")) note_ = copyFile(wnd_, exported_) ? "Copied, ready to paste" : "The clipboard is in use, try again";
            ImGui::SameLine();
            if (ImGui::Button("Open folder") && !showInFolder(exported_)) note_ = "The folder can't be opened";
            ImGui::SameLine();
            ImGui::Text("%s  \xC2\xB7  %s  \xC2\xB7  %s", utf8(exported_.filename()).c_str(), clock(result_.seconds).c_str(), megabytes(result_.bytes).c_str());
            // One line for both, as there is only room for one. The note goes first so it is never cut off.
            std::string detail = note_;
            if (smallExport_) detail += (detail.empty() ? "" : "  \xC2\xB7  ") + encodeDetails(result_);
            if (!detail.empty()) ImGui::TextDisabled("%s", detail.c_str());
        } else if (!note_.empty()) {
            ImGui::TextDisabled("%s", note_.c_str());
        }
        if (exported_.empty() || exporting_)
            ImGui::TextColored(ImColor(kTaupe), "Space play   I / O trim   Left / Right 1 s   , / . one frame   S star   Esc close");
    }

    void drawTimeline() {
        const float w = ImGui::GetContentRegionAvail().x, h = 34 * scale_, pad = 8 * scale_;
        const ImVec2 at = ImGui::GetCursorScreenPos();
        ImGui::InvisibleButton("timeline", {w, h + 4 * scale_});
        const double length = std::max(player_->duration(), 0.001);
        const float x0 = at.x + pad, span = w - pad * 2;
        const auto x = [&](double t) { return x0 + float(t / length) * span; };
        const float mouse = ImGui::GetIO().MousePos.x;
        const float xi = x(in_), xo = x(out_);

        if (ImGui::IsItemActivated()) {
            const float di = std::abs(mouse - xi), dout = std::abs(mouse - xo), grab = 7 * scale_;
            dragging_ = di > grab && dout > grab ? 1 : di < dout ? 2 : 3;
            resume_ = dragging_ == 1 && player_->playing();
            player_->pause();
            draggedTo_ = -1;
        }
        if (ImGui::IsItemActive() && dragging_) {
            const double t = std::clamp(double(mouse - x0) / span, 0.0, 1.0) * length;
            if (t != draggedTo_) {
                draggedTo_ = t;
                if (dragging_ == 2) in_ = std::clamp(t, 0.0, std::max(0.0, out_ - player_->frameTime()));
                if (dragging_ == 3) out_ = std::clamp(t, std::min(in_ + player_->frameTime(), length), length);
                player_->seek(dragging_ == 2 ? in_ : dragging_ == 3 ? out_ - player_->frameTime() / 2 : t);
            }
        } else if (dragging_) {
            if (resume_) player_->play(draggedTo_ < out_ - 0.001 ? out_ : player_->duration());
            dragging_ = 0;
        }
        if (ImGui::IsItemHovered() && std::min(std::abs(mouse - xi), std::abs(mouse - xo)) <= 7 * scale_)
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);

        ImDrawList* dl = ImGui::GetWindowDrawList();
        const float top = at.y + 6 * scale_, bottom = at.y + h - 2 * scale_;
        dl->AddRectFilled({x0, top}, {x0 + span, bottom}, kPanel, 3 * scale_);
        // Paler: what the keyframe adds in front.
        dl->AddRectFilled({x(snapToKeyframe(player_->keyframes(), in_)), top}, {x(in_), bottom}, faded(kBrown, 110));
        dl->AddRectFilled({x(in_), top}, {x(out_), bottom}, kBrown);
        if (span / float(player_->keyframes().size() + 1) > 6 * scale_)
            for (const double k : player_->keyframes())
                dl->AddLine({x(k), bottom - 5 * scale_}, {x(k), bottom}, IM_COL32(255, 255, 255, 50));
        for (const double t : {in_, out_})
            dl->AddRectFilled({x(t) - 3 * scale_, at.y + 3 * scale_}, {x(t) + 3 * scale_, bottom + 3 * scale_}, kMauve, 2 * scale_);
        const float px = x(player_->position());
        dl->AddRectFilled({px - 1 * scale_, at.y}, {px + 1 * scale_, at.y + h + 2 * scale_}, IM_COL32_WHITE);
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
    void slider(const char* id, int* v, int min, int max, const char* format, ImGuiSliderFlags flags = 0) const {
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
        snprintf(text, sizeof text, format, *v);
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
            hint(recorder_ ? "A game is picked up a few seconds after it comes to the front." : "Start Clips and Snips again to record.");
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
        ImGui::TextWrapped("File clips from %s under this game, now and from now on:", utf8(fs::path(rename_.path).filename()).c_str());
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
        ImGui::BeginDisabled(!rename_.existing);
        ImGui::Checkbox(("Also move existing clips from this app (" + std::to_string(rename_.existing) + ")").c_str(), &rename_.move);
        ImGui::EndDisabled();
        std::wstring name = wide(rename_.name);
        while (!name.empty() && name.back() == L' ') name.pop_back();
        while (!name.empty() && name.front() == L' ') name.erase(0, 1);
        ImGui::BeginDisabled(name.empty());
        const bool save = brownButton("Save", {100 * scale_, 0});
        ImGui::EndDisabled();
        if ((save || enter) && !name.empty()) {
            later_ = [this, path = rename_.path, name, move = rename_.move] { rename(path, name, move); };
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel", {100 * scale_, 0}) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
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

    // How loud a track is being recorded, from -60 dB to full scale.
    void drawLevel(const std::optional<float>& level) {
        const ImVec2 a = ImGui::GetCursorScreenPos(), size{ImGui::GetContentRegionAvail().x, 8 * scale_};
        const ImVec2 b{a.x + size.x, a.y + size.y};
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(a, b, kWindow);
        const auto x = [&](float db) { return b.x - size.x * db / Player::kQuiet; };
        const auto part = [&](float from, float to, ImU32 colour) {
            if (level && *level > from) dl->AddRectFilled({x(from), a.y}, {x(std::min(*level, to)), b.y}, colour);
        };
        part(Player::kQuiet, -12, IM_COL32(80, 190, 110, 255));  // as in the editor's mixer
        part(-12, -3, IM_COL32(235, 190, 70, 255));
        part(-3, 0, IM_COL32(230, 70, 70, 255));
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
        const float gap = ImGui::GetStyle().ItemSpacing.x, w = std::floor((ImGui::GetContentRegionAvail().x - gap * 2) / 3);
        const std::pair<const wchar_t*, const char*> sources[] = {{L"system", "System"}, {L"game", "Game only"}, {L"none", "Off"}};
        for (const auto& [value, name] : sources) {
            if (value != sources[0].first) ImGui::SameLine();
            if (cfg_.audio == value) brownButton(name, {w, 0});
            else if (ImGui::Button(name, {w, 0})) change([&, v = value](Config& c) { c.audio = v; });
        }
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
        hint("Game only leaves out voice chat and music. On older versions of Windows 10 it records silence.");
        ImGui::EndChild();
    }

    void drawExportCard(float width) {
        card("Small exports", width);
        label("Size limit");
        if (const auto v = number("##exportLimit", cfg_.exportLimitMB, {10, 20, 50, 100}, "%g MB")) change([&](Config& c) { c.exportLimitMB = *v; });
        label("Codec");
        if (const auto v = choice("##exportCodec", cfg_.exportCodec, {{L"h264", "H.264"}, {L"av1", "AV1"}})) change([&](Config& c) { c.exportCodec = *v; });
        hint("AV1 is sharper at the same size, but some older phones and PCs can't play it.");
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
        const double total = double(std::max<int64_t>(storage_.total, 1)), clips = double(storage_.clips.total);
        // Free space is the part left empty. Even a few clips stay visible on a large drive.
        const float ofClips = clips > 0 ? std::clamp(float(clips / total), 0.015f, 1.f) : 0;
        const float used = storage_.total ? std::clamp(float(1 - double(storage_.free) / total), ofClips, 1.f) : 0;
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
        char free[32];
        snprintf(free, sizeof free, "%.0f GB", double(storage_.free) / (1024.0 * 1024 * 1024));
        const float line = ImGui::GetTextLineHeight();
        const auto centred = [&](const char* text, float y, ImU32 colour) {
            dl->AddText({mid.x - ImGui::CalcTextSize(text).x / 2, y}, colour, text);
        };
        centred(storage_.total ? free : "?", mid.y - line, kText);
        centred("free", mid.y, kMauve);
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
        const double other = double(storage_.total - storage_.free) - clips;
        legend(kTaupe, false, "Other files " + gigabytes(int64_t(std::max(other, 0.0))));
        legend(kWindow, true, "Free " + gigabytes(storage_.free));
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
    std::wstring iconPath_;
    float iconScale_ = 0;
    com_ptr<ID3D11ShaderResourceView> smallIcon_, largeIcon_;
    std::vector<Win> windows_;  // as of the last list that was opened
    struct {
        std::wstring path;
        std::vector<std::wstring> games;
        size_t existing = 0;
        char name[384] = "";
        bool move = false, open = false;
    } rename_;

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
    std::unique_ptr<Thumbnails> thumbs_;

    Tab tab_ = Tab::Library;
    std::wstring selected_;  // the clip in the editor
    std::unique_ptr<PictureView> picture_;
    std::unique_ptr<Player> player_;
    double in_ = 0, out_ = 0;
    float volume_ = 1;  // of the preview, kept from clip to clip
    int dragging_ = 0;  // 1 = playhead, 2 = start, 3 = end
    bool resume_ = false;
    double draggedTo_ = -1;
    std::string problem_, note_;

    bool separate_ = false, exporting_ = false;
    std::thread exportThread_;
    std::atomic<bool> exportDone_{false};
    std::atomic<float> progress_{0};
    std::atomic<bool> cancel_{false};
    bool smallExport_ = false, av1_;
    int64_t limitBytes_;
    TrimResult result_;        // these two belong to the export until exportDone_
    std::string exportError_;
    std::wstring exportFrom_;  // the clip being exported, as in selected_
    fs::path exportTo_, exported_;
};

int runBrowser(HINSTANCE inst, int show, const wchar_t* folder) {
    const winrt::handle once(CreateMutexW(nullptr, TRUE, L"Local\\ClipperBrowserRunning"));
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (const HWND h = FindWindowW(kClass, nullptr)) {
            if (IsIconic(h)) ShowWindow(h, SW_RESTORE);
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

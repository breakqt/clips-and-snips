#include "capture_wgc.h"
#include <dwmapi.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Foundation.Metadata.h>
#include <algorithm>
#include <chrono>

namespace wgc = winrt::Windows::Graphics::Capture;
namespace wgd = winrt::Windows::Graphics::DirectX;
using winrt::Windows::Foundation::Metadata::ApiInformation;

static constexpr int kBuffers = 3;  // one held by us, two for Windows to fill

static std::string describe(const winrt::hresult_error& e) {
    char code[16];
    snprintf(code, sizeof code, " (0x%08lX)", static_cast<unsigned long>(e.code().value));
    return winrt::to_string(e.message()) + code;
}

WgcCapture::WgcCapture(ID3D11Device* dev) {
    com_ptr<ID3D11Device> d;
    d.copy_from(dev);
    winrt::com_ptr<::IInspectable> insp;
    check(CreateDirect3D11DeviceFromDXGIDevice(d.as<IDXGIDevice>().get(), insp.put()),
          "CreateDirect3D11DeviceFromDXGIDevice");
    rtDev_ = insp.as<wgd::Direct3D11::IDirect3DDevice>();
}

bool WgcCapture::start(HWND hwnd, bool hdr) {
    stop();
    format_ = hdr ? wgd::DirectXPixelFormat::R16G16B16A16Float : wgd::DirectXPixelFormat::B8G8R8A8UIntNormalized;
    try {
        auto interop = winrt::get_activation_factory<wgc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
        check(interop->CreateForWindow(hwnd, winrt::guid_of<wgc::GraphicsCaptureItem>(), winrt::put_abi(item_)),
              "CreateForWindow");
        size_ = item_.Size();
        size_.Width = std::max(size_.Width, 1);
        size_.Height = std::max(size_.Height, 1);
        pool_ = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(
            rtDev_, format_, kBuffers, size_);
        session_ = pool_.CreateCaptureSession(item_);

        const auto cls = winrt::name_of<wgc::GraphicsCaptureSession>();
        if (ApiInformation::IsPropertyPresent(cls, L"IsBorderRequired")) {
            try { session_.IsBorderRequired(false); } catch (const winrt::hresult_error&) {}
        }
        // 24H2+: lift Windows' own frame rate cap. A longer wait skips game frames, and 0 is
        // reported to leave the cap on (robmikh/Win32CaptureSample#82).
        if (ApiInformation::IsPropertyPresent(cls, L"MinUpdateInterval")) {
            try { session_.MinUpdateInterval(std::chrono::milliseconds(1)); } catch (const winrt::hresult_error&) {}
        }
        session_.StartCapture();
        hwnd_ = hwnd;
        return true;
    } catch (const winrt::hresult_error& e) {
        whyNot_ = describe(e);
    } catch (const std::exception& e) {
        whyNot_ = e.what();
    }
    stop();
    return false;
}

void WgcCapture::stop() {
    tex_ = nullptr;
    try {
        if (held_) held_.Close();
        if (session_) session_.Close();
        if (pool_) pool_.Close();
    } catch (const winrt::hresult_error&) {
    }
    held_ = nullptr;
    session_ = nullptr;
    pool_ = nullptr;
    item_ = nullptr;
    hwnd_ = nullptr;
}

// Client area inside the captured picture, which covers the visible window frame.
static RECT clientInFrame(HWND hwnd, const winrt::Windows::Graphics::SizeInt32& size) {
    RECT whole{0, 0, size.Width, size.Height}, frame, client;
    POINT origin{0, 0};
    if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &frame, sizeof frame)) ||
        !GetClientRect(hwnd, &client) || !ClientToScreen(hwnd, &origin))
        return whole;
    // Mid-resize the picture and the window disagree: use the whole picture.
    if (frame.right - frame.left != size.Width || frame.bottom - frame.top != size.Height) return whole;
    RECT r{origin.x - frame.left, origin.y - frame.top, 0, 0};
    r.right = r.left + client.right;
    r.bottom = r.top + client.bottom;
    RECT clipped;
    return IntersectRect(&clipped, &r, &whole) ? clipped : whole;
}

Poll WgcCapture::poll(SourceFrame& out) {
    if (!session_) return Poll::Lost;
    try {
        wgc::Direct3D11CaptureFrame latest{nullptr};
        while (auto f = pool_.TryGetNextFrame()) {
            if (latest) latest.Close();
            latest = f;
        }
        if (!latest) return Poll::None;
        tex_ = nullptr;
        if (held_) held_.Close();
        held_ = latest;

        const auto content = held_.ContentSize();
        if (content.Width != size_.Width || content.Height != size_.Height) {
            // This picture is cropped to the old size; the next one is right.
            size_ = {std::max(content.Width, 1), std::max(content.Height, 1)};
            held_.Close();
            held_ = nullptr;
            pool_.Recreate(rtDev_, format_, kBuffers, size_);
            return Poll::None;
        }
        auto access = held_.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
        check(access->GetInterface(IID_PPV_ARGS(tex_.put())), "WGC GetInterface");
        out.tex = tex_.get();
        out.rect = clientInFrame(hwnd_, size_);
        return Poll::Fresh;
    } catch (const winrt::hresult_error& e) {
        whyNot_ = describe(e);
    } catch (const std::exception& e) {
        whyNot_ = e.what();
    }
    return Poll::Lost;
}

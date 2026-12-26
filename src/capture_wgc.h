#pragma once
#include "common.h"
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

// Windows Graphics Capture of one window. Cannot see exclusive fullscreen.
class WgcCapture {
public:
    explicit WgcCapture(ID3D11Device* dev);
    ~WgcCapture() { stop(); }
    bool start(HWND hwnd, bool hdr);
    void stop();
    bool running() const { return session_ != nullptr; }
    Poll poll(SourceFrame& out);
    const std::string& whyNot() const { return whyNot_; }  // after start() failed or poll() said Lost

private:
    winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice rtDev_{nullptr};
    winrt::Windows::Graphics::Capture::GraphicsCaptureItem item_{nullptr};
    winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool pool_{nullptr};
    winrt::Windows::Graphics::Capture::GraphicsCaptureSession session_{nullptr};
    winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame held_{nullptr};
    winrt::Windows::Graphics::SizeInt32 size_{};
    winrt::Windows::Graphics::DirectX::DirectXPixelFormat format_{};
    com_ptr<ID3D11Texture2D> tex_;
    HWND hwnd_ = nullptr;
    std::string whyNot_;
};

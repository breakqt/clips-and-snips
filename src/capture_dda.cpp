#include "capture_dda.h"

HRESULT DdaCapture::start(HMONITOR mon) {
    stop();
    com_ptr<IDXGIAdapter> adapter;
    HRESULT hr = dev_.as<IDXGIDevice>()->GetAdapter(adapter.put());
    if (FAILED(hr)) return lastError_ = hr;

    com_ptr<IDXGIOutput> output;
    for (UINT i = 0; adapter->EnumOutputs(i, output.put()) == S_OK; ++i, output = nullptr) {
        DXGI_OUTPUT_DESC d;
        if (FAILED(output->GetDesc(&d)) || d.Monitor != mon) continue;
        // Duplication is unreliable on rotated monitors.
        if (d.Rotation != DXGI_MODE_ROTATION_IDENTITY && d.Rotation != DXGI_MODE_ROTATION_UNSPECIFIED)
            return lastError_ = DXGI_ERROR_UNSUPPORTED;
        auto out1 = output.try_as<IDXGIOutput1>();
        if (!out1) return lastError_ = DXGI_ERROR_UNSUPPORTED;
        return lastError_ = out1->DuplicateOutput(dev_.get(), dup_.put());
    }
    return lastError_ = DXGI_ERROR_NOT_FOUND;  // monitor belongs to another GPU
}

void DdaCapture::stop() {
    tex_ = nullptr;
    if (dup_ && holding_) dup_->ReleaseFrame();
    holding_ = false;
    dup_ = nullptr;
}

Poll DdaCapture::poll(SourceFrame& out) {
    if (!dup_) return Poll::Lost;
    // Held until now on purpose: while we hold a frame Windows only tracks
    // changes instead of copying every refresh for us.
    tex_ = nullptr;
    if (holding_) {
        holding_ = false;
        const HRESULT hr = dup_->ReleaseFrame();
        if (FAILED(hr)) {
            lastError_ = hr;
            stop();
            return Poll::Lost;
        }
    }
    DXGI_OUTDUPL_FRAME_INFO info{};
    com_ptr<IDXGIResource> res;
    HRESULT hr = dup_->AcquireNextFrame(5, &info, res.put());
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) return Poll::None;
    if (FAILED(hr)) {
        lastError_ = hr;
        stop();
        return Poll::Lost;
    }
    holding_ = true;
    if (info.LastPresentTime.QuadPart == 0) return Poll::None;  // only the pointer moved
    tex_ = res.try_as<ID3D11Texture2D>();
    if (!tex_) return Poll::None;
    D3D11_TEXTURE2D_DESC d;
    tex_->GetDesc(&d);
    if (d.Format != DXGI_FORMAT_B8G8R8A8_UNORM) {
        lastError_ = DXGI_ERROR_UNSUPPORTED;
        stop();
        return Poll::Lost;
    }
    out.tex = tex_.get();
    out.rect = {0, 0, LONG(d.Width), LONG(d.Height)};
    return Poll::Fresh;
}

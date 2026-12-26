#include "capture_dda.h"

HRESULT DdaCapture::start(HMONITOR mon, bool hdr) {
    stop();
    com_ptr<IDXGIAdapter> adapter;
    HRESULT hr = dev_.as<IDXGIDevice>()->GetAdapter(adapter.put());
    if (FAILED(hr)) return lastError_ = hr;

    com_ptr<IDXGIOutput> output;
    for (UINT i = 0; adapter->EnumOutputs(i, output.put()) == S_OK; ++i, output = nullptr) {
        DXGI_OUTPUT_DESC d;
        if (FAILED(output->GetDesc(&d)) || d.Monitor != mon) continue;
        // Duplication is unreliable on rotated monitors.
        if (d.Rotation != DXGI_MODE_ROTATION_IDENTITY && d.Rotation != DXGI_MODE_ROTATION_UNSPECIFIED) {
            whyNot_ = "the monitor is rotated";
            return lastError_ = DXGI_ERROR_UNSUPPORTED;
        }
        whyNot_ = "Windows refused; on a laptop with two GPUs, set Clips and Snips to Power saving in Settings > Display > Graphics";
        // Asked for nothing else, Windows would clip an HDR picture to 8 bits itself.
        if (auto out5 = hdr ? output.try_as<IDXGIOutput5>() : nullptr) {
            const DXGI_FORMAT want = DXGI_FORMAT_R16G16B16A16_FLOAT;
            if (SUCCEEDED(out5->DuplicateOutput1(dev_.get(), 0, 1, &want, dup_.put()))) return lastError_ = S_OK;
            dup_ = nullptr;
        }
        auto out1 = output.try_as<IDXGIOutput1>();
        if (!out1) return lastError_ = DXGI_ERROR_UNSUPPORTED;
        return lastError_ = out1->DuplicateOutput(dev_.get(), dup_.put());
    }
    whyNot_ = "the monitor belongs to another GPU";
    return lastError_ = DXGI_ERROR_NOT_FOUND;  // monitor belongs to another GPU
}

void DdaCapture::stop() {
    tex_ = nullptr;
    if (dup_ && holding_) dup_->ReleaseFrame();
    holding_ = pictured_ = false;
    dup_ = nullptr;
    pointer_.visible = false;
}

// Windows leaves its pointer out of the picture and reports it separately.
// True if the recording has to show something else now.
bool DdaCapture::updatePointer(const DXGI_OUTDUPL_FRAME_INFO& info) {
    const bool was = pointer_.visible;
    if (info.LastMouseUpdateTime.QuadPart != 0) {
        pointer_.visible = info.PointerPosition.Visible != FALSE;
        if (pointer_.visible) pointer_.at = info.PointerPosition.Position;
    }
    if (info.PointerShapeBufferSize > 0) {
        shapeData_.resize(info.PointerShapeBufferSize);
        DXGI_OUTDUPL_POINTER_SHAPE_INFO si{};
        UINT need = 0;
        if (SUCCEEDED(dup_->GetFramePointerShape(UINT(shapeData_.size()), shapeData_.data(), &need, &si))) {
            pointer_.shape = decodePointer(si, shapeData_);
            ++pointer_.version;
        }
    }
    return was || pointer_.visible;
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
    const bool pointerChanged = updatePointer(info);
    out.pointer = &pointer_;
    if (info.LastPresentTime.QuadPart == 0) return pointerChanged && pictured_ ? Poll::Fresh : Poll::None;
    tex_ = res.try_as<ID3D11Texture2D>();
    if (!tex_) return Poll::None;
    D3D11_TEXTURE2D_DESC d;
    tex_->GetDesc(&d);
    if (d.Format != DXGI_FORMAT_B8G8R8A8_UNORM && d.Format != DXGI_FORMAT_R16G16B16A16_FLOAT) {
        lastError_ = DXGI_ERROR_UNSUPPORTED;
        stop();
        return Poll::Lost;
    }
    pictured_ = true;
    out.tex = tex_.get();
    out.rect = {0, 0, LONG(d.Width), LONG(d.Height)};
    return Poll::Fresh;
}

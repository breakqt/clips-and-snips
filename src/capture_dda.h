#pragma once
#include "common.h"
#include "pointer.h"

// Desktop Duplication of one monitor. Sees exclusive fullscreen.
class DdaCapture {
public:
    explicit DdaCapture(ID3D11Device* dev) { dev_.copy_from(dev); }
    ~DdaCapture() { stop(); }
    HRESULT start(HMONITOR mon, bool hdr);
    void stop();
    bool running() const { return dup_ != nullptr; }
    Poll poll(SourceFrame& out);
    HRESULT lastError() const { return lastError_; }
    const char* whyNot() const { return whyNot_; }  // after start() said NOT_FOUND or UNSUPPORTED

private:
    bool updatePointer(const DXGI_OUTDUPL_FRAME_INFO& info);

    com_ptr<ID3D11Device> dev_;
    com_ptr<IDXGIOutputDuplication> dup_;
    com_ptr<ID3D11Texture2D> tex_;
    Pointer pointer_;
    std::vector<uint8_t> shapeData_;
    bool holding_ = false, pictured_ = false;
    const char* whyNot_ = "";
    HRESULT lastError_ = S_OK;
};

#pragma once
#include "common.h"

// Desktop Duplication of one monitor. Sees exclusive fullscreen.
class DdaCapture {
public:
    explicit DdaCapture(ID3D11Device* dev) { dev_.copy_from(dev); }
    ~DdaCapture() { stop(); }
    HRESULT start(HMONITOR mon);
    void stop();
    bool running() const { return dup_ != nullptr; }
    Poll poll(SourceFrame& out);
    HRESULT lastError() const { return lastError_; }

private:
    com_ptr<ID3D11Device> dev_;
    com_ptr<IDXGIOutputDuplication> dup_;
    com_ptr<ID3D11Texture2D> tex_;
    bool holding_ = false;
    HRESULT lastError_ = S_OK;
};

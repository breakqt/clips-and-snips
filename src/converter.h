#pragma once
#include "common.h"
#include <map>
#include <utility>

// Keeps a copy of the latest captured picture and scales it (letterboxed)
// into BT.709 NV12 encoder textures, all on the GPU.
class Converter {
public:
    Converter(ID3D11Device* dev, int outW, int outH, int fps);
    void setInput(const SourceFrame& f);
    void convert(ID3D11Texture2D* nv12, UINT slice);

private:
    void rebuild(UINT w, UINT h);

    com_ptr<ID3D11Device> dev_;
    com_ptr<ID3D11DeviceContext> ctx_;
    com_ptr<ID3D11VideoDevice> vdev_;
    com_ptr<ID3D11VideoContext1> vctx_;
    com_ptr<ID3D11VideoProcessorEnumerator> enum_;
    com_ptr<ID3D11VideoProcessor> proc_;
    com_ptr<ID3D11Texture2D> input_;
    com_ptr<ID3D11VideoProcessorInputView> inView_;
    std::map<std::pair<ID3D11Texture2D*, UINT>, com_ptr<ID3D11VideoProcessorOutputView>> outViews_;
    UINT inW_ = 0, inH_ = 0;
    int outW_, outH_, fps_;
};

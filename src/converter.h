#pragma once
#include "common.h"
#include "pointer.h"
#include <map>
#include <utility>

// Keeps a copy of the latest captured picture and scales it (letterboxed)
// into BT.709 NV12 encoder textures, all on the GPU. HDR pictures become SDR
// here, and a pointer that is not in the picture yet is drawn on top.
class Converter {
public:
    Converter(ID3D11Device* dev, int outW, int outH, int fps);
    bool setInput(const SourceFrame& f);  // false = there is still no picture
    void convert(ID3D11Texture2D* nv12, UINT slice);
    ID3D11Texture2D* picture() const { return input_.get(); }  // 8-bit sRGB

private:
    void rebuild(UINT w, UINT h);
    void makeShaders();
    void draw(ID3D11PixelShader* ps, const RECT& where, const void* params, ID3D11ShaderResourceView* const* views, UINT count);
    void toneMap(const SourceFrame& f, POINT from);
    void drawPointer(const Pointer& p);
    void erasePointer();

    com_ptr<ID3D11Device> dev_;
    com_ptr<ID3D11DeviceContext> ctx_;
    com_ptr<ID3D11VideoDevice> vdev_;
    com_ptr<ID3D11VideoContext1> vctx_;
    com_ptr<ID3D11VideoProcessorEnumerator> enum_;
    com_ptr<ID3D11VideoProcessor> proc_;
    com_ptr<ID3D11Texture2D> input_;
    com_ptr<ID3D11VideoProcessorInputView> inView_;
    std::map<std::pair<ID3D11Texture2D*, UINT>, com_ptr<ID3D11VideoProcessorOutputView>> outViews_;
    com_ptr<ID3D11RenderTargetView> target_;  // of input_
    com_ptr<ID3D11VertexShader> vs_;
    com_ptr<ID3D11PixelShader> toneMapPs_, pointerPs_;
    com_ptr<ID3D11Buffer> params_;
    com_ptr<ID3D11ShaderResourceView> color_, flip_, underView_;  // the pointer, and room for what it covers
    com_ptr<ID3D11Texture2D> under_;
    uint64_t pointerVersion_ = 0;
    RECT drawn_{};  // what under_ holds; empty = no pointer in input_
    UINT inW_ = 0, inH_ = 0;
    int outW_, outH_, fps_;
};

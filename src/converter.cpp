#include "converter.h"
#include <algorithm>
#include "psPointer.h"
#include "psTonemap.h"
#include "vsFull.h"

// Laid out like Params in shaders.hlsl.
struct Params {
    POINT a{}, b{};
    float scale = 1, peak = 1, unused[2]{};
};

Converter::Converter(ID3D11Device* dev, int outW, int outH, int fps)
    : outW_(outW), outH_(outH), fps_(fps) {
    dev_.copy_from(dev);
    dev_->GetImmediateContext(ctx_.put());
    vdev_ = dev_.as<ID3D11VideoDevice>();
    vctx_ = ctx_.as<ID3D11VideoContext1>();
}

void Converter::rebuild(UINT w, UINT h) {
    outViews_.clear();
    inView_ = nullptr;
    input_ = nullptr;
    target_ = nullptr;
    drawn_ = {};
    proc_ = nullptr;
    enum_ = nullptr;

    D3D11_TEXTURE2D_DESC td{};
    td.Width = w;
    td.Height = h;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    check(dev_->CreateTexture2D(&td, nullptr, input_.put()), "Create input texture");
    check(dev_->CreateRenderTargetView(input_.get(), nullptr, target_.put()), "CreateRenderTargetView");

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{};
    cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    cd.InputFrameRate = cd.OutputFrameRate = {static_cast<UINT>(fps_), 1};
    cd.InputWidth = w;
    cd.InputHeight = h;
    cd.OutputWidth = outW_;
    cd.OutputHeight = outH_;
    cd.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
    check(vdev_->CreateVideoProcessorEnumerator(&cd, enum_.put()), "CreateVideoProcessorEnumerator");
    check(vdev_->CreateVideoProcessor(enum_.get(), 0, proc_.put()), "CreateVideoProcessor");

    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC iv{};
    iv.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    check(vdev_->CreateVideoProcessorInputView(input_.get(), enum_.get(), &iv, inView_.put()),
          "CreateVideoProcessorInputView");

    // Drivers may otherwise sharpen or denoise the picture.
    vctx_->VideoProcessorSetStreamAutoProcessingMode(proc_.get(), 0, FALSE);
    vctx_->VideoProcessorSetStreamFrameFormat(proc_.get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
    vctx_->VideoProcessorSetStreamColorSpace1(proc_.get(), 0, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
    vctx_->VideoProcessorSetOutputColorSpace1(proc_.get(), DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);

    const double scale = std::min(double(outW_) / w, double(outH_) / h);
    const int dw = std::clamp(int(w * scale + 0.5) & ~1, 2, outW_);
    const int dh = std::clamp(int(h * scale + 0.5) & ~1, 2, outH_);
    RECT dst;
    dst.left = ((outW_ - dw) / 2) & ~1;
    dst.top = ((outH_ - dh) / 2) & ~1;
    dst.right = dst.left + dw;
    dst.bottom = dst.top + dh;
    RECT src{0, 0, LONG(w), LONG(h)};
    RECT full{0, 0, outW_, outH_};
    vctx_->VideoProcessorSetStreamSourceRect(proc_.get(), 0, TRUE, &src);
    vctx_->VideoProcessorSetStreamDestRect(proc_.get(), 0, TRUE, &dst);
    vctx_->VideoProcessorSetOutputTargetRect(proc_.get(), TRUE, &full);
    D3D11_VIDEO_COLOR black{};
    black.RGBA = {0, 0, 0, 1};
    vctx_->VideoProcessorSetOutputBackgroundColor(proc_.get(), FALSE, &black);

    inW_ = w;
    inH_ = h;
}

void Converter::makeShaders() {
    if (vs_) return;
    check(dev_->CreatePixelShader(g_psTonemap, sizeof g_psTonemap, nullptr, toneMapPs_.put()), "CreatePixelShader");
    check(dev_->CreatePixelShader(g_psPointer, sizeof g_psPointer, nullptr, pointerPs_.put()), "CreatePixelShader");
    const D3D11_BUFFER_DESC bd{sizeof(Params), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    check(dev_->CreateBuffer(&bd, nullptr, params_.put()), "CreateBuffer");
    check(dev_->CreateVertexShader(g_vsFull, sizeof g_vsFull, nullptr, vs_.put()), "CreateVertexShader");
}

void Converter::draw(ID3D11PixelShader* ps, const RECT& where, const void* params, ID3D11ShaderResourceView* const* views, UINT count) {
    ctx_->UpdateSubresource(params_.get(), 0, nullptr, params, 0, 0);
    const D3D11_VIEWPORT vp{float(where.left), float(where.top), float(where.right - where.left), float(where.bottom - where.top), 0, 1};
    ID3D11RenderTargetView* rt = target_.get();
    ID3D11Buffer* cb = params_.get();
    ctx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx_->RSSetViewports(1, &vp);
    ctx_->VSSetShader(vs_.get(), nullptr, 0);
    ctx_->PSSetShader(ps, nullptr, 0);
    ctx_->PSSetConstantBuffers(0, 1, &cb);
    ctx_->PSSetShaderResources(0, count, views);
    ctx_->OMSetRenderTargets(1, &rt, nullptr);
    ctx_->Draw(3, 0);
    ctx_->ClearState();  // the captured texture must not stay in use
}

void Converter::toneMap(const SourceFrame& f, POINT from) {
    makeShaders();
    com_ptr<ID3D11ShaderResourceView> view;
    check(dev_->CreateShaderResourceView(f.tex, nullptr, view.put()), "HDR picture view");
    Params p;
    p.a = from;
    p.scale = 80 / f.white;  // 1.0 is 80 nits in Windows' linear format
    p.peak = f.peak / f.white;
    ID3D11ShaderResourceView* const v = view.get();
    draw(toneMapPs_.get(), {0, 0, LONG(inW_), LONG(inH_)}, &p, &v, 1);
}

void Converter::erasePointer() {
    if (IsRectEmpty(&drawn_)) return;
    const D3D11_BOX box{0, 0, 0, UINT(drawn_.right - drawn_.left), UINT(drawn_.bottom - drawn_.top), 1};
    ctx_->CopySubresourceRegion(input_.get(), 0, UINT(drawn_.left), UINT(drawn_.top), 0, under_.get(), 0, &box);
    drawn_ = {};
}

void Converter::drawPointer(const Pointer& p) {
    const PointerShape& s = p.shape;
    if (!p.visible || s.color.empty()) return;
    const RECT all{0, 0, LONG(inW_), LONG(inH_)}, want{p.at.x, p.at.y, p.at.x + s.width, p.at.y + s.height};
    RECT r;
    if (!IntersectRect(&r, &all, &want)) return;
    makeShaders();
    if (!under_ || pointerVersion_ != p.version) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = UINT(s.width);
        td.Height = UINT(s.height);
        td.MipLevels = td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        const auto make = [&](const uint32_t* pixels, com_ptr<ID3D11Texture2D>& tex, com_ptr<ID3D11ShaderResourceView>& view) {
            tex = nullptr;
            view = nullptr;
            const D3D11_SUBRESOURCE_DATA init{pixels, td.Width * 4, 0};
            check(dev_->CreateTexture2D(&td, pixels ? &init : nullptr, tex.put()), "Create pointer texture");
            check(dev_->CreateShaderResourceView(tex.get(), nullptr, view.put()), "Pointer view");
        };
        com_ptr<ID3D11Texture2D> color, flip;
        make(s.color.data(), color, color_);
        make(s.flip.data(), flip, flip_);
        make(nullptr, under_, underView_);
        pointerVersion_ = p.version;
    }
    const D3D11_BOX box{UINT(r.left), UINT(r.top), 0, UINT(r.right), UINT(r.bottom), 1};
    ctx_->CopySubresourceRegion(under_.get(), 0, 0, 0, 0, input_.get(), 0, &box);
    Params c;
    c.a = p.at;
    c.b = {r.left, r.top};
    ID3D11ShaderResourceView* const views[] = {color_.get(), flip_.get(), underView_.get()};
    draw(pointerPs_.get(), r, &c, views, 3);
    drawn_ = r;
}

bool Converter::setInput(const SourceFrame& f) {
    if (!f.tex) {
        if (!input_) return false;
        erasePointer();
        if (f.pointer) drawPointer(*f.pointer);
        return true;
    }
    D3D11_TEXTURE2D_DESC td;
    f.tex->GetDesc(&td);
    const LONG l = std::clamp<LONG>(f.rect.left, 0, LONG(td.Width));
    const LONG t = std::clamp<LONG>(f.rect.top, 0, LONG(td.Height));
    const LONG r = std::clamp<LONG>(f.rect.right, l, LONG(td.Width));
    const LONG b = std::clamp<LONG>(f.rect.bottom, t, LONG(td.Height));
    if (r - l < 2 || b - t < 2) return input_ != nullptr;
    if (UINT(r - l) != inW_ || UINT(b - t) != inH_) rebuild(UINT(r - l), UINT(b - t));
    if (td.Format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
        toneMap(f, {l, t});
    } else {
        D3D11_BOX box{UINT(l), UINT(t), 0, UINT(r), UINT(b), 1};
        ctx_->CopySubresourceRegion(input_.get(), 0, 0, 0, 0, f.tex, 0, &box);
    }
    drawn_ = {};
    if (f.pointer) drawPointer(*f.pointer);
    return true;
}

void Converter::convert(ID3D11Texture2D* nv12, UINT slice) {
    if (!input_) throw std::runtime_error("convert() called before any picture arrived");
    auto& view = outViews_[{nv12, slice}];
    if (!view) {
        D3D11_TEXTURE2D_DESC td;
        nv12->GetDesc(&td);
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ov{};
        if (td.ArraySize > 1) {
            ov.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2DARRAY;
            ov.Texture2DArray.FirstArraySlice = slice;
            ov.Texture2DArray.ArraySize = 1;
        } else {
            ov.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        }
        check(vdev_->CreateVideoProcessorOutputView(nv12, enum_.get(), &ov, view.put()),
              "CreateVideoProcessorOutputView");
    }
    D3D11_VIDEO_PROCESSOR_STREAM s{};
    s.Enable = TRUE;
    s.pInputSurface = inView_.get();
    check(vctx_->VideoProcessorBlt(proc_.get(), view.get(), 0, 1, &s), "VideoProcessorBlt");
}

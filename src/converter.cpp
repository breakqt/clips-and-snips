#include "converter.h"
#include <algorithm>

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

void Converter::setInput(const SourceFrame& f) {
    D3D11_TEXTURE2D_DESC td;
    f.tex->GetDesc(&td);
    const LONG l = std::clamp<LONG>(f.rect.left, 0, LONG(td.Width));
    const LONG t = std::clamp<LONG>(f.rect.top, 0, LONG(td.Height));
    const LONG r = std::clamp<LONG>(f.rect.right, l, LONG(td.Width));
    const LONG b = std::clamp<LONG>(f.rect.bottom, t, LONG(td.Height));
    if (r - l < 2 || b - t < 2) return;
    if (UINT(r - l) != inW_ || UINT(b - t) != inH_) rebuild(UINT(r - l), UINT(b - t));
    D3D11_BOX box{UINT(l), UINT(t), 0, UINT(r), UINT(b), 1};
    ctx_->CopySubresourceRegion(input_.get(), 0, 0, 0, 0, f.tex, 0, &box);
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

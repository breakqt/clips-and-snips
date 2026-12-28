#include "encoder.h"
#include "ff_log.h"
#include <algorithm>
#include <cmath>

static bool has(const std::string& s, const char* part) { return s.find(part) != std::string::npos; }

static const char* encoderFor(UINT vendor) {
    switch (vendor) {
    case 0x10DE: return "nvenc";
    case 0x1002: return "amf";
    case 0x8086: return "qsv";
    default: return nullptr;
    }
}

static int64_t autoBitrate(int w, int h, int fps, AVCodecID codec) {
    // About 30 Mbps at 1080p60, 46 at 1440p60, 85 at 4K60. AV1: 21, 32 and 59.
    return int64_t((codec == AV_CODEC_ID_AV1 ? kAv1Rate : 1) * 30e6 * std::pow(double(w) * h / (1920.0 * 1080.0), 0.75) * fps / 60.0);
}

std::vector<Encoder::Candidate> Encoder::candidates(ID3D11Device* dev, const EncoderConfig& cfg) {
    com_ptr<ID3D11Device> d;
    d.copy_from(dev);
    com_ptr<IDXGIAdapter> own;
    check(d.as<IDXGIDevice>()->GetAdapter(own.put()), "GetAdapter");
    DXGI_ADAPTER_DESC ownDesc;
    check(own->GetDesc(&ownDesc), "GetDesc");
    const char* mine = encoderFor(ownDesc.VendorId);

    if (!cfg.force.empty()) return {{cfg.force, !cfg.fromMemory && mine && has(cfg.force, mine)}};

    // H.264 hardware encoders stop at 4096 pixels wide.
    const std::string base = cfg.width > 4096 || cfg.height > 4096 ? "hevc_" : "h264_";
    std::vector<Candidate> out;
    if (mine && !cfg.prefer.empty()) out.push_back({cfg.prefer + "_" + mine, !cfg.fromMemory});
    if (mine) out.push_back({base + mine, !cfg.fromMemory});

    com_ptr<IDXGIFactory1> factory;
    check(CreateDXGIFactory1(IID_PPV_ARGS(factory.put())), "CreateDXGIFactory1");
    com_ptr<IDXGIAdapter1> a;
    for (UINT i = 0; factory->EnumAdapters1(i, a.put()) == S_OK; ++i, a = nullptr) {
        DXGI_ADAPTER_DESC1 ad;
        if (FAILED(a->GetDesc1(&ad)) || (ad.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) continue;
        const char* v = encoderFor(ad.VendorId);
        if (!v) continue;
        const std::string name = base + v;
        if (std::none_of(out.begin(), out.end(), [&](const Candidate& c) { return c.codec == name; }))
            out.push_back({name, false});
    }
    std::erase_if(out, [&](const Candidate& c) { return std::find(cfg.skip.begin(), cfg.skip.end(), c.codec) != cfg.skip.end(); });
    out.push_back({"libx264", false});
    return out;
}

// What FFmpeg holds for each AMF option after opening. It only passes set options to AMF, so
// "unset" means the driver picks the value; FFmpeg can't tell us which.
static std::string amfOptions(const AVCodecContext* x) {
    std::string out;
    for (const char* name : {"usage", "quality", "rc", "preanalysis", "preencode", "vbaq", "aq_mode",
                             "max_b_frames", "bf", "latency", "async_depth"}) {
        const AVOption* opt = av_opt_find(x->priv_data, name, nullptr, 0, 0);
        int64_t v;
        if (!opt || av_opt_get_int(x->priv_data, name, 0, &v) < 0) continue;  // differs per codec
        std::string text = v == -1 ? "unset" : std::to_string(v);
        // The numbers mean different things per codec, so prefer FFmpeg's name for them.
        for (const AVOption* k = nullptr; v != -1 && opt->unit && (k = av_opt_next(x->priv_data, k));)
            if (k->type == AV_OPT_TYPE_CONST && k->unit && !strcmp(k->unit, opt->unit) && k->default_val.i64 == v) {
                text = k->name;
                break;
            }
        // FFmpeg 9.1's av1_amf gives AMF the requested mode, then sets its own copy to cbr.
        if (x->codec_id == AV_CODEC_ID_AV1 && !strcmp(name, "rc")) text += " (FFmpeg's copy; AMF was given the requested mode)";
        out += (out.empty() ? "" : ", ") + std::string(name) + "=" + text;
    }
    return out;
}

Encoder::Encoder(ID3D11Device* dev, const EncoderConfig& cfg, const Candidate& c, const Log& log) : gpuFrames_(c.gpuFrames) {
    dev_.copy_from(dev);
    dev_->GetImmediateContext(d3dCtx_.put());
    const AVCodec* codec = avcodec_find_encoder_by_name(c.codec.c_str());
    if (!codec) throw std::runtime_error("not in this FFmpeg build");
    ctx_.reset(avcodec_alloc_context3(codec));
    pkt_.reset(av_packet_alloc());

    int w = cfg.width, h = cfg.height;
    const bool x264 = c.codec == "libx264";
    if (x264 && !cfg.fromMemory) {  // software is capped at 1080p60 to protect the game's CPU time
        const double s = std::min({1.0, 1920.0 / std::max(w, h), 1080.0 / std::min(w, h)});
        w = int(w * s);
        h = int(h * s);
    }
    w &= ~1;
    h &= ~1;

    AVCodecContext* x = ctx_.get();
    x->width = w;
    x->height = h;
    x->time_base = {cfg.every, cfg.fps};
    x->framerate = {cfg.fps, cfg.every};
    x->gop_size = std::max(1, cfg.fps / cfg.every);  // one keyframe a second, for lossless trimming
    x->max_b_frames = 0;
    x->bit_rate = cfg.bitrate ? cfg.bitrate : autoBitrate(w, h, cfg.fps, codec->id);
    x->rc_max_rate = x->bit_rate * 5 / 4;
    x->rc_buffer_size = int(std::min<int64_t>(x->bit_rate, INT_MAX));
    x->color_range = AVCOL_RANGE_MPEG;
    x->colorspace = AVCOL_SPC_BT709;
    x->color_primaries = AVCOL_PRI_BT709;
    x->color_trc = AVCOL_TRC_BT709;
    x->chroma_sample_location = AVCHROMA_LOC_LEFT;
    x->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    x->pix_fmt = AV_PIX_FMT_NV12;

    if (gpuFrames_) {
        d3dDevice_.reset(av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA));
        if (!d3dDevice_) throw std::bad_alloc();
        auto* hw = static_cast<AVD3D11VADeviceContext*>(
            reinterpret_cast<AVHWDeviceContext*>(d3dDevice_->data)->hwctx);
        hw->device = dev;
        dev->AddRef();  // released by FFmpeg
        ffcheck(av_hwdevice_ctx_init(d3dDevice_.get()), "D3D11 device");

        const bool qsv = has(c.codec, "qsv");
        AVBufferRef* devRef = d3dDevice_.get();
        if (qsv) {
            AVBufferRef* derived = nullptr;
            ffcheck(av_hwdevice_ctx_create_derived(&derived, AV_HWDEVICE_TYPE_QSV, devRef, 0), "QSV device");
            hwDevice_.reset(derived);
            devRef = derived;
        }
        hwFrames_.reset(av_hwframe_ctx_alloc(devRef));
        if (!hwFrames_) throw std::bad_alloc();
        auto* fc = reinterpret_cast<AVHWFramesContext*>(hwFrames_->data);
        fc->format = qsv ? AV_PIX_FMT_QSV : AV_PIX_FMT_D3D11;
        fc->sw_format = AV_PIX_FMT_NV12;
        fc->width = w;
        fc->height = h;
        if (qsv) fc->initial_pool_size = 32;
        else static_cast<AVD3D11VAFramesContext*>(fc->hwctx)->BindFlags = D3D11_BIND_RENDER_TARGET;
        ffcheck(av_hwframe_ctx_init(hwFrames_.get()), "GPU frame pool");

        x->pix_fmt = fc->format;
        x->sw_pix_fmt = AV_PIX_FMT_NV12;
        x->hw_device_ctx = av_buffer_ref(devRef);
        x->hw_frames_ctx = av_buffer_ref(hwFrames_.get());
    } else if (!cfg.fromMemory) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w;
        td.Height = h;
        td.MipLevels = td.ArraySize = 1;
        td.Format = DXGI_FORMAT_NV12;
        td.SampleDesc.Count = 1;
        td.BindFlags = D3D11_BIND_RENDER_TARGET;
        check(dev_->CreateTexture2D(&td, nullptr, nv12_.put()), "Create NV12 texture");
        td.BindFlags = 0;
        td.Usage = D3D11_USAGE_STAGING;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        check(dev_->CreateTexture2D(&td, nullptr, staging_.put()), "Create staging texture");
    }

    AVDictionary* o = nullptr;
    if (has(c.codec, "nvenc")) {
        av_dict_set(&o, "preset", "p4", 0);
        av_dict_set(&o, "tune", "hq", 0);
        av_dict_set(&o, "rc", "vbr", 0);
    } else if (has(c.codec, "amf")) {
        av_dict_set(&o, "usage", "transcoding", 0);
        av_dict_set(&o, "quality", "balanced", 0);
        av_dict_set(&o, "rc", "vbr_peak", 0);
    } else if (has(c.codec, "qsv")) {
        av_dict_set(&o, "preset", "medium", 0);
    } else if (x264) {
        av_dict_set(&o, "preset", "veryfast", 0);
    }
    const int r = avcodec_open2(x, codec, &o);
    const std::string unused = unusedOptions(c.codec, o);
    av_dict_free(&o);
    if (!unused.empty()) log(unused);
    ffcheck(r, "open");

    char buf[160];
    snprintf(buf, sizeof buf, "%s, %dx%d @ %.4g fps, %.0f Mbps, %s", c.codec.c_str(), w, h, av_q2d(x->framerate),
             x->bit_rate / 1e6, gpuFrames_ ? "frames stay on the GPU" : "via system memory");
    desc_ = buf;
}

// conv == nullptr leaves the picture undefined, which is fine for probing.
FfPtr<AVFrame> Encoder::newFrame(Converter* conv) {
    FfPtr<AVFrame> f(av_frame_alloc());
    if (gpuFrames_) {
        ffcheck(av_hwframe_get_buffer(ctx_->hw_frames_ctx, f.get(), 0), "GPU frame");
        if (conv) {
            FfPtr<AVFrame> mapped;
            AVFrame* d3d = f.get();
            if (f->format == AV_PIX_FMT_QSV) {
                mapped.reset(av_frame_alloc());
                mapped->format = AV_PIX_FMT_D3D11;
                ffcheck(av_hwframe_map(mapped.get(), f.get(), AV_HWFRAME_MAP_WRITE | AV_HWFRAME_MAP_OVERWRITE),
                        "map QSV frame");
                d3d = mapped.get();
            }
            conv->convert(reinterpret_cast<ID3D11Texture2D*>(d3d->data[0]),
                          static_cast<UINT>(reinterpret_cast<intptr_t>(d3d->data[1])));
        }
    } else {
        f->format = AV_PIX_FMT_NV12;
        f->width = ctx_->width;
        f->height = ctx_->height;
        ffcheck(av_frame_get_buffer(f.get(), 0), "frame buffer");
        if (!nv12_) {  // fromMemory: only probing gets here
            memset(f->data[0], 128, size_t(f->linesize[0]) * f->height);
            memset(f->data[1], 128, size_t(f->linesize[1]) * (f->height / 2));
            return f;
        }
        if (conv) conv->convert(nv12_.get(), 0);
        d3dCtx_->CopyResource(staging_.get(), nv12_.get());
        D3D11_MAPPED_SUBRESOURCE m;
        check(d3dCtx_->Map(staging_.get(), 0, D3D11_MAP_READ, 0, &m), "read back frame");
        const auto* src = static_cast<const uint8_t*>(m.pData);
        for (int y = 0; y < f->height; ++y)
            memcpy(f->data[0] + ptrdiff_t(y) * f->linesize[0], src + size_t(y) * m.RowPitch, f->width);
        src += size_t(f->height) * m.RowPitch;
        for (int y = 0; y < f->height / 2; ++y)
            memcpy(f->data[1] + ptrdiff_t(y) * f->linesize[1], src + size_t(y) * m.RowPitch, f->width);
        d3dCtx_->Unmap(staging_.get(), 0);
    }
    f->color_range = ctx_->color_range;
    f->colorspace = ctx_->colorspace;
    f->color_primaries = ctx_->color_primaries;
    f->color_trc = ctx_->color_trc;
    return f;
}

void Encoder::send(AVFrame* f, const Sink& sink) {
    auto drain = [&] {
        for (;;) {
            const int r = avcodec_receive_packet(ctx_.get(), pkt_.get());
            if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) return r;
            ffcheck(r, "encode");
            if (pkt_->dts == AV_NOPTS_VALUE) pkt_->dts = pkt_->pts;
            if (pkt_->duration <= 0) pkt_->duration = 1;
            sink(pkt_.get());
            av_packet_unref(pkt_.get());
        }
    };
    int r = avcodec_send_frame(ctx_.get(), f);
    for (int tries = 0; r == AVERROR(EAGAIN) && tries < 200; ++tries) {
        drain();
        r = avcodec_send_frame(ctx_.get(), f);
        if (r == AVERROR(EAGAIN)) Sleep(1);
    }
    ffcheck(r, "send frame");
    drain();
}

void Encoder::encode(Converter& conv, bool fresh, int64_t pts, const Sink& sink) {
    if (fresh || !last_) last_ = newFrame(&conv);
    FfPtr<AVFrame> f(av_frame_clone(last_.get()));
    if (!f) throw std::bad_alloc();
    f->pts = pts;
    send(f.get(), sink);
}

void Encoder::flush(const Sink& sink) { send(nullptr, sink); }

void Encoder::probe() {
    int packets = 0;
    const Sink count = [&](AVPacket*) { ++packets; };
    for (int i = 0; i < 10; ++i) {
        auto f = newFrame(nullptr);
        f->pts = i;
        send(f.get(), count);
    }
    flush(count);
    if (packets == 0) throw std::runtime_error("opened but produced no video");
}

std::unique_ptr<Encoder> Encoder::open(ID3D11Device* dev, const EncoderConfig& cfg, const Log& log) {
    for (const auto& c : candidates(dev, cfg)) {
        FfErrors errors;
        try {
            std::unique_ptr<Encoder>(new Encoder(dev, cfg, c, log))->probe();
            // A flushed encoder can't be reused, so open a clean one.
            std::unique_ptr<Encoder> e(new Encoder(dev, cfg, c, [](const std::string&) {}));  // the first one logged any warnings
            log("encoder: " + e->desc_);
            if (has(c.codec, "amf")) log("AMF options: " + amfOptions(e->codec()));
            return e;
        } catch (const std::exception& ex) {
            const std::string why = errors.take();  // FFmpeg's own words, such as the NVENC version it needs
            log("encoder " + c.codec + " rejected: " + ex.what() + (why.empty() ? "" : " (" + why + ")"));
        }
    }
    throw std::runtime_error("no working video encoder");
}

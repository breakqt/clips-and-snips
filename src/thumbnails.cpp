#include "thumbnails.h"
#include "media_file.h"
#include <algorithm>

Thumbnails::Thumbnails(ID3D11Device* dev, std::function<void()> wake) : wake_(std::move(wake)) {
    dev_.copy_from(dev);
    thread_ = std::thread([this] {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        loop();
    });
}

Thumbnails::~Thumbnails() {
    {
        const std::lock_guard lock(m_);
        quit_ = true;
    }
    cv_.notify_all();
    thread_.join();
}

const Thumbnail* Thumbnails::find(const std::wstring& key) {
    const std::lock_guard lock(m_);
    const auto t = done_.find(key);
    return t == done_.end() ? nullptr : &t->second;  // never removed, so it stays valid
}

void Thumbnails::want(std::vector<std::pair<std::wstring, std::filesystem::path>> list) {
    const std::lock_guard lock(m_);
    wanted_ = std::move(list);
    if (!wanted_.empty()) cv_.notify_all();
}

void Thumbnails::loop() {
    for (;;) {
        std::pair<std::wstring, std::filesystem::path> job;
        {
            std::unique_lock lock(m_);
            cv_.wait(lock, [&] {
                std::erase_if(wanted_, [&](const auto& w) { return done_.contains(w.first); });
                return quit_ || !wanted_.empty();
            });
            if (quit_) return;
            job = wanted_.front();
        }
        Thumbnail t;
        try {
            t = make(job.second);
        } catch (const std::exception&) {
        }
        {
            const std::lock_guard lock(m_);
            done_[job.first] = t;
        }
        wake_();
    }
}

Thumbnail Thumbnails::make(const std::filesystem::path& path) {
    MediaFile file(path);
    Thumbnail out;
    out.seconds = file.duration();
    const int stream = file.video()->index;
    file.select({stream});
    file.seek(stream, file.duration() / 2);

    const AVCodec* codec = avcodec_find_decoder(file.video()->codecpar->codec_id);
    if (!codec) throw std::runtime_error("no decoder");
    FfPtr<AVCodecContext> dec(avcodec_alloc_context3(codec));
    FfPtr<AVFrame> f(av_frame_alloc());
    FfPtr<AVPacket> pkt(av_packet_alloc());
    if (!dec || !f || !pkt) throw std::bad_alloc();
    ffcheck(avcodec_parameters_to_context(dec.get(), file.video()->codecpar), "video parameters");
    dec->thread_count = 1;  // one keyframe is all it decodes
    ffcheck(avcodec_open2(dec.get(), codec, nullptr), "open video decoder");
    for (int r = AVERROR(EAGAIN); r != 0;) {
        if (quit_) throw std::runtime_error("closing");
        const bool more = file.read(pkt.get());
        avcodec_send_packet(dec.get(), more ? pkt.get() : nullptr);
        av_packet_unref(pkt.get());
        r = avcodec_receive_frame(dec.get(), f.get());
        if (r != 0 && !more) throw std::runtime_error("no picture");
    }
    const bool planar = f->format == AV_PIX_FMT_YUV420P || f->format == AV_PIX_FMT_YUVJ420P;
    if (!planar && f->format != AV_PIX_FMT_NV12) throw std::runtime_error("no preview for this kind of video");

    // Fitted inside, black around it. 4x4 points per pixel is plenty at this size.
    std::vector<uint32_t> px(size_t(kWidth) * kHeight, 0xFF000000u);
    const double scale = std::min(double(kWidth) / f->width, double(kHeight) / f->height);
    const int w = std::clamp(int(f->width * scale + 0.5), 1, kWidth), h = std::clamp(int(f->height * scale + 0.5), 1, kHeight);
    const int left = (kWidth - w) / 2, top = (kHeight - h) / 2;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            int sum[3]{};
            for (int j = 0; j < 4; ++j)
                for (int i = 0; i < 4; ++i) {
                    const int sx = int((int64_t(x) * 4 + i) * f->width / (int64_t(w) * 4));
                    const int sy = int((int64_t(y) * 4 + j) * f->height / (int64_t(h) * 4));
                    sum[0] += f->data[0][ptrdiff_t(sy) * f->linesize[0] + sx];
                    const uint8_t* c = f->data[1] + ptrdiff_t(sy / 2) * f->linesize[1];
                    sum[1] += planar ? c[sx / 2] : c[sx / 2 * 2];
                    sum[2] += planar ? f->data[2][ptrdiff_t(sy / 2) * f->linesize[2] + sx / 2] : c[sx / 2 * 2 + 1];
                }
            // BT.709, video range, as the recorder writes it.
            const float l = 1.1644f * (float(sum[0]) / 16 - 16), u = float(sum[1]) / 16 - 128, v = float(sum[2]) / 16 - 128;
            const auto byte = [](float c) { return uint32_t(std::clamp(c + 0.5f, 0.f, 255.f)); };
            px[size_t(top + y) * kWidth + left + x] = 0xFF000000u | byte(l + 1.7927f * v) |
                byte(l - 0.2132f * u - 0.5329f * v) << 8 | byte(l + 2.1124f * u) << 16;
        }
    D3D11_TEXTURE2D_DESC d{};
    d.Width = kWidth;
    d.Height = kHeight;
    d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_IMMUTABLE;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    const D3D11_SUBRESOURCE_DATA data{px.data(), kWidth * 4, 0};
    com_ptr<ID3D11Texture2D> tex;
    check(dev_->CreateTexture2D(&d, &data, tex.put()), "create thumbnail");
    check(dev_->CreateShaderResourceView(tex.get(), nullptr, out.image.put()), "create thumbnail");
    return out;
}

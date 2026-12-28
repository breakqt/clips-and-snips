#pragma once
#include "common.h"
#include "converter.h"
#include "ff.h"
#include <functional>
#include <vector>

struct EncoderConfig {
    int width = 0, height = 0, fps = 60;
    int every = 1;        // for an export that keeps every so many frames: the rate is fps / every
    int64_t bitrate = 0;  // 0 = pick from size and fps
    std::string force;    // e.g. "libx264"; empty = auto-detect
    std::string prefer;   // e.g. "av1": tried first on the game's GPU, then the usual order
    std::vector<std::string> skip;  // e.g. "h264_nvenc": passed over when auto-detecting; x264 never is
    bool fromMemory = false;  // for an export: pictures come as NV12 in system memory, and x264 isn't capped
};

class Encoder {
public:
    using Sink = std::function<void(AVPacket*)>;
    using Log = std::function<void(const std::string&)>;

    // Test-encodes each candidate on this PC and returns the first that works. The log says which, and why others didn't.
    static std::unique_ptr<Encoder> open(ID3D11Device* dev, const EncoderConfig& cfg, const Log& log);

    // fresh = convert the newest picture; otherwise repeat the previous one.
    void encode(Converter& conv, bool fresh, int64_t pts, const Sink& sink);
    // With fromMemory instead: an NV12 picture of the encoder's size, its pts set; nullptr at the end.
    void encode(AVFrame* picture, const Sink& sink) { send(picture, sink); }
    void flush(const Sink& sink);

    const AVCodecContext* codec() const { return ctx_.get(); }
    int width() const { return ctx_->width; }
    int height() const { return ctx_->height; }

private:
    struct Candidate {
        std::string codec;
        bool gpuFrames;  // false = go through system memory (x264, or a different GPU)
    };
    static std::vector<Candidate> candidates(ID3D11Device* dev, const EncoderConfig& cfg);
    Encoder(ID3D11Device* dev, const EncoderConfig& cfg, const Candidate& c, const Log& log);
    FfPtr<AVFrame> newFrame(Converter* conv);
    void send(AVFrame* f, const Sink& sink);
    void probe();

    com_ptr<ID3D11Device> dev_;
    com_ptr<ID3D11DeviceContext> d3dCtx_;
    com_ptr<ID3D11Texture2D> nv12_, staging_;  // system-memory path only
    FfPtr<AVBufferRef> d3dDevice_, hwDevice_, hwFrames_;
    FfPtr<AVCodecContext> ctx_;
    FfPtr<AVFrame> last_;
    FfPtr<AVPacket> pkt_;
    bool gpuFrames_;
    std::string desc_;
};

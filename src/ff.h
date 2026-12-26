#pragma once
#include "common.h"  // d3d11.h must come in before FFmpeg's extern "C" block
#pragma warning(push, 0)
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>
}
#pragma warning(pop)
#include <memory>
#include <stdexcept>
#include <string>

inline int ffcheck(int r, const char* what) {
    if (r < 0) {
        char err[AV_ERROR_MAX_STRING_SIZE] = "";
        av_strerror(r, err, sizeof err);
        throw std::runtime_error(std::string(what) + ": " + err);
    }
    return r;
}

struct FfFree {
    void operator()(AVCodecContext* p) const { avcodec_free_context(&p); }
    void operator()(AVFrame* p) const { av_frame_free(&p); }
    void operator()(AVPacket* p) const { av_packet_free(&p); }
    void operator()(AVCodecParameters* p) const { avcodec_parameters_free(&p); }
    void operator()(AVBufferRef* p) const { av_buffer_unref(&p); }
    void operator()(SwsContext* p) const { sws_free_context(&p); }
};
template <class T> using FfPtr = std::unique_ptr<T, FfFree>;

// The part of H.264's bitrate that AV1 gets for the same picture. Measured with SVT-AV1 on a
// League clip, where it still scored above x264; for the GPU encoders it is a guess.
constexpr double kAv1Rate = 0.7;

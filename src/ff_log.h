#pragma once
#include "ff.h"
#include <cstdarg>

// Collects the errors FFmpeg logs on this thread for as long as it exists. They still go where they went before.
class FfErrors {
public:
    FfErrors();
    ~FfErrors();
    FfErrors(const FfErrors&) = delete;
    FfErrors& operator=(const FfErrors&) = delete;
    std::string take();  // on one line; empty if there were none

private:
    friend void ffLogCallback(void*, int, const char*, va_list);
    FfErrors* outer_;
    std::string text_;
};

// Where FFmpeg's messages go. Instead of av_log_set_callback, which would cut FfErrors off.
using FfLogTarget = void (*)(void*, int, const char*, va_list);
void ffLogTo(FfLogTarget target);

// The options avcodec_open2 left over because the encoder doesn't know them, as a warning. Empty if there are none.
std::string unusedOptions(const std::string& codec, const AVDictionary* left);

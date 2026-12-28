#include "ff_log.h"
#include <atomic>
#include <utility>

static std::atomic<FfLogTarget> g_target{av_log_default_callback};
static thread_local FfErrors* t_errors = nullptr;

void ffLogCallback(void* from, int level, const char* format, va_list args) {
    if (t_errors && level <= AV_LOG_ERROR) {
        va_list again;
        va_copy(again, args);
        char buf[512];
        vsnprintf(buf, sizeof buf, format, again);
        va_end(again);
        t_errors->text_ += buf;
    }
    g_target.load()(from, level, format, args);
}

void ffLogTo(FfLogTarget target) {
    g_target = target;
    av_log_set_callback(ffLogCallback);
}

FfErrors::FfErrors() : outer_(std::exchange(t_errors, this)) { av_log_set_callback(ffLogCallback); }
FfErrors::~FfErrors() { t_errors = outer_; }

std::string FfErrors::take() {
    std::string s = std::exchange(text_, {});
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
    for (size_t at; (at = s.find('\n')) != s.npos;) s.replace(at, 1, "; ");
    return s;
}

std::string unusedOptions(const std::string& codec, const AVDictionary* left) {
    std::string out;
    for (const AVDictionaryEntry* e = nullptr; (e = av_dict_iterate(left, e));)
        out += (out.empty() ? "" : ", ") + std::string(e->key) + "=" + e->value;
    return out.empty() ? out : "WARNING: " + codec + " ignored unknown options: " + out;
}

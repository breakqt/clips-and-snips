#include "chime.h"
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>
#include <windows.h>
#include <mmsystem.h>

static std::vector<char> tones(double first, double second) {
    constexpr int kRate = 48000, kNote = kRate / 10, kFrames = 2 * kNote + kRate / 10;
    std::vector<int16_t> pcm(kFrames);
    for (int i = 0; i < kFrames; ++i) {
        const bool late = i >= kNote;
        const double t = double(late ? i - kNote : i) / kRate;
        const double envelope = std::fmin(t / 0.004, 1.0) * std::exp(-t * (late ? 22 : 14)) *
                                std::fmin(double((late ? kFrames : kNote) - i) / (kRate * 0.004), 1.0);
        pcm[size_t(i)] = int16_t(32767 * 0.16 * envelope * std::sin(6.283185307 * (late ? second : first) * t));
    }
    struct Header {
        char riff[4] = {'R', 'I', 'F', 'F'};
        uint32_t size;
        char wave[8] = {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '};
        uint32_t fmtSize = 16;
        uint16_t format = 1, channels = 1;
        uint32_t rate = kRate, bytesPerSecond = kRate * 2;
        uint16_t align = 2, bits = 16;
        char data[4] = {'d', 'a', 't', 'a'};
        uint32_t dataSize;
    } h;
    static_assert(sizeof(Header) == 44);
    h.dataSize = uint32_t(pcm.size() * 2);
    h.size = h.dataSize + 36;
    std::vector<char> wav(sizeof h + h.dataSize);
    memcpy(wav.data(), &h, sizeof h);
    memcpy(wav.data() + sizeof h, pcm.data(), h.dataSize);
    return wav;
}

static void play(const std::vector<char>& wav) {
    PlaySoundW(reinterpret_cast<LPCWSTR>(wav.data()), nullptr, SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
}

// Static: the sound must outlive the call while it plays.
void playSaved() {
    static const auto wav = tones(880, 1320);
    play(wav);
}

void playFailed() {
    static const auto wav = tones(330, 220);
    play(wav);
}

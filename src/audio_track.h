#pragma once
#include "audio_wasapi.h"
#include "ff.h"
#include "mic_balance.h"
#include "pause_clock.h"
#include "ring_buffer.h"
#include "track_volume.h"
#include <optional>
#include <thread>

struct AudioSource {
    enum Kind { System, Game, Discord, DefaultMic, NamedMic } kind = System;
    DWORD pid = 0;         // Game
    std::wstring mic;      // NamedMic: part of its name
    DWORD (*find)() = findDiscord;  // Discord: its process now, 0 = not running
    std::string title() const {
        return kind == System ? "System audio" : kind == Game ? "Game" : kind == Discord ? "Discord" : "Microphone";
    }
};

// One audio track: a device, its place on the video's clock, an AAC encoder,
// and a thread. Losing the device affects nothing outside this object; the
// track carries on with silence until the right device is back.
class AudioTrack {
public:
    using Log = std::function<void(const std::string&)>;
    using Sink = std::function<void(AVPacket*)>;  // called on the track's thread

    // `notice` is told, on the track's thread, if the track fails for good or Windows can't capture a single app.
    AudioTrack(AudioSource src, const AudioDevices& devices, int64_t bitrate, Log log, Log notice = {});
    ~AudioTrack() { stop(0); }

    void keep(int seconds);           // buffer this much instead of using a sink
    RingBuffer& ring() { return *ring_; }
    void start(double t0, Sink sink = {});  // t0 = time of video frame 0, nowSec() clock
    void stop(double length);         // finishes the track at this many seconds, pauses not counted
    // Sound from between the two is left out; the video's clock must do the same.
    void pause(double now) { clock_.pause(now); }
    void resume(double now) { clock_.resume(now); }
    void setVolume(float v) { volume_.set(v); }
    float takePeak() { return volume_.takePeak(); }  // loudest sample since the last call, 0 to 1

    const AVCodecContext* codec() const { return enc_.get(); }
    std::string title() const { return src_.title(); }
    int64_t reached() const { return reached_; }  // encoded up to here, 48 kHz ticks
    int opens() const { return opens_; }
    bool slept() const { return slept_; }  // the PC slept, and this track ended there
    std::string status() const;

private:
    void run();
    void loop();
    void openInput(double now);
    void closeInput(const std::string& why);
    AudioDevice wanted();
    void addSamples(const float* stereo, int frames);
    void encode(AVFrame* f);

    AudioSource src_;
    const AudioDevices& devices_;
    Log log_, notice_;
    Sink sink_;
    std::optional<RingBuffer> ring_;
    AudioTimeline timeline_;
    MicBalance balance_;  // microphones only
    TrackVolume volume_;
    PauseClock clock_;

    FfPtr<AVCodecContext> enc_;
    FfPtr<AVFrame> frame_;
    FfPtr<AVPacket> pkt_;
    int filled_ = 0;
    int64_t framePts_ = 0;

    std::unique_ptr<WasapiInput> in_;
    winrt::handle process_;  // Discord's, while its sound is captured
    int appFails_ = 0;       // in a row, to capture a single app
    std::wstring openId_, pinnedId_, pinnedName_;
    std::string lastProblem_;
    unsigned seenChanges_ = 0;
    double nextOpen_ = 0, lastData_ = 0;

    std::thread thread_;
    std::atomic<double> end_{1e300};
    std::atomic<int64_t> reached_{0};
    std::atomic<double> error_{0}, silence_{0};
    std::atomic<int> opens_{0};
    std::atomic<bool> live_{false}, slept_{false};
};

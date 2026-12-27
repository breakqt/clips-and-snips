#pragma once
#include "media_file.h"
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

// Plays one clip. The sound card is the clock and the video follows it.
// Everything public is called from the window's thread.
class Player {
public:
    struct Track {
        std::string title;
        // The whole clip, 48 kHz stereo, silence until decoded. From calloc: it takes up memory only as it is filled.
        struct Free {
            void operator()(int16_t* p) const { free(p); }
        };
        std::unique_ptr<int16_t[], Free> pcm;
        int64_t length = 0;             // samples in it
        std::atomic<int64_t> ready{0};  // samples decoded so far
        std::atomic<bool> muted{false};
        std::atomic<float> volume{1};   // 1 = as recorded; exports follow it too
        std::vector<uint8_t> peaks;     // for the window only: see updatePeaks()
    };

    // wake is called from other threads when there is something new to draw.
    Player(ID3D11Device* dev, const std::filesystem::path& file, std::function<void()> wake);
    ~Player();

    double duration() const { return info_.duration(); }
    double frameTime() const { return info_.frameTime(); }
    int frameRate() const { return frameRate_; }
    int64_t videoRate(double from, double to) const { return info_.videoRate(from, to); }
    AVCodecID codec() const { return info_.video()->codecpar->codec_id; }
    const std::vector<double>& keyframes() const { return keyframes_; }
    std::deque<Track>& tracks() { return tracks_; }

    // Playback only, 0 to 1. The meters and exports ignore it.
    void setVolume(float v) { gain_ = v * v; }  // squared: closer to how loudness is heard

    // Peak at t in dBFS, falling 40 dB a second after a loud moment.
    static constexpr float kQuiet = -60;
    float level(size_t track, double t) const;

    // Brings each track's peaks up to what is decoded: the loudest sample, 255 = full scale,
    // of every 1/kPeakRate s, without the track's volume.
    static constexpr int kPeakRate = 200;
    void updatePeaks();

    void play(double stopAt);
    void pause();
    void seek(double t);
    bool playing();
    double position();             // the picture's time when paused
    std::pair<double, double> shownFrame();  // from, to

    // Moves on to the picture that is due. True if it changed.
    bool update();
    double untilNext();  // seconds until update() has the next picture; a large number if that isn't known
    ID3D11Texture2D* picture() const { return shown_ ? shown_->tex.get() : nullptr; }  // NV12
    SIZE size() const { return size_; }
    std::string error();

private:
    struct Frame {
        com_ptr<ID3D11Texture2D> tex;
        double from = 0, to = 0;
        bool jump = false;  // first one after a seek: due at once
    };
    void videoLoop();
    void audioLoop();
    void loadAudio();
    void guard(void (Player::*f)());
    double now() const;  // with m_ held
    void copyPicture(const AVFrame* f, Frame& out);

    com_ptr<ID3D11Device> dev_;
    com_ptr<ID3D11DeviceContext> ctx_;
    std::filesystem::path file_;
    std::function<void()> wake_;
    MediaFile info_;
    std::vector<double> keyframes_;
    int frameRate_ = 60;
    std::deque<Track> tracks_;
    std::atomic<float> gain_{1};
    SIZE size_{};
    std::vector<uint8_t> upload_;
    std::unique_ptr<Frame> shown_;

    std::mutex m_;  // guards everything below
    std::condition_variable video_, audio_;
    std::atomic<bool> quit_{false};
    std::deque<std::unique_ptr<Frame>> queue_;
    std::vector<std::unique_ptr<Frame>> free_;
    bool seekWanted_ = true, seeking_ = false;
    double target_ = 0;
    bool playing_ = false;
    double pos_ = 0, clockAt_ = 0, stopAt_ = 0;  // playing at pos_ since clockAt_ (0 = not started yet)
    uint64_t change_ = 0;  // counts seeks, plays and pauses
    std::string error_;

    std::thread videoThread_, audioThread_, loadThread_;
};

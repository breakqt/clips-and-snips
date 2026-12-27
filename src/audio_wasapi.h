#pragma once
#include "audio_timeline.h"
#include "common.h"
#include <atomic>
#include <audioclient.h>
#include <functional>
#include <memory>
#include <mmdeviceapi.h>
#include <string>
#include <vector>

struct AudioDevice {
    com_ptr<IMMDevice> dev;
    std::wstring id, name;
    explicit operator bool() const { return dev != nullptr; }
};

// The PC's sound devices, plus a counter that moves whenever Windows reports
// that one came, went or became the default. Virtual so a test can move the
// default device without changing this PC's settings.
class AudioDevices {
public:
    AudioDevices();
    virtual ~AudioDevices();
    AudioDevices(const AudioDevices&) = delete;
    AudioDevices& operator=(const AudioDevices&) = delete;

    virtual unsigned changes() const { return *changes_; }
    virtual AudioDevice defaultDevice(EDataFlow flow) const;  // empty if there is none
    virtual std::vector<AudioDevice> microphones() const;     // connected ones only

private:
    com_ptr<IMMDeviceEnumerator> enum_;
    com_ptr<IMMNotificationClient> client_;
    std::shared_ptr<std::atomic<unsigned>> changes_;
};

struct RunningProcess {
    DWORD pid, parent;
    std::wstring exe;
};
// The Discord process (or PTB, or Canary) that started its others; 0 if there is none.
DWORD rootDiscord(const std::vector<RunningProcess>& all);
DWORD findDiscord();  // among what runs now

// One open WASAPI stream. Shared mode, so it never takes a device from a game.
class WasapiInput {
public:
    // data is nullptr for silence. time is on the nowSec() clock; exact = false
    // means the driver gave no usable timestamp and time is only an estimate.
    using Sink = std::function<void(const float* data, int frames, const AudioFormat& f, double time, bool exact)>;

    static std::unique_ptr<WasapiInput> device(const AudioDevice& d, bool loopback);
    static std::unique_ptr<WasapiInput> process(DWORD pid);  // this process and its children
    ~WasapiInput();

    HRESULT read(const Sink& sink);  // everything waiting; failure = reopen

private:
    WasapiInput() = default;
    com_ptr<IAudioClient> client_;
    com_ptr<IAudioCaptureClient> capture_;
    winrt::handle event_;
    AudioFormat fmt_;
};

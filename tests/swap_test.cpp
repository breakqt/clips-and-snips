// Hot-swap on this PC's real devices, driven by a pretend device list so no
// Windows setting changes. Needs a playback device and a microphone. 13 s.
#include "../src/audio_track.h"
#include <mutex>
#include <set>

static int g_failed = 0;
#define CHECK(x) \
    do { if (!(x)) { printf("FAILED line %d: %s\n", __LINE__, #x); ++g_failed; } } while (0)

struct FakeDevices : AudioDevices {
    mutable std::mutex m;
    AudioDevice render;
    bool micThere = true;
    std::atomic<unsigned> n{0};
    unsigned changes() const override { return n; }
    AudioDevice defaultDevice(EDataFlow f) const override {
        std::lock_guard l(m);
        return f == eRender ? render : AudioDevices::defaultDevice(f);
    }
    std::vector<AudioDevice> microphones() const override {
        std::lock_guard l(m);
        return micThere ? AudioDevices::microphones() : std::vector<AudioDevice>{};
    }
    void set(AudioDevice r, bool mic) {
        { std::lock_guard l(m); render = std::move(r); micThere = mic; }
        ++n;
    }
};

// Unbroken from the first packet to the last, and as long as it should be.
static void whole(AudioTrack& t, double seconds) {
    PacketView p;
    int64_t want = INT64_MIN, packets = 0;
    CHECK(t.ring().beginRead());
    for (; t.ring().next(p); ++packets) {
        CHECK(want == INT64_MIN || p.pts == want);
        want = p.pts + p.duration;
    }
    t.ring().endRead();
    printf("%s, %lld packets, ends at %.3f s\n", t.status().c_str(), (long long)packets, double(want) / 48000);
    CHECK(want >= int64_t(seconds * 48000) && want < int64_t((seconds + 0.1) * 48000));
}

int main() {
    winrt::init_apartment();
    const double t0 = nowSec();
    const auto log = [&](const std::string& s) { printf("[%5.2f] %s\n", nowSec() - t0, s.c_str()); };
    FakeDevices d;
    const AudioDevice speakers = d.AudioDevices::defaultDevice(eRender);
    com_ptr<IMMDeviceEnumerator> en;
    com_ptr<IMMDeviceCollection> all;
    check(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(en.put())), "devices");
    check(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, all.put()), "devices");
    AudioDevice other = speakers;
    UINT count = 0;
    all->GetCount(&count);
    for (UINT i = 0; i < count; ++i) {
        com_ptr<IMMDevice> dev;
        LPWSTR id = nullptr;
        if (FAILED(all->Item(i, dev.put())) || FAILED(dev->GetId(&id))) continue;
        if (speakers.id != id) other = {dev, id, L"second playback device"};
        CoTaskMemFree(id);
    }
    const auto mics = d.microphones();
    if (!speakers || mics.empty() || other.id == speakers.id) {
        puts("needs two playback devices and a microphone");
        return 2;
    }
    d.set(speakers, true);
    AudioSource named{AudioSource::NamedMic, 0, mics[0].name};
    AudioTrack system({AudioSource::System}, d, 192000, log), mic({AudioSource::DefaultMic}, d, 128000, log),
        chosen(named, d, 128000, log);
    for (AudioTrack* t : {&system, &mic, &chosen}) { t->keep(30); t->start(t0); }

    Sleep(3000);
    d.set({}, true);  // playback device unplugged
    Sleep(2000);
    CHECK(system.opens() == 1 && mic.opens() == 1 && chosen.opens() == 1);
    d.set(other, false);  // another becomes the default; the chosen mic goes away
    Sleep(3000);
    CHECK(system.opens() == 2 && mic.opens() == 1 && chosen.opens() == 1);
    d.set(speakers, true);  // everything back
    Sleep(3000);
    d.set(speakers, true);  // a change that concerns nobody
    Sleep(2000);
    for (AudioTrack* t : {&system, &mic, &chosen}) t->stop(13);
    CHECK(system.opens() == 3 && mic.opens() == 1 && chosen.opens() == 2);
    for (AudioTrack* t : {&system, &mic, &chosen}) whole(*t, 13);
    puts(g_failed ? "FAILED" : "swap test passed");
    return g_failed != 0;
}

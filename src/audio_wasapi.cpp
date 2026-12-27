#include <initguid.h>
#include "audio_wasapi.h"
#include <audioclientactivationparams.h>
#include <cmath>
#include <functiondiscoverykeys_devpkey.h>
#include <ks.h>
#include <ksmedia.h>
#include <algorithm>
#include <propidl.h>
#include <tlhelp32.h>

namespace {

// Windows calls these on its own threads and forbids device calls from inside,
// so they only raise a flag. The track threads work out what changed.
struct Notifier : winrt::implements<Notifier, IMMNotificationClient> {
    explicit Notifier(std::shared_ptr<std::atomic<unsigned>> c) : changes(std::move(c)) {}
    HRESULT bump() {
        ++*changes;
        return S_OK;
    }
    HRESULT __stdcall OnDeviceStateChanged(LPCWSTR, DWORD) noexcept override { return bump(); }
    HRESULT __stdcall OnDeviceAdded(LPCWSTR) noexcept override { return bump(); }
    HRESULT __stdcall OnDeviceRemoved(LPCWSTR) noexcept override { return bump(); }
    HRESULT __stdcall OnDefaultDeviceChanged(EDataFlow, ERole, LPCWSTR) noexcept override { return bump(); }
    HRESULT __stdcall OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) noexcept override { return S_OK; }
    std::shared_ptr<std::atomic<unsigned>> changes;
};

struct Activation : winrt::implements<Activation, IActivateAudioInterfaceCompletionHandler> {
    winrt::handle done{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    HRESULT __stdcall ActivateCompleted(IActivateAudioInterfaceAsyncOperation*) noexcept override {
        SetEvent(done.get());
        return S_OK;
    }
};

AudioDevice describe(com_ptr<IMMDevice> dev) {
    AudioDevice d;
    LPWSTR id = nullptr;
    check(dev->GetId(&id), "device id");
    d.id = id;
    CoTaskMemFree(id);
    com_ptr<IPropertyStore> props;
    PROPVARIANT v;
    PropVariantInit(&v);
    if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, props.put())) &&
        SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &v)) && v.vt == VT_LPWSTR)
        d.name = v.pwszVal;
    PropVariantClear(&v);
    d.dev = std::move(dev);
    return d;
}

constexpr REFERENCE_TIME kBuffer = 5'000'000;  // 0.5 s of slack if this thread is starved

WAVEFORMATEX stereoFloat() {
    WAVEFORMATEX w{};
    w.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
    w.nChannels = 2;
    w.nSamplesPerSec = AudioTimeline::kRate;
    w.wBitsPerSample = 32;
    w.nBlockAlign = 8;
    w.nAvgBytesPerSec = w.nSamplesPerSec * w.nBlockAlign;
    return w;
}

}  // namespace

AudioDevices::AudioDevices() : changes_(std::make_shared<std::atomic<unsigned>>(0u)) {
    check(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(enum_.put())),
          "audio device list");
    client_ = winrt::make<Notifier>(changes_);
    check(enum_->RegisterEndpointNotificationCallback(client_.get()), "audio device notifications");
}

AudioDevices::~AudioDevices() { enum_->UnregisterEndpointNotificationCallback(client_.get()); }

AudioDevice AudioDevices::defaultDevice(EDataFlow flow) const {
    com_ptr<IMMDevice> d;
    const HRESULT hr = enum_->GetDefaultAudioEndpoint(flow, eConsole, d.put());
    if (hr == HRESULT_FROM_WIN32(ERROR_NOT_FOUND)) return {};
    check(hr, "default audio device");
    return describe(d);
}

std::vector<AudioDevice> AudioDevices::microphones() const {
    com_ptr<IMMDeviceCollection> all;
    check(enum_->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, all.put()), "microphone list");
    UINT n = 0;
    check(all->GetCount(&n), "microphone list");
    std::vector<AudioDevice> out;
    for (UINT i = 0; i < n; ++i) {
        com_ptr<IMMDevice> d;
        if (SUCCEEDED(all->Item(i, d.put()))) out.push_back(describe(d));
    }
    return out;
}

std::unique_ptr<WasapiInput> WasapiInput::device(const AudioDevice& d, bool loopback) {
    std::unique_ptr<WasapiInput> in(new WasapiInput);
    check(d.dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, in->client_.put_void()), "open audio device");
    WAVEFORMATEX* mix = nullptr;
    check(in->client_->GetMixFormat(&mix), "audio format");
    const std::unique_ptr<WAVEFORMATEX, decltype(&CoTaskMemFree)> freeMix(mix, CoTaskMemFree);

    DWORD flags = loopback ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0;
    WAVEFORMATEX own = stereoFloat();
    const WAVEFORMATEX* use = mix;
    const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(mix);
    const bool extended = mix->wFormatTag == WAVE_FORMAT_EXTENSIBLE && mix->cbSize >= 22;
    const bool isFloat = mix->wBitsPerSample == 32 &&
                         (mix->wFormatTag == WAVE_FORMAT_IEEE_FLOAT ||
                          (extended && ext->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT));
    if (isFloat) {
        in->fmt_ = {int(mix->nSamplesPerSec), mix->nChannels, extended ? uint32_t(ext->dwChannelMask) : 0u};
    } else {  // the Windows mixer is normally float; if not, let Windows convert
        use = &own;
        flags |= AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
    }
    check(in->client_->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, kBuffer, 0, use, nullptr), "start audio device");
    check(in->client_->GetService(IID_PPV_ARGS(in->capture_.put())), "audio capture");
    check(in->client_->Start(), "start audio capture");
    return in;
}

std::unique_ptr<WasapiInput> WasapiInput::process(DWORD pid) {
    AUDIOCLIENT_ACTIVATION_PARAMS p{};
    p.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
    p.ProcessLoopbackParams.TargetProcessId = pid;
    p.ProcessLoopbackParams.ProcessLoopbackMode = PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;
    PROPVARIANT v{};  // borrows p, so it must not be cleared
    v.vt = VT_BLOB;
    v.blob.cbSize = sizeof p;
    v.blob.pBlobData = reinterpret_cast<BYTE*>(&p);

    auto handler = winrt::make_self<Activation>();
    com_ptr<IActivateAudioInterfaceAsyncOperation> op;
    check(ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, __uuidof(IAudioClient), &v,
                                      handler.get(), op.put()),
          "app audio capture");
    if (WaitForSingleObject(handler->done.get(), 5000) != WAIT_OBJECT_0)
        throw std::runtime_error("app audio capture did not respond");
    HRESULT result = E_FAIL;
    com_ptr<::IUnknown> unk;
    check(op->GetActivateResult(&result, unk.put()), "app audio capture");
    check(result, "app audio capture");

    std::unique_ptr<WasapiInput> in(new WasapiInput);
    in->client_ = unk.as<IAudioClient>();
    const WAVEFORMATEX w = stereoFloat();  // this virtual device has no format of its own
    check(in->client_->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                  AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                                      AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                  kBuffer, 0, &w, nullptr),
          "start app audio capture");
    in->event_.attach(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    check(in->client_->SetEventHandle(in->event_.get()), "app audio capture event");
    check(in->client_->GetService(IID_PPV_ARGS(in->capture_.put())), "app audio capture");
    check(in->client_->Start(), "start app audio capture");
    return in;
}

DWORD rootDiscord(const std::vector<RunningProcess>& all) {
    const auto isDiscord = [](const RunningProcess& p) {
        for (const auto* name : {L"Discord.exe", L"DiscordPTB.exe", L"DiscordCanary.exe"})
            if (!_wcsicmp(p.exe.c_str(), name)) return true;
        return false;
    };
    for (const auto& p : all)
        if (isDiscord(p) && std::none_of(all.begin(), all.end(), [&](const RunningProcess& q) {
                return q.pid == p.parent && q.pid != p.pid && isDiscord(q);
            }))
            return p.pid;
    return 0;
}

DWORD findDiscord() {
    const winrt::file_handle snap(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    if (!snap) return 0;
    std::vector<RunningProcess> all;
    PROCESSENTRY32W e{};
    e.dwSize = sizeof e;
    for (BOOL more = Process32FirstW(snap.get(), &e); more; more = Process32NextW(snap.get(), &e))
        all.push_back({e.th32ProcessID, e.th32ParentProcessID, e.szExeFile});
    return rootDiscord(all);
}

WasapiInput::~WasapiInput() {
    if (client_) client_->Stop();
}

HRESULT WasapiInput::read(const Sink& sink) {
    for (;;) {
        UINT32 next = 0;
        HRESULT hr = capture_->GetNextPacketSize(&next);
        if (FAILED(hr) || next == 0) return hr;
        BYTE* data = nullptr;
        UINT32 frames = 0;
        DWORD flags = 0;
        UINT64 qpc = 0;  // 100 ns units, same clock as nowSec()
        hr = capture_->GetBuffer(&data, &frames, &flags, nullptr, &qpc);
        if (FAILED(hr)) return hr;
        if (hr == AUDCLNT_S_BUFFER_EMPTY) return S_OK;
        const double now = nowSec();
        double time = double(qpc) * 1e-7;
        const bool exact = !(flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR) && std::abs(time - now) < 1.0;
        if (!exact) time = now - double(frames) / fmt_.rate;
        const bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
        try {
            sink(silent ? nullptr : reinterpret_cast<const float*>(data), int(frames), fmt_, time, exact);
        } catch (...) {
            capture_->ReleaseBuffer(frames);
            throw;
        }
        hr = capture_->ReleaseBuffer(frames);
        if (FAILED(hr)) return hr;
    }
}

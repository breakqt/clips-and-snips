// Test window for A/V sync. Not part of the app.
//   flash_beep [seconds] [hz]
// Every 2 s the window turns white and a quiet beep is queued. For each,
// prints when the picture was presented and when the beep reaches the device.
#include <windows.h>
#include <audioclient.h>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <d3d11.h>
#include <mmdeviceapi.h>
#include <winrt/base.h>
using winrt::com_ptr;

static double qpc() {
    LARGE_INTEGER t, f;
    QueryPerformanceCounter(&t);
    QueryPerformanceFrequency(&f);
    return double(t.QuadPart) / double(f.QuadPart);
}

int main(int argc, char** argv) {
    const double seconds = argc > 1 ? atof(argv[1]) : 20, hz = argc > 2 ? atof(argv[2]) : 1000;
    winrt::init_apartment();
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"ClipperFlashBeep";
    RegisterClassW(&wc);
    HWND h = CreateWindowExW(0, wc.lpszClassName, L"clipper-flash-beep", WS_OVERLAPPEDWINDOW, 100, 100, 656, 399,
                             nullptr, nullptr, wc.hInstance, nullptr);
    ShowWindow(h, SW_SHOWNOACTIVATE);
    DXGI_SWAP_CHAIN_DESC d{};
    d.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    d.BufferCount = 2;
    d.OutputWindow = h;
    d.Windowed = TRUE;
    d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    com_ptr<ID3D11Device> dev;
    com_ptr<ID3D11DeviceContext> ctx;
    com_ptr<IDXGISwapChain> sc;
    winrt::check_hresult(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                                                       D3D11_SDK_VERSION, &d, sc.put(), dev.put(), nullptr, ctx.put()));
    com_ptr<ID3D11Texture2D> bb;
    com_ptr<ID3D11RenderTargetView> rtv;
    winrt::check_hresult(sc->GetBuffer(0, IID_PPV_ARGS(bb.put())));
    winrt::check_hresult(dev->CreateRenderTargetView(bb.get(), nullptr, rtv.put()));

    com_ptr<IMMDeviceEnumerator> en;
    com_ptr<IMMDevice> ep;
    com_ptr<IAudioClient> ac;
    com_ptr<IAudioRenderClient> rc;
    com_ptr<IAudioClock> clock;
    winrt::check_hresult(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(en.put())));
    winrt::check_hresult(en->GetDefaultAudioEndpoint(eRender, eConsole, ep.put()));
    winrt::check_hresult(ep->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, ac.put_void()));
    WAVEFORMATEX w{WAVE_FORMAT_IEEE_FLOAT, 2, 48000, 48000 * 8, 8, 32, 0};
    winrt::check_hresult(ac->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                        AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                        400000, 0, &w, nullptr));
    winrt::check_hresult(ac->GetService(IID_PPV_ARGS(rc.put())));
    winrt::check_hresult(ac->GetService(IID_PPV_ARGS(clock.put())));
    UINT32 size = 0;
    ac->GetBufferSize(&size);
    ac->Start();

    const double t0 = qpc();
    UINT64 written = 0, beepAt = 0;
    double flashAt = 0;
    int beepLeft = 0, last = 0;
    while (qpc() - t0 < seconds) {
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
        const double t = qpc() - t0;
        const bool flash = t >= 1 && std::fmod(t + 1, 2.0) < 0.1;
        const int n = int((t + 1) / 2);
        const bool begin = flash && n != last;
        if (begin) {
            last = n;
            beepLeft = 4800;
            beepAt = written;
        }
        UINT32 pad = 0;
        ac->GetCurrentPadding(&pad);
        const UINT32 room = size > pad ? size - pad : 0;
        BYTE* p = nullptr;
        if (room && SUCCEEDED(rc->GetBuffer(room, &p))) {
            auto* f = reinterpret_cast<float*>(p);
            for (UINT32 i = 0; i < room; ++i) {
                const float s = beepLeft > 0 ? 0.03f * float(std::sin(6.283185307 * hz * (4800 - beepLeft) / 48000)) : 0;
                if (beepLeft > 0) --beepLeft;
                f[2 * i] = f[2 * i + 1] = s;
            }
            rc->ReleaseBuffer(room, 0);
            written += room;
        }
        const float c = flash ? 1.f : 0.f;
        const float col[4] = {c, c, c, 1};
        ctx->OMSetRenderTargets(1, std::array<ID3D11RenderTargetView*, 1>{rtv.get()}.data(), nullptr);
        ctx->ClearRenderTargetView(rtv.get(), col);
        sc->Present(1, 0);
        if (begin) flashAt = qpc();
        if (beepAt && flashAt) {
            UINT64 pos = 0, at = 0, freq = 1;
            clock->GetFrequency(&freq);
            clock->GetPosition(&pos, &at);
            const double heard = double(at) * 1e-7 + (double(beepAt) / 48000 - double(pos) / double(freq));
            printf("flash %.4f  beep reaches the device %+.1f ms later\n", flashAt - t0, 1000 * (heard - flashAt));
            fflush(stdout);
            beepAt = 0;
            flashAt = 0;
        }
    }
    return 0;
}

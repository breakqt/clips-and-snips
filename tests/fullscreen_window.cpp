// Test window for capture switching. Not part of the app.
//   fullscreen_window d3d|gl
// Sequence: windowed 4 s, exclusive fullscreen 5 s, minimized 3 s,
// exclusive fullscreen 4 s, windowed 3 s. The background is green while
// windowed and blue while fullscreen; a white bar moves every frame.
#include <windows.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <GL/gl.h>
#include <cstdio>
#include <cstring>
#include <winrt/base.h>
using winrt::com_ptr;

static bool g_quit = false;
static UINT g_w = 0, g_h = 0;

static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_SIZE) { g_w = LOWORD(l); g_h = HIWORD(l); }
    if (m == WM_CLOSE) { g_quit = true; return 0; }
    return DefWindowProcW(h, m, w, l);
}

int main(int argc, char** argv) {
    const bool gl = argc > 1 && !strcmp(argv[1], "gl");
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    WNDCLASSW wc{};
    wc.style = CS_OWNDC;
    wc.lpfnWndProc = proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"ClipperFsTest";
    RegisterClassW(&wc);
    HWND h = CreateWindowExW(0, wc.lpszClassName, L"clipper-fs-test", WS_OVERLAPPEDWINDOW, 200, 150, 1296, 759,
                             nullptr, nullptr, wc.hInstance, nullptr);
    ShowWindow(h, SW_SHOW);
    SetForegroundWindow(h);
    const int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN);

    com_ptr<ID3D11Device> dev;
    com_ptr<ID3D11DeviceContext> ctx;
    com_ptr<IDXGISwapChain> sc;
    com_ptr<ID3D11RenderTargetView> rtv;
    HDC dc = nullptr;
    if (gl) {
        dc = GetDC(h);
        PIXELFORMATDESCRIPTOR p{sizeof p, 1, PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER, PFD_TYPE_RGBA, 32};
        SetPixelFormat(dc, ChoosePixelFormat(dc, &p), &p);
        wglMakeCurrent(dc, wglCreateContext(dc));
        if (auto swap = reinterpret_cast<BOOL(WINAPI*)(int)>(wglGetProcAddress("wglSwapIntervalEXT"))) swap(1);
        printf("GL: %s\n", reinterpret_cast<const char*>(glGetString(GL_RENDERER)));
    } else {
        DXGI_SWAP_CHAIN_DESC d{};
        d.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        d.BufferCount = 1;
        d.OutputWindow = h;
        d.Windowed = TRUE;
        d.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;  // legacy model: real exclusive mode
        d.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
        if (FAILED(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                                                 D3D11_SDK_VERSION, &d, sc.put(), dev.put(), nullptr, ctx.put())))
            return 1;
    }

    auto fullscreen = [&](bool on) {
        HRESULT hr = S_OK;
        if (gl) {
            // What older LWJGL/GLFW games do: change the display mode, then cover it.
            if (on) {
                DEVMODEW m{};
                m.dmSize = sizeof m;
                EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &m);
                hr = ChangeDisplaySettingsW(&m, CDS_FULLSCREEN);
                SetWindowLongPtrW(h, GWL_STYLE, WS_POPUP | WS_VISIBLE);
                SetWindowPos(h, HWND_TOPMOST, 0, 0, sw, sh, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
            } else {
                ChangeDisplaySettingsW(nullptr, 0);
                SetWindowLongPtrW(h, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE);
                SetWindowPos(h, HWND_NOTOPMOST, 200, 150, 1296, 759, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
            }
        } else {
            rtv = nullptr;
            hr = sc->SetFullscreenState(on, nullptr);
        }
        printf("fullscreen %d -> 0x%08lX\n", on, static_cast<unsigned long>(hr));
        fflush(stdout);
    };

    const ULONGLONG t0 = GetTickCount64();
    int phase = 0;
    UINT bw = 0, bh = 0;
    unsigned frame = 0;
    while (!g_quit) {
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
        const double t = double(GetTickCount64() - t0) / 1000;
        if (phase == 0 && t > 4) { phase = 1; fullscreen(true); }
        if (phase == 1 && t > 9) { phase = 2; if (!gl) fullscreen(false); ShowWindow(h, SW_MINIMIZE); puts("minimized"); }
        if (phase == 2 && t > 12) { phase = 3; ShowWindow(h, SW_RESTORE); SetForegroundWindow(h); fullscreen(true); }
        if (phase == 3 && t > 16) { phase = 4; fullscreen(false); }
        if (t > 19) break;
        if (IsIconic(h) || !g_w || !g_h) { Sleep(5); continue; }

        const bool fs = phase == 1 || phase == 3;
        const int x = int((frame++ * 8) % g_w);
        if (gl) {
            glViewport(0, 0, g_w, g_h);
            glDisable(GL_SCISSOR_TEST);
            glClearColor(0, fs ? 0.f : 0.6f, fs ? 0.8f : 0.f, 1);
            glClear(GL_COLOR_BUFFER_BIT);
            glEnable(GL_SCISSOR_TEST);
            glScissor(x, 0, 60, g_h);
            glClearColor(1, 1, 1, 1);
            glClear(GL_COLOR_BUFFER_BIT);
            SwapBuffers(dc);
        } else {
            if (!rtv || bw != g_w || bh != g_h) {
                rtv = nullptr;
                ctx->ClearState();
                sc->ResizeBuffers(0, g_w, g_h, DXGI_FORMAT_UNKNOWN, DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH);
                bw = g_w;
                bh = g_h;
                com_ptr<ID3D11Texture2D> bb;
                if (FAILED(sc->GetBuffer(0, IID_PPV_ARGS(bb.put())))) continue;
                dev->CreateRenderTargetView(bb.get(), nullptr, rtv.put());
            }
            const float bg[4] = {0, fs ? 0.f : 0.6f, fs ? 0.8f : 0.f, 1}, white[4] = {1, 1, 1, 1};
            ctx->ClearRenderTargetView(rtv.get(), bg);
            D3D11_RECT r{x, 0, x + 60, LONG(g_h)};
            ctx.as<ID3D11DeviceContext1>()->ClearView(rtv.get(), white, &r, 1);
            sc->Present(1, 0);
        }
    }
    if (sc) sc->SetFullscreenState(FALSE, nullptr);
    if (gl) ChangeDisplaySettingsW(nullptr, 0);
    return 0;
}

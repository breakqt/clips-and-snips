#pragma once
#include <windows.h>
#include <unknwn.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <winrt/base.h>

#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <string>

using winrt::com_ptr;

inline void check(HRESULT hr, const char* what) {
    if (FAILED(hr)) {
        char buf[256];
        snprintf(buf, sizeof buf, "%s failed (0x%08lX)", what, static_cast<unsigned long>(hr));
        throw std::runtime_error(buf);
    }
}

// Seconds on the QPC clock.
inline double nowSec() {
    static const double period = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return 1.0 / static_cast<double>(f.QuadPart);
    }();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return static_cast<double>(t.QuadPart) * period;
}

// Temporary diagnostics: runs f and adds the seconds it took to sum.
template <class F>
auto timed(double& sum, F f) {
    struct Add {
        double& sum;
        double from = nowSec();
        ~Add() { sum += nowSec() - from; }
    } add{sum};
    return f();
}

enum class Poll { Fresh, None, Lost };

struct Pointer;

// The texture stays valid until the next poll() or stop() on its source.
struct SourceFrame {
    ID3D11Texture2D* tex = nullptr;  // null = only the pointer changed
    RECT rect{};
    const Pointer* pointer = nullptr;  // null = already in the picture
    float white = 80, peak = 1000;     // nits, for HDR pictures
};

#include "displays.h"
#include <vector>

com_ptr<IDXGIOutput> Displays::find(HMONITOR mon, com_ptr<IDXGIAdapter1>& adapter) {
    // A factory keeps describing the monitors as they were when it was made.
    if (!factory_ || !factory_->IsCurrent()) {
        factory_ = nullptr;
        check(CreateDXGIFactory1(IID_PPV_ARGS(factory_.put())), "CreateDXGIFactory1");
    }
    adapter = nullptr;
    for (UINT i = 0; factory_->EnumAdapters1(i, adapter.put()) == S_OK; ++i, adapter = nullptr) {
        com_ptr<IDXGIOutput> o;
        for (UINT j = 0; adapter->EnumOutputs(j, o.put()) == S_OK; ++j, o = nullptr) {
            DXGI_OUTPUT_DESC d;
            if (SUCCEEDED(o->GetDesc(&d)) && d.Monitor == mon) return o;
        }
    }
    return nullptr;
}

com_ptr<IDXGIAdapter1> Displays::adapterFor(HMONITOR mon) {
    com_ptr<IDXGIAdapter1> a;
    return find(mon, a) ? a : nullptr;
}

// The "SDR content brightness" slider in Windows' HDR settings.
static float sdrWhite(HMONITOR mon) {
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof mi;
    UINT32 np = 0, nm = 0;
    if (!GetMonitorInfoW(mon, &mi) || GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm)) return 0;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(np);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(nm);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, paths.data(), &nm, modes.data(), nullptr)) return 0;
    for (UINT32 i = 0; i < np; ++i) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME name{};
        name.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof name, paths[i].sourceInfo.adapterId, paths[i].sourceInfo.id};
        if (DisplayConfigGetDeviceInfo(&name.header) || wcscmp(name.viewGdiDeviceName, mi.szDevice)) continue;
        DISPLAYCONFIG_SDR_WHITE_LEVEL level{};
        level.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL, sizeof level, paths[i].targetInfo.adapterId, paths[i].targetInfo.id};
        if (!DisplayConfigGetDeviceInfo(&level.header)) return float(level.SDRWhiteLevel) * 80 / 1000;
    }
    return 0;
}

DisplayColor Displays::colorOf(HMONITOR mon) {
    DisplayColor c;
    com_ptr<IDXGIAdapter1> a;
    const auto out = find(mon, a);
    const auto out6 = out ? out.try_as<IDXGIOutput6>() : nullptr;
    DXGI_OUTPUT_DESC1 d;
    if (!out6 || FAILED(out6->GetDesc1(&d)) || d.ColorSpace != DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020) return c;
    c.hdr = true;
    if (const float w = sdrWhite(mon); w >= 80) c.white = w;
    if (d.MaxLuminance >= 100) c.peak = d.MaxLuminance;
    return c;
}

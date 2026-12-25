#pragma once
#include "common.h"

struct DisplayColor {
    bool hdr = false;
    float white = 80;   // nits at which Windows shows ordinary white
    float peak = 1000;  // the brightest the display can go, in nits
};

// Asks Windows about monitors. Notices when they or their settings change.
class Displays {
public:
    // The GPU that drives this monitor, or null.
    com_ptr<IDXGIAdapter1> adapterFor(HMONITOR mon);
    DisplayColor colorOf(HMONITOR mon);

private:
    com_ptr<IDXGIOutput> find(HMONITOR mon, com_ptr<IDXGIAdapter1>& adapter);
    com_ptr<IDXGIFactory1> factory_;
};

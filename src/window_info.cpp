#include "window_info.h"

Win describeWindow(HWND h) {
    Win w{h, 0, L"", L"?", L""};
    wchar_t buf[1024];
    w.title.assign(buf, GetWindowTextW(h, buf, 1024));
    GetWindowThreadProcessId(h, &w.pid);
    // Limited query rights only: the game's memory is never opened.
    if (HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, w.pid)) {
        DWORD n = 1024;
        if (QueryFullProcessImageNameW(p, 0, buf, &n)) {
            w.path.assign(buf, n);
            w.exe = w.path.substr(w.path.find_last_of(L'\\') + 1);
        }
        CloseHandle(p);
    }
    return w;
}

std::vector<Win> listWindows() {
    std::vector<Win> out;
    EnumWindows([](HWND h, LPARAM p) -> BOOL {
        RECT r;
        if (IsWindowVisible(h) && !GetWindow(h, GW_OWNER) && GetWindowTextLengthW(h) > 0 &&
            !(GetWindowLongPtrW(h, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) && GetWindowRect(h, &r) && !IsRectEmpty(&r))
            reinterpret_cast<std::vector<Win>*>(p)->push_back(describeWindow(h));
        return TRUE;
    }, reinterpret_cast<LPARAM>(&out));
    return out;
}

bool isConsole(HWND h) {
    wchar_t cls[64] = L"";
    GetClassNameW(h, cls, 64);
    return !wcscmp(cls, L"ConsoleWindowClass");
}

SIZE pictureSize(HWND h) {
    RECT r{};
    if (IsIconic(h)) {  // e.g. exclusive fullscreen while alt-tabbed
        MONITORINFO mi{sizeof mi};
        GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi);
        return {mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top};
    }
    GetClientRect(h, &r);
    return {r.right, r.bottom};
}

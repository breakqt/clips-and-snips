#pragma once
#include <windows.h>
#include <string>
#include <vector>

struct Win {
    HWND hwnd = nullptr;
    DWORD pid = 0;
    std::wstring path, exe, title;  // path is empty if Windows won't tell
};

Win describeWindow(HWND h);
std::vector<Win> listWindows();  // what the taskbar would show, frontmost first
bool isConsole(HWND h);          // a console reports the pid of the program in it
SIZE pictureSize(HWND h);        // client area, or the whole monitor while minimized

#pragma once
#include <windows.h>
#include <string>

struct Hotkey {
    UINT mods = 0, vk = 0;
    // "Alt+F10", "Ctrl+Shift+S". Throws with a readable reason if unusable.
    static Hotkey parse(const std::wstring& text);
};

#pragma once
#include <windows.h>
#include <string>

struct Hotkey {
    UINT mods = 0, vk = 0;
    // "Alt+F10", "Ctrl+Shift+S". Throws with a readable reason if unusable.
    static Hotkey parse(const std::wstring& text);
    // The same the other way round. Empty if parse has no name for the key.
    std::wstring text() const;
};

// Finds presses of a hotkey in raw keyboard input. Like RegisterHotKey, it wants
// exactly these modifiers and ignores key repeat.
class HotkeyWatch {
public:
    void set(const Hotkey& h) { key_ = h; held_ = false; }
    bool pressed(UINT vk, bool down, UINT mods) {
        if (!key_.vk || vk != key_.vk) return false;
        const bool first = down && !held_;
        held_ = down;
        return first && mods == key_.mods;
    }

private:
    Hotkey key_;
    bool held_ = false;
};

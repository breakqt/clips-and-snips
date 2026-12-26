#include "hotkey.h"
#include <algorithm>
#include <stdexcept>

static const struct { const wchar_t* name; UINT vk; } kNames[] = {
    {L"Insert", VK_INSERT}, {L"Delete", VK_DELETE}, {L"Home", VK_HOME}, {L"End", VK_END},
    {L"PageUp", VK_PRIOR}, {L"PageDown", VK_NEXT}, {L"Pause", VK_PAUSE},
    {L"PrintScreen", VK_SNAPSHOT}, {L"ScrollLock", VK_SCROLL}, {L"Space", VK_SPACE},
};

Hotkey Hotkey::parse(const std::wstring& text) {
    Hotkey h;
    bool typing = false;  // a key people type with
    for (size_t at = 0; at <= text.size();) {
        const size_t plus = std::min(text.find(L'+', at), text.size());
        std::wstring part = text.substr(at, plus - at);
        at = plus + 1;
        while (!part.empty() && part.front() == L' ') part.erase(0, 1);
        while (!part.empty() && part.back() == L' ') part.pop_back();
        CharUpperBuffW(part.data(), DWORD(part.size()));

        if (part == L"CTRL") { h.mods |= MOD_CONTROL; continue; }
        if (part == L"ALT") { h.mods |= MOD_ALT; continue; }
        if (part == L"SHIFT") { h.mods |= MOD_SHIFT; continue; }
        if (part == L"WIN") { h.mods |= MOD_WIN; continue; }

        UINT vk = 0;
        if (part.size() == 1 && ((part[0] >= L'A' && part[0] <= L'Z') || (part[0] >= L'0' && part[0] <= L'9'))) {
            vk = part[0];
            typing = true;
        } else if (part.size() >= 2 && part.size() <= 3 && part[0] == L'F' &&
                   part.find_first_not_of(L"0123456789", 1) == std::wstring::npos) {
            const int n = std::stoi(part.substr(1));
            if (n >= 1 && n <= 24) vk = VK_F1 + n - 1;
        } else if (part.size() == 4 && part.starts_with(L"NUM") && part[3] >= L'0' && part[3] <= L'9') {
            vk = VK_NUMPAD0 + (part[3] - L'0');
            typing = true;
        } else {
            for (const auto& k : kNames)
                if (!_wcsicmp(part.c_str(), k.name)) vk = k.vk;
            typing = vk == VK_SPACE;
        }
        if (!vk) throw std::runtime_error("hotkey: unknown key; use e.g. Alt+F10, Ctrl+Shift+S or Pause");
        if (h.vk) throw std::runtime_error("hotkey: use one key plus Ctrl, Alt, Shift or Win");
        h.vk = vk;
    }
    if (!h.vk) throw std::runtime_error("hotkey: needs a key, e.g. Alt+F10");
    if (typing && !(h.mods & (MOD_CONTROL | MOD_ALT | MOD_WIN)))
        throw std::runtime_error("hotkey: add Ctrl, Alt or Win, or that key stops working everywhere else");
    return h;
}

std::wstring Hotkey::text() const {
    std::wstring key;
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) key = wchar_t(vk);
    else if (vk >= VK_F1 && vk <= VK_F24) key = L"F" + std::to_wstring(vk - VK_F1 + 1);
    else if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) key = L"Num" + std::to_wstring(vk - VK_NUMPAD0);
    for (const auto& k : kNames)
        if (vk == k.vk) key = k.name;
    if (key.empty()) return key;
    return std::wstring(mods & MOD_CONTROL ? L"Ctrl+" : L"") + (mods & MOD_ALT ? L"Alt+" : L"") +
           (mods & MOD_SHIFT ? L"Shift+" : L"") + (mods & MOD_WIN ? L"Win+" : L"") + key;
}

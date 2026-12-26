#include "startup.h"
#include "text.h"
#include <algorithm>

static constexpr wchar_t kValue[] = L"ClipsAndSnips";

std::wstring ownExe() {
    wchar_t buf[MAX_PATH * 4];
    const DWORD n = GetModuleFileNameW(nullptr, buf, DWORD(std::size(buf)));
    return {buf, std::min(n, DWORD(std::size(buf) - 1))};
}

static void checkKey(LSTATUS r) {
    if (r != ERROR_SUCCESS) throw std::runtime_error("Windows refused the startup entry (error " + std::to_string(r) + ")");
}

void setStartup(bool on, const std::wstring& exe, const wchar_t* key) {
    const std::wstring command = L"\"" + exe + L"\"";
    wchar_t now[MAX_PATH * 4 + 2] = L"";
    DWORD size = sizeof now;
    const bool same = RegGetValueW(HKEY_CURRENT_USER, key, kValue, RRF_RT_REG_SZ, nullptr, now, &size) == ERROR_SUCCESS &&
                      lower(now) == lower(command);
    if (same == on) return;
    if (on) checkKey(RegSetKeyValueW(HKEY_CURRENT_USER, key, kValue, REG_SZ, command.c_str(), DWORD((command.size() + 1) * sizeof(wchar_t))));
    else checkKey(RegDeleteKeyValueW(HKEY_CURRENT_USER, key, kValue));
}

bool startupBlocked() {
    // Written by Windows only. An odd first byte means off.
    BYTE state[64] = {};
    DWORD size = sizeof state;
    return RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run", kValue,
                        RRF_RT_REG_BINARY, nullptr, state, &size) == ERROR_SUCCESS && size && (state[0] & 1);
}

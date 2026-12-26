#pragma once
#include <string>

inline constexpr wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";

std::wstring ownExe();

// Makes this exe start when the user signs in, or stops that. It starts as it always
// does: in the tray, with no window. Turning it off leaves another copy's entry alone.
// Throws if Windows refuses. The key is under HKEY_CURRENT_USER.
void setStartup(bool on, const std::wstring& exe = ownExe(), const wchar_t* key = kRunKey);

// True if the user switched the entry off in Task Manager or Windows Settings.
bool startupBlocked();

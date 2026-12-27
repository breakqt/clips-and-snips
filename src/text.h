#pragma once
#include <windows.h>
#include <winrt/base.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>

inline constexpr wchar_t kAppName[] = L"Clips and Snips";

inline std::string utf8(const std::wstring& w) { return winrt::to_string(w); }
inline std::wstring wide(const std::string& s) { return std::wstring(winrt::to_hstring(s)); }

inline std::wstring lower(std::wstring s) {
    CharLowerBuffW(s.data(), DWORD(s.size()));
    return s;
}

// Whether two full paths name the same file, whatever their capitals, slashes and dots.
inline bool samePath(const std::filesystem::path& a, const std::filesystem::path& b) {
    return lower(a.lexically_normal().native()) == lower(b.lexically_normal().native());
}

// The whole file without a byte order mark; Notepad may add one.
inline std::string readFile(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) throw std::runtime_error("can't read " + utf8(p.native()));
    std::string s{std::istreambuf_iterator<char>(f), {}};
    if (s.starts_with("\xEF\xBB\xBF")) s.erase(0, 3);
    return s;
}

// Replaces the file in one step, so a crash never leaves half of it.
inline void writeFile(const std::filesystem::path& p, const std::string& text) {
    std::filesystem::path tmp = p;
    tmp += L".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        f << text;
        f.close();
        if (!f) throw std::runtime_error("can't write " + utf8(p.native()));
    }
    if (!MoveFileExW(tmp.c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp.c_str());
        throw std::runtime_error("can't write " + utf8(p.native()));
    }
}

inline std::string jsonText(const std::wstring& w) {
    std::string out = "\"";
    for (const char c : utf8(w)) {
        if (c == '"' || c == '\\') {
            out += '\\';
            out += c;
        } else if (static_cast<unsigned char>(c) < 0x20) {
            char buf[8];
            snprintf(buf, sizeof buf, "\\u%04x", c);
            out += buf;
        } else {
            out += c;
        }
    }
    return out + '"';
}

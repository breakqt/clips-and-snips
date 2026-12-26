#pragma once
#include <filesystem>
#include <string>
#include <vector>

// A remembered choice about one program.
struct AppRule {
    std::wstring exe;   // full path, or just a file name when typed by hand
    std::wstring name;  // game to file its clips under
    bool ignore = false;
    bool operator==(const AppRule&) const = default;
};

// config.json, beside the exe.
struct Config {
    std::wstring hotkey = L"Alt+F10";
    int bufferSeconds = 60;
    int fps = 60;
    double bitrateMbps = 0;  // 0 = pick from the picture size
    std::wstring encoder;    // empty = detect
    std::wstring recordCodec = L"h264";  // or av1: sharper, falls back to h264 if the GPU can't
    std::wstring capture = L"auto";
    std::wstring audio = L"system";
    std::wstring microphone = L"default";
    std::wstring clipFolder;    // empty = ClipLibrary::defaultFolder(); relative = beside the exe
    double storageLimitGB = 0;  // 0 = never delete anything
    double exportLimitMB = 20;  // millions of bytes, for the small export
    std::wstring exportCodec = L"h264";  // or av1: sharper at the same size, but old devices can't play it
    bool saveSound = true;
    std::vector<AppRule> apps;

    // Throws with a readable reason; a bad file is never half applied.
    static Config parse(const std::string& json);
    std::string json() const;

    const AppRule* rule(const std::wstring& exePath) const;
    void setRule(AppRule r);  // replaces whatever applied to this exe
    void removeRule(const std::wstring& exe);
    int64_t storageLimitBytes() const { return int64_t(storageLimitGB * 1024 * 1024 * 1024); }
    // True if going from one to the other needs a new recording session.
    bool recordsLike(const Config& o) const;
};

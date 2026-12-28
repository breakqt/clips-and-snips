#pragma once
#include <filesystem>
#include <functional>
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
    std::wstring audio = L"system";  // or game, game+discord, none
    std::wstring microphone = L"default";
    std::wstring clipFolder;    // empty = ClipLibrary::defaultFolder(); relative = beside the exe
    double storageLimitGB = 0;  // 0 = never delete anything
    double exportLimitMB = 20;  // millions of bytes, for the small export
    std::wstring exportCodec = L"h264";  // or av1: sharper at the same size, but old devices can't play it
    bool copyAfterExport = true;  // a finished Discord export goes on the clipboard
    bool saveSound = true;
    int soundVolume = 100, microphoneVolume = 100;  // percent, up to 200
    bool pauseWhenMinimized = false;
    bool startWithWindows = false;  // the registry entry follows this
    bool setupDone = false;  // until then the window opens with the first-time setup
    std::vector<AppRule> apps;

    // Throws with a readable reason; a bad file is never half applied.
    static Config parse(const std::string& json);
    std::string json() const;

    const AppRule* rule(const std::wstring& exePath) const;
    bool ignores(const std::wstring& exePath) const;
    void setRule(AppRule r);  // replaces whatever applied to this exe
    void removeRule(const std::wstring& exe);
    int64_t storageLimitBytes() const { return int64_t(storageLimitGB * 1024 * 1024 * 1024); }
    // True if going from one to the other needs a new recording session.
    bool recordsLike(const Config& o) const;
};

// The file itself. The tray and the window both change it, so every change starts
// from what is on disk, under a lock shared by the two.
class ConfigFile {
public:
    explicit ConfigFile(std::filesystem::path path) : path_(std::move(path)) {}
    const std::filesystem::path& path() const { return path_; }

    bool changed() const { return time() != seen_; }  // since the last load or update, by anyone
    // Writes the defaults if there is no file. Throws if it is broken, or can't be read; then changed() stays true.
    Config load();
    // Changes only what `edit` touches and returns the result. Throws, leaving the file
    // alone, if it is broken or the new value isn't allowed.
    Config update(const std::function<void(Config&)>& edit);

private:
    std::filesystem::file_time_type time() const;

    std::filesystem::path path_;
    std::filesystem::file_time_type seen_ = std::filesystem::file_time_type::min();
};

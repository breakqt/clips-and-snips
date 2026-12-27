#pragma once
#include "config.h"
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

// Decides whether a program is a game, and which one, from its path alone.
// Folders count for more than exe names, so a mod loader or launcher in a
// game's folder is that game.
class GameDetector {
public:
    void scan();  // reads what Steam, Epic, GOG, Battle.net and Windows have on record

    // The game's name, or nothing if it isn't one. `rules` win over everything.
    std::optional<std::wstring> resolve(const std::wstring& exePath, const Config& rules) const;

    // False for what never is a game, whatever the stores have on record: ignored programs, Windows' own, browsers and such.
    static bool canBeGame(const std::wstring& exePath, const Config& rules);

    // Best name for a program that isn't a known game.
    static std::wstring describe(const std::wstring& exePath);

    // Separate so tests can feed them their own folders.
    void addInstall(const std::filesystem::path& folder, const std::wstring& name);
    void addKnownExe(const std::wstring& exePath);
    void scanSteam(const std::filesystem::path& steam);
    void scanEpic(const std::filesystem::path& manifests);
    void addBattleNet(const std::wstring& uninstall, const std::wstring& folder, const std::wstring& name);

private:
    struct Install {
        std::wstring root, name;  // root: lower case, ends in a backslash
    };
    void scanGog();
    void scanBattleNet();
    void scanWindows();

    std::vector<Install> installs_;
    std::map<std::wstring, std::wstring> exes_;  // known games in folders shared with other programs
};

#include "game_detect.h"
#include "text.h"
#include <algorithm>
#include <iterator>
#include <regex>
#include <set>
#include <shlobj.h>
#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.Collections.h>

namespace fs = std::filesystem;
using Names = std::set<std::wstring>;

// Never games, even when Windows or a store lists them.
static const Names kNotGames = {
    // browsers
    L"chrome.exe", L"msedge.exe", L"firefox.exe", L"opera.exe", L"brave.exe", L"vivaldi.exe", L"arc.exe", L"zen.exe",
    L"librewolf.exe", L"waterfox.exe", L"chromium.exe", L"floorp.exe", L"thorium.exe", L"iexplore.exe",
    // players
    L"vlc.exe", L"mpv.exe", L"mpvnet.exe", L"mpc-hc.exe", L"mpc-hc64.exe", L"mpc-be.exe", L"mpc-be64.exe",
    L"wmplayer.exe", L"microsoft.media.player.exe", L"video.ui.exe", L"potplayer.exe", L"potplayer64.exe",
    L"potplayermini.exe", L"potplayermini64.exe", L"plex.exe", L"plex htpc.exe", L"kodi.exe", L"spotify.exe",
    // chat, capture, desktop
    L"discord.exe", L"discordptb.exe", L"discordcanary.exe", L"slack.exe", L"ms-teams.exe", L"obs64.exe",
    L"explorer.exe", L"windowsterminal.exe", L"code.exe", L"devenv.exe", L"applicationframehost.exe",
    // launchers and crash reporters
    L"steam.exe", L"steamwebhelper.exe", L"epicgameslauncher.exe", L"galaxyclient.exe", L"battle.net.exe",
    L"battle.net launcher.exe", L"eadesktop.exe", L"ealauncher.exe", L"origin.exe", L"upc.exe", L"ubisoftconnect.exe",
    L"xboxpcapp.exe", L"playnite.desktopapp.exe", L"playnite.fullscreenapp.exe", L"minecraftlauncher.exe",
    L"riot client.exe", L"riotclientux.exe", L"riotclientservices.exe", L"leagueclient.exe", L"leagueclientux.exe",
    L"crashreportclient.exe", L"unitycrashhandler32.exe", L"unitycrashhandler64.exe", L"blizzarderror.exe",
};

// Steam installs that aren't games.
static const Names kSteamTools = {L"steamworks shared", L"steamvr", L"wallpaper_engine", L"steam controller configs"};

// Folders inside a game that say nothing about which game it is.
static bool isInnerFolder(const std::wstring& n) {
    static const Names names = {
        L"bin", L"binaries", L"win64", L"win32", L"wingdk", L"x64", L"x86", L"bin64", L"bin32", L"game", L"client",
        L"content", L"current", L"live", L"build", L"release", L"shipping", L"system", L"launcher", L"dotnet",
        L"_retail_", L"_classic_", L"_classic_era_", L"retail",
    };
    return names.contains(n) || n.starts_with(L"app-");
}

static std::wstring norm(std::wstring p) {
    std::replace(p.begin(), p.end(), L'/', L'\\');
    while (!p.empty() && p.back() == L'\\') p.pop_back();
    return lower(p);
}

static std::wstring knownFolder(REFKNOWNFOLDERID id) {
    PWSTR p = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_DONT_VERIFY, nullptr, &p))) out = norm(p);
    CoTaskMemFree(p);
    return out;
}

// Folders that hold many unrelated programs: one game in there says nothing
// about its neighbours.
static bool isShared(const fs::path& p) {
    static const Names folders = [] {
        Names s;
        for (const auto* id : {&FOLDERID_Windows, &FOLDERID_ProgramFiles, &FOLDERID_ProgramFilesX86, &FOLDERID_ProgramData,
                               &FOLDERID_Profile, &FOLDERID_UserProfiles, &FOLDERID_Desktop, &FOLDERID_PublicDesktop,
                               &FOLDERID_Documents, &FOLDERID_Downloads, &FOLDERID_LocalAppData, &FOLDERID_RoamingAppData,
                               &FOLDERID_LocalAppDataLow, &FOLDERID_UserProgramFiles})
            s.insert(knownFolder(*id));
        return s;
    }();
    static const Names names = {L"games", L"common", L"steamapps", L"xboxgames", L"riot games", L"epic games",
                                L"gog games", L"windowsapps", L"temp", L"downloads", L"desktop", L"emulators"};
    return !p.has_relative_path() || folders.contains(norm(p.native())) || names.contains(norm(p.filename().native()));
}

static std::wstring clean(std::wstring s) {
    std::erase_if(s, [](wchar_t c) { return c == 0x2122 || c == 0xAE || c == 0xA9 || c < 32; });  // TM, (R), (C)
    while (!s.empty() && s.front() == L' ') s.erase(0, 1);
    while (!s.empty() && s.back() == L' ') s.pop_back();
    return s;
}

// The folder directly below `marker` (e.g. \steamapps\common\), as spelled on disk.
static std::wstring below(const std::wstring& path, const wchar_t* marker) {
    const size_t at = lower(path).find(marker);
    if (at == std::wstring::npos) return L"";
    const size_t from = at + wcslen(marker), to = path.find(L'\\', from);
    return to == std::wstring::npos ? L"" : path.substr(from, to - from);
}

static std::wstring regText(HKEY root, const std::wstring& key, const wchar_t* value) {
    wchar_t buf[2048];
    DWORD n = sizeof buf;
    return RegGetValueW(root, key.c_str(), value, RRF_RT_REG_SZ, nullptr, buf, &n) == ERROR_SUCCESS ? buf : L"";
}

static std::vector<std::wstring> regKeys(HKEY root, const std::wstring& key) {
    std::vector<std::wstring> out;
    HKEY h;
    if (RegOpenKeyExW(root, key.c_str(), 0, KEY_READ, &h) != ERROR_SUCCESS) return out;
    wchar_t name[256];
    for (DWORD i = 0, n = 256; RegEnumKeyExW(h, i, name, &n, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS; ++i, n = 256)
        out.push_back(key + L"\\" + name);
    RegCloseKey(h);
    return out;
}

// Finds `key` and its value in one of Steam's text files.
static std::regex vdfKey(const char* key) {
    return std::regex("\"" + std::string(key) + "\"[ \\t]+\"((?:[^\"\\\\\\r\\n]|\\\\.)*)\"", std::regex::icase);
}

static std::vector<std::wstring> vdfValues(const std::string& text, const std::regex& re) {
    std::vector<std::wstring> out;
    for (std::sregex_iterator i(text.begin(), text.end(), re), end; i != end; ++i) {
        const std::string raw = (*i)[1];
        std::string s;
        for (size_t k = 0; k < raw.size(); ++k) {
            if (raw[k] == '\\' && k + 1 < raw.size()) ++k;
            s += raw[k];
        }
        out.push_back(wide(s));
    }
    return out;
}

// A damaged or half-written record only loses that one game.
template <class F>
static void eachFile(const fs::path& folder, const wchar_t* prefix, const wchar_t* extension, F&& f) {
    std::error_code ec;
    for (fs::directory_iterator i(folder, ec), end; !ec && i != end; i.increment(ec)) {
        const fs::path& p = i->path();
        if (lower(p.extension()) != extension || !lower(p.filename()).starts_with(prefix)) continue;
        try {
            f(readFile(p));
        } catch (const std::exception&) {
        } catch (const winrt::hresult_error&) {
        }
    }
}

void GameDetector::addInstall(const fs::path& folder, const std::wstring& name) {
    const std::wstring n = clean(name);
    if (n.empty() || !folder.is_absolute() || isShared(fs::path(norm(folder.native())))) return;
    installs_.push_back({norm(folder.native()) + L'\\', n});
    // Windows reports a running program's real path, past any folder links.
    std::error_code ec;
    const fs::path real = fs::canonical(folder, ec);
    if (!ec && norm(real.native()) != norm(folder.native())) installs_.push_back({norm(real.native()) + L'\\', n});
}

void GameDetector::addKnownExe(const std::wstring& exePath) {
    const fs::path exe(exePath);
    if (!exe.is_absolute() || kNotGames.contains(lower(exe.filename()))) return;
    fs::path root = exe.parent_path();
    while (root.has_relative_path() && isInnerFolder(lower(root.filename()))) root = root.parent_path();
    if (isShared(root)) exes_[norm(exePath)] = describe(exePath);
    else addInstall(root, root.filename());
}

void GameDetector::scanSteam(const fs::path& steam) {
    std::vector<fs::path> libraries{steam};
    std::error_code ec;
    if (const fs::path list = steam / L"steamapps" / L"libraryfolders.vdf"; fs::exists(list, ec)) {
        try {
            for (const auto& p : vdfValues(readFile(list), vdfKey("path"))) libraries.emplace_back(p);
        } catch (const std::exception&) {
        }
    }
    static const std::regex nameKey = vdfKey("name"), dirKey = vdfKey("installdir");  // slow to build, and there is a file per game
    for (const auto& lib : libraries)
        eachFile(lib / L"steamapps", L"appmanifest_", L".acf", [&](const std::string& text) {
            const auto name = vdfValues(text, nameKey), dir = vdfValues(text, dirKey);
            if (!name.empty() && !dir.empty()) addInstall(lib / L"steamapps" / L"common" / dir[0], name[0]);
        });
}

void GameDetector::scanEpic(const fs::path& manifests) {
    using namespace winrt::Windows::Data::Json;
    eachFile(manifests, L"", L".item", [&](const std::string& text) {
        const JsonObject o = JsonObject::Parse(winrt::to_hstring(text));
        bool game = false, addon = false;
        for (const auto& c : o.GetNamedArray(L"AppCategories")) {
            game |= c.GetString() == L"games";
            addon |= c.GetString() == L"addons";
        }
        if (game && !addon)
            addInstall(std::wstring(o.GetNamedString(L"InstallLocation")), std::wstring(o.GetNamedString(L"DisplayName")));
    });
}

void GameDetector::scanGog() {
    for (const auto& key : regKeys(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\GOG.com\\Games"))
        if (regText(HKEY_LOCAL_MACHINE, key, L"dependsOn").empty())  // set for DLC, which shares the folder
            addInstall(regText(HKEY_LOCAL_MACHINE, key, L"path"), regText(HKEY_LOCAL_MACHINE, key, L"gameName"));
}

// One entry of Windows' installed programs. Battle.net's own uninstaller marks its games.
void GameDetector::addBattleNet(const std::wstring& uninstall, const std::wstring& folder, const std::wstring& name) {
    const std::wstring u = lower(uninstall);
    if (u.find(L"\\battle.net\\agent\\") == std::wstring::npos) return;
    if (u.find(L"--uid=battle.net ") != std::wstring::npos) return;  // the launcher itself
    addInstall(folder, name);
}

void GameDetector::scanBattleNet() {
    for (const auto& key : regKeys(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\Uninstall"))
        addBattleNet(regText(HKEY_LOCAL_MACHINE, key, L"UninstallString"),
                     regText(HKEY_LOCAL_MACHINE, key, L"InstallLocation"), regText(HKEY_LOCAL_MACHINE, key, L"DisplayName"));
}

// The list behind Game Mode and the Game Bar.
void GameDetector::scanWindows() {
    for (const auto& key : regKeys(HKEY_CURRENT_USER, L"System\\GameConfigStore\\Children"))
        if (const auto exe = regText(HKEY_CURRENT_USER, key, L"MatchedExeFullPath"); !exe.empty()) addKnownExe(exe);
}

void GameDetector::scan() {
    installs_.clear();
    exes_.clear();
    // Stores first: their names beat a folder's name for the same folder.
    if (const auto steam = regText(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath"); !steam.empty())
        scanSteam(steam);
    if (const auto data = knownFolder(FOLDERID_ProgramData); !data.empty())
        scanEpic(fs::path(data) / L"Epic" / L"EpicGamesLauncher" / L"Data" / L"Manifests");
    scanGog();
    scanBattleNet();
    scanWindows();
}

bool GameDetector::canBeGame(const std::wstring& exePath, const Config& rules) {
    if (const AppRule* r = rules.rule(exePath)) return !r->ignore;
    static const std::wstring windows = knownFolder(FOLDERID_Windows) + L'\\';
    const std::wstring path = norm(exePath);
    return !path.starts_with(windows) && !kNotGames.contains(path.substr(path.find_last_of(L'\\') + 1));
}

std::optional<std::wstring> GameDetector::resolve(const std::wstring& exePath, const Config& rules) const {
    if (!canBeGame(exePath, rules)) return std::nullopt;
    if (const AppRule* r = rules.rule(exePath)) return r->name;

    const std::wstring path = norm(exePath);
    const std::wstring file = path.substr(path.find_last_of(L'\\') + 1);
    const std::wstring steamDir = below(exePath, L"\\steamapps\\common\\");
    if (kSteamTools.contains(lower(steamDir)) || lower(steamDir).starts_with(L"proton")) return std::nullopt;

    const Install* best = nullptr;
    for (const auto& i : installs_)
        if (path.starts_with(i.root) && (!best || i.root.size() > best->root.size())) best = &i;
    if (best) return best->name;

    // Store folders give the game away even without a record of the install.
    if (!steamDir.empty()) return steamDir;
    if (const auto xbox = below(exePath, L"\\xboxgames\\"); !xbox.empty()) return xbox;
    if ((file == L"javaw.exe" || file == L"java.exe") &&
        (path.find(L"minecraft") != std::wstring::npos || path.find(L"4297127d64ec6") != std::wstring::npos))
        return L"Minecraft";
    // Every Microsoft Store game carries this file.
    fs::path folder = fs::path(exePath).parent_path();
    for (int up = 0; up < 5 && !isShared(folder); ++up, folder = folder.parent_path()) {
        std::error_code ec;
        if (!fs::exists(folder / L"MicrosoftGame.config", ec)) continue;
        try {
            const std::string text = readFile(folder / L"MicrosoftGame.config");
            std::smatch m;
            if (std::regex_search(text, m, std::regex("DefaultDisplayName\\s*=\\s*\"([^\"&]+)\"")) &&
                !m[1].str().starts_with("ms-resource"))
                return clean(wide(m[1]));
        } catch (const std::exception&) {
        }
        return describe(exePath);
    }

    const auto known = exes_.find(path);
    return known == exes_.end() ? std::nullopt : std::optional(known->second);
}

std::wstring GameDetector::describe(const std::wstring& exePath) {
    DWORD ignored = 0;
    std::vector<BYTE> info(GetFileVersionInfoSizeW(exePath.c_str(), &ignored));
    if (!info.empty() && GetFileVersionInfoW(exePath.c_str(), 0, DWORD(info.size()), info.data())) {
        struct Lang { WORD lang, codepage; }* lang = nullptr;
        UINT n = 0;
        if (VerQueryValueW(info.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<void**>(&lang), &n) && n >= sizeof *lang) {
            wchar_t key[64];
            swprintf_s(key, L"\\StringFileInfo\\%04x%04x\\ProductName", lang->lang, lang->codepage);
            wchar_t* text = nullptr;
            if (VerQueryValueW(info.data(), key, reinterpret_cast<void**>(&text), &n) && n > 1)
                if (const std::wstring name = clean(text); !name.empty()) return name;
        }
    }
    return fs::path(exePath).stem();
}

// Unit tests for settings, game detection and the clip index. Works only in
// its own folder under %TEMP%.
#include "../src/app_icon.h"
#include "../src/clip_library.h"
#include "../src/config.h"
#include "../src/game_detect.h"
#include "../src/recorder_link.h"
#include "../src/recycle.h"
#include "../src/startup.h"
#include "../src/text.h"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <thread>

namespace fs = std::filesystem;

static int g_failed = 0;
#define CHECK(x) \
    do { if (!(x)) { printf("FAILED line %d: %s\n", __LINE__, #x); ++g_failed; } } while (0)

static void put(const fs::path& p, size_t bytes) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << std::string(bytes, 'x');
}

static void config() {
    Config c;
    c.clipFolder = L"D:\\Clips \"new\"";
    c.storageLimitGB = 0.5;
    c.exportLimitMB = 9.5;
    c.exportCodec = L"av1";
    c.copyAfterExport = false;
    c.recordCodec = L"av1";
    c.apps = {{L"C:\\Games\\A\\a.exe", L"Pok\u00e9mon", false}, {L"b.exe", L"", true}};
    const Config back = Config::parse(c.json());
    CHECK(back.clipFolder == c.clipFolder && back.apps == c.apps && back.storageLimitGB == 0.5 && back.exportLimitMB == 9.5 && back.exportCodec == L"av1");
    CHECK(Config::parse("{}").exportLimitMB == 20 && Config::parse("{}").exportCodec == L"h264");
    CHECK(!back.copyAfterExport && Config::parse("{}").copyAfterExport);
    CHECK(back.recordCodec == L"av1" && Config::parse("{}").recordCodec == L"h264" && !back.recordsLike(Config()));
    // These four change nothing about a recording, so its buffer is kept.
    Config live;
    live.soundVolume = 0;
    live.microphoneVolume = 150;
    live.pauseWhenMinimized = live.startWithWindows = true;
    const Config liveBack = Config::parse(live.json());
    CHECK(liveBack.soundVolume == 0 && liveBack.microphoneVolume == 150 && liveBack.pauseWhenMinimized && liveBack.startWithWindows);
    CHECK(liveBack.recordsLike(Config()));
    Config setUp;
    setUp.setupDone = true;
    CHECK(Config::parse(setUp.json()).setupDone && !Config::parse(Config().json()).setupDone && !Config::parse("{}").setupDone);
    Config both;
    both.audio = L"game+discord";
    CHECK(Config::parse(both.json()).audio == L"game+discord" && !both.recordsLike(Config()));
    const Config fresh = Config::parse("{}");
    CHECK(fresh.soundVolume == 100 && fresh.microphoneVolume == 100 && !fresh.pauseWhenMinimized && !fresh.startWithWindows);
    CHECK(back.storageLimitBytes() ==512LL * 1024 * 1024);
    CHECK(Config::parse("{}").storageLimitGB == 0);  // never deletes unless asked
    CHECK(back.rule(L"c:\\games\\a\\A.EXE")->name == L"Pok\u00e9mon");
    CHECK(back.rule(L"D:\\x\\B.exe")->ignore);
    CHECK(!back.rule(L"D:\\x\\a.exe"));
    CHECK(back.ignores(L"D:\\x\\B.exe") && !back.ignores(L"C:\\games\\a\\a.exe") && !back.ignores(L"D:\\x\\a.exe"));
    for (const char* bad : {"", "{", "{\"fps\": 0}", "{\"fps\": \"60\"}", "{\"soundVolume\": 201}", "{\"microphoneVolume\": -1}", "{\"startWithWindows\": 1}",
                           "{\"storageLimitGB\": -1}", "{\"hotkey\": \"S\"}",
                            "{\"audio\": \"all\"}", "{\"recordCodec\": \"vp9\"}", "{\"apps\": [{\"exe\": \"a.exe\"}]}", "{\"clipFolder\": \"D:\\Clips\"}"}) {
        bool threw = false;
        try { Config::parse(bad); } catch (const std::exception&) { threw = true; }
        if (!threw) { printf("FAILED: accepted %s\n", bad); ++g_failed; }
    }
}

// The tray and the window each hold their own copy of the settings.
static void configFile(const fs::path& tmp) {
    fs::create_directories(tmp);
    ConfigFile tray(tmp / L"config.json"), window(tmp / L"config.json");
    CHECK(tray.load().hotkey == L"Alt+F10" && fs::exists(tray.path()) && !tray.changed());
    CHECK(window.changed());
    window.load();
    CHECK(!window.changed());

    const auto quiet = [](Config& c) { c.saveSound = false; };
    tray.update([](Config& c) { c.setRule({L"C:\\a.exe", L"", true}); });
    CHECK(window.changed());
    Config c = window.update([](Config& n) { n.bufferSeconds = 90; n.audio = L"game"; });
    CHECK(c.apps.size() == 1 && c.bufferSeconds == 90 && !window.changed() && tray.changed());
    c = tray.update(quiet);
    CHECK(c.bufferSeconds == 90 && c.audio == L"game" && !c.saveSound && c.apps.size() == 1 && !tray.changed());
    CHECK(window.load().json() == c.json());

    // Saves in quick succession, which can fall on the same clock tick, are all noticed.
    int missed = 0;
    for (int i = 0; i < 200; ++i) {
        tray.update([&](Config& n) { n.bufferSeconds = 60 + i % 2; });
        missed += !window.changed();
        window.load();
    }
    CHECK(missed == 0);

    // Nothing to change: a file laid out by hand stays as it is.
    const std::string byHand = "{\"saveSound\": false}";
    writeFile(tray.path(), byHand);
    tray.update(quiet);
    CHECK(readFile(tray.path()) == byHand && !tray.changed());

    // Neither a value that isn't allowed nor a broken file is written over.
    const auto refused = [&](const std::string& text, const std::function<void(Config&)>& edit) {
        writeFile(tray.path(), text);
        bool threw = false;
        try { window.update(edit); } catch (const std::exception&) { threw = true; }
        return threw && readFile(tray.path()) == text;
    };
    CHECK(refused(byHand, [](Config& n) { n.bufferSeconds = 4; }));
    CHECK(refused("{ damaged", quiet));

    // One that can't be read for a moment is tried again; one that is broken waits for an edit.
    const auto fails = [&] {
        try { window.load(); } catch (const std::exception&) { return true; }
        return false;
    };
    CHECK(fails() && !window.changed());
    writeFile(tray.path(), byHand);
    {
        const winrt::file_handle held(CreateFileW(tray.path().c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr));
        CHECK(held && fails() && window.changed());
    }
    CHECK(!window.load().saveSound && !window.changed());
}

static void detection(const fs::path& tmp) {
    const fs::path steam = tmp / L"Steam", lib = tmp / L"Library";
    fs::create_directories(steam / L"steamapps");
    std::string path = utf8(lib.native()), escaped;
    for (const char c : path) escaped += c == '\\' ? "\\\\" : std::string(1, c);
    writeFile(steam / L"steamapps" / L"libraryfolders.vdf", "\"libraryfolders\"\n{\n\"0\"\n{\n\t\"path\"\t\t\"" + escaped + "\"\n}\n}\n");
    fs::create_directories(lib / L"steamapps" / L"common" / L"SDV");
    writeFile(lib / L"steamapps" / L"appmanifest_1.acf",
              "\"AppState\"\n{\n\t\"name\"\t\t\"Stardew Valley\xE2\x84\xA2\"\n\t\"installdir\"\t\t\"SDV\"\n}\n");
    fs::create_directories(tmp / L"Epic");
    writeFile(tmp / L"Epic" / L"a.item", "{\"DisplayName\": \"Hades: II\", \"InstallLocation\": \"E:/Epic/HadesII\", \"AppCategories\": [\"public\", \"games\"]}");
    writeFile(tmp / L"Epic" / L"b.item", "{\"DisplayName\": \"Editor\", \"InstallLocation\": \"E:/Epic/UE\", \"AppCategories\": [\"engines\"]}");
    writeFile(tmp / L"Epic" / L"c.item", "{ damaged");

    GameDetector d;
    d.scanSteam(steam);
    d.scanEpic(tmp / L"Epic");
    d.addKnownExe(L"C:\\Riot\\League of Legends\\Game\\League of Legends.exe");
    d.addKnownExe(L"C:\\Program Files (x86)\\Overwatch\\_retail_\\Overwatch.exe");
    d.addKnownExe(L"C:\\Program Files\\Google\\Chrome\\Application\\chrome.exe");
    d.addKnownExe(L"C:\\Games\\solo.exe");
    const std::wstring agent = L"\"C:\\ProgramData\\Battle.net\\Agent\\Blizzard Uninstaller.exe\" --lang=enUS ";
    d.addBattleNet(agent + L"--uid=fenris --displayname=\"Diablo IV\"", L"C:\\Program Files (x86)\\Diablo IV", L"Diablo IV");
    d.addBattleNet(agent + L"--uid=battle.net --displayname=\"Battle.net\"", L"C:\\Battle.net", L"Battle.net");
    d.addBattleNet(L"C:\\Tools\\unins000.exe", L"C:\\Tools", L"Some tool");
    Config c;
    const auto is = [&](const std::wstring& exe, const wchar_t* game) {
        const auto g = d.resolve(exe, c);
        if (game ? g == std::optional<std::wstring>(game) : !g) return;
        printf("FAILED: %ls -> %ls\n", exe.c_str(), g ? g->c_str() : L"(none)");
        ++g_failed;
    };
    const std::wstring sdv = (lib / L"steamapps" / L"common" / L"SDV").native();
    is(sdv + L"\\Stardew Valley.exe", L"Stardew Valley");
    is(sdv + L"\\StardewModdingAPI.exe", L"Stardew Valley");  // mod loader
    is(sdv + L"\\dotnet\\dotnet.exe", L"Stardew Valley");     // bundled runtime
    is(sdv + L" 2\\game.exe", L"SDV 2");                      // similar folder name, no record
    is(sdv + L"\\UnityCrashHandler64.exe", nullptr);
    is(L"E:\\Epic\\HadesII\\x64\\Hades2.exe", L"Hades: II");
    is(L"E:\\Epic\\UE\\UnrealEditor.exe", nullptr);
    is(L"C:\\Riot\\League of Legends\\Game\\League of Legends.exe", L"League of Legends");
    is(L"C:\\Riot\\League of Legends\\LeagueClientUx.exe", nullptr);
    is(L"C:\\Program Files (x86)\\Overwatch\\_retail_\\Overwatch.exe", L"Overwatch");
    is(L"C:\\Program Files\\Google\\Chrome\\Application\\chrome.exe", nullptr);
    is(L"C:\\Program Files\\VideoLAN\\VLC\\vlc.exe", nullptr);
    is(L"C:\\Program Files\\Other\\thing.exe", nullptr);
    is(L"C:\\Program Files (x86)\\Diablo IV\\Diablo IV.exe", L"Diablo IV");
    is(L"C:\\Program Files (x86)\\Diablo IV\\BlizzardError.exe", nullptr);
    is(L"C:\\Battle.net\\Battle.net.exe", nullptr);
    is(L"C:\\Battle.net\\Helper.exe", nullptr);
    is(L"C:\\Tools\\tool.exe", nullptr);
    is(L"C:\\Games\\solo.exe", L"solo");
    is(L"C:\\Games\\other.exe", nullptr);  // shares a folder with a game, nothing more
    is(L"D:\\SteamLibrary\\steamapps\\common\\wallpaper_engine\\wallpaper64.exe", nullptr);
    is(L"D:\\XboxGames\\Halo Infinite\\Content\\HaloInfinite.exe", L"Halo Infinite");
    is(L"C:\\Windows\\System32\\notepad.exe", nullptr);
    // Only what could be a game is worth reading the stores again for.
    CHECK(GameDetector::canBeGame(L"C:\\Games\\other.exe", c));
    CHECK(!GameDetector::canBeGame(L"C:\\Program Files\\Google\\Chrome\\Application\\Chrome.exe", c));
    CHECK(!GameDetector::canBeGame(L"C:\\Windows\\explorer.exe", c));
    c.setRule({L"C:\\Games\\other.exe", L"", true});
    CHECK(!GameDetector::canBeGame(L"C:\\Games\\other.exe", c));
    c.setRule({sdv + L"\\Stardew Valley.exe", L"Farm", false});
    c.setRule({sdv + L"\\StardewModdingAPI.exe", L"", true});
    c.setRule({L"C:\\Program Files\\VideoLAN\\VLC\\vlc.exe", L"Movies", false});
    is(sdv + L"\\stardew valley.exe", L"Farm");
    is(sdv + L"\\StardewModdingAPI.exe", nullptr);
    is(L"C:\\Program Files\\VideoLAN\\VLC\\vlc.exe", L"Movies");
}

static void library(const fs::path& root) {
    CHECK(ClipLibrary::folderName(L"Hades: II") == L"Hades - II");
    CHECK(ClipLibrary::folderName(L"..") == L"Unknown game");
    CHECK(ClipLibrary::folderName(L"CON") == L"_CON");
    CHECK(ClipLibrary::folderName(L"a/b\\c?") == L"abc");

    const auto clip = [&](const wchar_t* f) { return root / L"A" / f; };
    {
        ClipLibrary lib(root);
        for (const wchar_t* f : {L"1.mp4", L"2.mp4", L"3.mp4", L"4.mp4", L"5.mp4"}) {
            put(clip(f), 100);
            lib.add(clip(f), L"A", L"C:\\a.exe");
        }
        lib.setStarred(L"A\\1.mp4", true);
    }
    put(clip(L"mine.mp4"), 1000);   // never recorded by the app
    put(clip(L"3.mp4"), 150);       // edited since
    ClipLibrary lib(root);          // reloaded from disk
    CHECK(lib.usage().total == 400 && lib.usage().starred == 100);
    CHECK(lib.last()->file == L"A\\5.mp4");

    CHECK(lib.prune(0, L"").deleted.empty());  // off
    CHECK(lib.prune(300, L"", true).deleted.size() == 1 && fs::exists(clip(L"2.mp4")));  // dry run
    CHECK(lib.prune(50, L"").starsOverLimit && fs::exists(clip(L"2.mp4")));
    {
        const winrt::file_handle open(CreateFileW(clip(L"2.mp4").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr));
        const auto p = lib.prune(300, L"A\\5.mp4");
        CHECK(p.deleted.empty() && p.inUse.size() == 1 && fs::exists(clip(L"4.mp4")));
    }
    CHECK(lib.prune(300, L"A\\5.mp4").deleted == std::vector<std::wstring>{L"A\\2.mp4"});
    CHECK(lib.prune(100, L"A\\5.mp4").deleted == std::vector<std::wstring>{L"A\\4.mp4"});
    CHECK(fs::exists(clip(L"1.mp4")) && !fs::exists(clip(L"2.mp4")) && fs::exists(clip(L"3.mp4")) &&
          !fs::exists(clip(L"4.mp4")) && fs::exists(clip(L"5.mp4")) && fs::exists(clip(L"mine.mp4")));

    put(root / L"Old" / L"Old 2026.mp4", 10);
    lib.add(root / L"Old" / L"Old 2026.mp4", L"Old", L"C:\\old.exe");
    put(root / L"New" / L"New 2026.mp4", 10);
    CHECK(lib.countElsewhere(L"c:\\OLD.exe", L"New") == 1);
    CHECK(lib.moveTo(L"C:\\old.exe", L"New").moved == 1);
    CHECK(lib.last()->file == L"New\\New 2026 (2).mp4" && lib.last()->game == L"New");
    CHECK(!fs::exists(root / L"Old") && fs::exists(root / lib.last()->file));

    // The clip browser stars a clip while the tray has the index open.
    ClipLibrary other(root);
    put(root / L"New" / L"New 2027.mp4", 10);
    other.setStarred(lib.last()->file, true);
    lib.add(root / L"New" / L"New 2027.mp4", L"New", L"C:\\old.exe");
    CHECK(std::count_if(lib.clips().begin(), lib.clips().end(), [](const Clip& c) { return c.starred && c.file == L"New\\New 2026 (2).mp4"; }) == 1);
    CHECK(lib.prune(1, L"").starsOverLimit);
    other.refresh();
    CHECK(other.last()->file == L"New\\New 2027.mp4");
    const auto stars = [](const ClipLibrary& l) {
        return std::count_if(l.clips().begin(), l.clips().end(), [](const Clip& c) { return c.starred; });
    };
    const auto before = stars(other);
    const std::vector<std::wstring> two{L"A\\5.mp4", L"New\\New 2027.mp4"};
    other.setStarred(two, true);
    CHECK(stars(ClipLibrary(root)) == before + 2);
    other.setStarred(two, false);
    CHECK(stars(ClipLibrary(root)) == before);
    CHECK(ClipLibrary::exportPath(root, L"New 2027 trim") == root / L"Exports" / L"New 2027 trim.mp4");
    put(root / L"Exports" / L"New 2027 trim.mp4", 10);
    CHECK(ClipLibrary::exportPath(root, L"New 2027 trim") == root / L"Exports" / L"New 2027 trim (2).mp4");
    fs::remove(root / L"Exports" / L"New 2027 trim.mp4");

    // An index that points outside the folder must not delete anything there.
    put(root / L"precious.mp4", 10);
    const fs::path inner = root / L"inner";
    fs::create_directories(inner);
    writeFile(inner / L"clips.json", "{\"clips\": [{\"file\": \"..\\\\precious.mp4\", \"game\": \"\", \"exe\": \"\", \"bytes\": 10, \"starred\": false}]}");
    CHECK(ClipLibrary(inner).prune(1, L"").deleted.empty() && fs::exists(root / L"precious.mp4"));
    writeFile(inner / L"clips.json", "{ damaged");
    CHECK(ClipLibrary(inner).damaged() && fs::exists(inner / L"clips.json.damaged"));
}

// The name as it is on the disk, capitals and all.
static std::wstring onDisk(const fs::path& p) {
    WIN32_FIND_DATAW d;
    const HANDLE h = FindFirstFileW(p.c_str(), &d);
    if (h == INVALID_HANDLE_VALUE) return {};
    FindClose(h);
    return d.cFileName;
}

// What keeps a clip from being deleted while it is exported.
static void paths() {
    const fs::path clip = L"D:\\Clips\\Hades\\Pok\u00c9mon 1.mp4";
    CHECK(samePath(clip, clip));
    CHECK(samePath(clip, L"d:\\clips\\HADES\\pok\u00e9mon 1.MP4"));
    CHECK(samePath(clip, L"D:/Clips/Hades/Pok\u00c9mon 1.mp4"));
    CHECK(samePath(clip, L"D:\\Clips\\Other\\..\\.\\Hades\\Pok\u00c9mon 1.mp4"));
    // The same file after the clip folder was changed to the one above, or to the game's own.
    CHECK(samePath(clip, fs::path(L"D:\\") / L"clips\\Hades\\Pok\u00c9mon 1.mp4"));
    CHECK(samePath(clip, fs::path(L"D:\\Clips\\Hades\\") / L"Pok\u00c9mon 1.mp4"));
    CHECK(!samePath(clip, L"E:\\Clips\\Hades\\Pok\u00c9mon 1.mp4"));  // the same name in another folder
    CHECK(!samePath(clip, L"D:\\Clips\\Hades\\Pok\u00c9mon 10.mp4"));
    CHECK(!samePath(clip, L""));
}

static void capitals(const fs::path& root) {
    put(root / L"hades" / L"hades 2026.mp4", 10);
    put(root / L"hades" / L"my run.mp4", 10);
    ClipLibrary lib(root);
    lib.add(root / L"hades" / L"hades 2026.mp4", L"hades", L"C:\\h.exe");
    lib.add(root / L"hades" / L"my run.mp4", L"hades", L"C:\\h.exe");
    const auto starred = [&](size_t i) { return ClipLibrary(root).clips().at(i).starred; };
    lib.setStarred(L"Hades\\HADES 2026.mp4", true);
    CHECK(starred(0) && !starred(1));
    lib.setStarred(std::vector<std::wstring>{L"HADES\\hades 2026.mp4", L"HADES\\My Run.mp4"}, true);
    CHECK(starred(0) && starred(1));

    const auto m = lib.moveTo(L"C:\\h.exe", L"Hades");
    CHECK(m.moved == 2 && m.failed == 0);
    CHECK(lib.clips()[0].file == L"Hades\\Hades 2026.mp4" && lib.clips()[1].file == L"Hades\\my run.mp4");
    CHECK(lib.clips()[0].game == L"Hades" && lib.clips()[0].starred && lib.clips()[1].starred);
    CHECK(onDisk(root / L"hades") == L"Hades" && onDisk(root / L"hades" / L"hades 2026.mp4") == L"Hades 2026.mp4");
    CHECK(std::distance(fs::directory_iterator(root / L"Hades"), {}) == 2);
    CHECK(lib.countElsewhere(L"C:\\h.exe", L"Hades") == 0 && lib.usage().total == 20);
}

// Renaming one clip, and filing chosen clips under another game.
static void renaming(const fs::path& root) {
    put(root / L"API" / L"API 1.mp4", 10);
    put(root / L"API" / L"API 2.mp4", 10);
    put(root / L"Valley" / L"Valley 1.mp4", 10);
    put(root / L"Exports" / L"mine.mp4", 10);
    ClipLibrary lib(root);
    lib.add(root / L"API" / L"API 1.mp4", L"API", L"C:\\a.exe");
    lib.add(root / L"API" / L"API 2.mp4", L"API", L"C:\\b.exe");
    lib.add(root / L"Valley" / L"Valley 1.mp4", L"Valley", L"C:\\v.exe");
    lib.setStarred(L"API\\API 1.mp4", true);
    const auto throws = [&](const std::wstring& file, const std::wstring& name) {
        try {
            lib.rename(file, name);
            return false;
        } catch (const std::runtime_error&) {
            return true;
        }
    };

    CHECK(lib.rename(L"api\\api 1.mp4", L"Best: run?") == L"api\\Best - run.mp4");
    CHECK(lib.clips()[0].starred && fs::exists(root / L"API" / L"Best - run.mp4") && lib.usage().total == 30);
    CHECK(throws(L"API\\API 2.mp4", L"best - RUN") && throws(L"API\\API 2.mp4", L" ?. ") && fs::exists(root / L"API" / L"API 2.mp4"));
    CHECK(lib.rename(L"API\\API 2.mp4", L"api 2") == L"API\\api 2.mp4" && onDisk(root / L"API" / L"API 2.mp4") == L"api 2.mp4");
    CHECK(lib.rename(L"API\\api 2.mp4", L"API 2") == L"API\\API 2.mp4");
    CHECK(lib.rename(L"Exports\\mine.mp4", L"yours") == L"Exports\\yours.mp4" && lib.clips().size() == 3);

    auto m = lib.moveFiles({L"API\\api 2.MP4", L"Exports\\yours.mp4"}, L"Valley");
    CHECK(m.moved == 1 && m.failed == 0 && m.files.size() == 1 && m.files[0].second == L"Valley\\Valley 2.mp4");
    CHECK(lib.clips()[0].game == L"API" && lib.clips()[1].game == L"Valley" && fs::exists(root / L"Exports" / L"yours.mp4"));
    m = lib.moveFiles({L"API\\Best - run.mp4"}, L"Valley");
    CHECK(m.moved == 1 && !fs::exists(root / L"API") && lib.games() == std::vector<std::wstring>{L"Valley"});
    CHECK(ClipLibrary(root).clips()[0].starred && ClipLibrary(root).clips()[0].file == L"Valley\\Best - run.mp4");
}

// Only the newest exports stay.
static void exportsPruned(const fs::path& root) {
    ClipLibrary lib(root);
    CHECK(lib.pruneExports().deleted.empty());  // no folder yet
    const auto now = fs::file_time_type::clock::now();
    const auto add = [&](const fs::path& name, int minutesOld) {
        put(root / name, 10);
        fs::last_write_time(root / name, now - std::chrono::minutes(minutesOld));
        return root / name;
    };
    const fs::path folder = L"Exports";
    lib.add(add(L"A\\first.mp4", 900), L"A", L"C:\\a.exe");  // nothing is deleted without an index
    // Names run against the ages, so an order by name would fail.
    std::vector<fs::path> newest;
    for (int i = 1; i <= 15; ++i) newest.push_back(add(folder / (L"clip " + std::to_wstring(100 - i) + L" trim.mp4"), 10 * i));
    const auto kept = [&] { return std::all_of(newest.begin(), newest.end(), [](const auto& p) { return fs::exists(p); }); };
    CHECK(lib.pruneExports().deleted.empty() && kept());  // 15 is not too many

    const fs::path skip = add(folder / L"skip trim.mp4", 900), fresh = add(folder / L"fresh trim.mp4", 0);
    const fs::path game = add(folder / L"Exports 2026 trim.mp4", 900);  // recorded in a game called "Exports"
    lib.add(game, L"Exports", L"C:\\e.exe");
    const std::vector<fs::path> others{add(folder / L"notes trim.txt", 900), add(folder / L"Mine" / L"deeper trim.mp4", 900),
                                       add(L"A\\clip trim.mp4", 900), add(L"beside trim.mp4", 900),
                                       // not named by the app
                                       add(folder / L"holiday.mp4", 900), add(folder / L"trim.mp4", 900),
                                       add(folder / L"a trimmed.mp4", 900), add(folder / L"a trim (copy).mp4", 900),
                                       add(folder / L"a trim 2.mp4", 900), add(folder / L"a MB.mp4", 900),
                                       add(folder / L"a 20MB HEVC.mp4", 900), add(folder / L"a20MB.mp4", 900)};
    // Oldest last, the order they are deleted in.
    const std::vector<std::wstring> old{L"Exports\\a trim.MP4",       L"Exports\\z trim (2).mp4",   L"Exports\\b YouTube.mp4",
                                        L"Exports\\b YouTube (3).mp4", L"Exports\\c 20MB.mp4",       L"Exports\\c 19.5MB (12).mp4",
                                        L"Exports\\c 20MB AV1.mp4",    L"Exports\\c 20MB AV1 (2).mp4"};
    for (size_t i = 0; i < old.size(); ++i) add(old[i], 400 + int(i));
    const auto p = lib.pruneExports(15, root / L"EXPORTS" / L"Skip Trim.mp4");
    CHECK(p.deleted == old && p.inUse.empty());
    CHECK(std::none_of(old.begin(), old.end(), [&](const auto& f) { return fs::exists(root / f); }));
    CHECK(kept() && fs::exists(skip) && fs::exists(fresh) && fs::exists(game));
    CHECK(std::all_of(others.begin(), others.end(), [](const auto& f) { return fs::exists(f); }));

    {  // One that is open stays, without an error, and goes the next time.
        const winrt::file_handle open(CreateFileW(skip.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr));
        CHECK(lib.pruneExports().inUse.size() == 1 && fs::exists(skip));
    }
    CHECK(lib.pruneExports().deleted.size() == 1 && !fs::exists(skip) && kept());
}

// Without a good index, no export is deleted.
static void exportsKeptWithoutIndex(const fs::path& root) {
    const fs::path index = root / L"clips.json", old = root / L"Exports" / L"a trim.mp4";
    put(old, 10);
    fs::last_write_time(old, fs::file_time_type::clock::now() - std::chrono::hours(9));
    const auto untouched = [&](ClipLibrary& l) {
        const auto p = l.pruneExports(0);
        return p.deleted.empty() && p.inUse.empty() && fs::exists(old);
    };
    ClipLibrary lib(root);
    CHECK(untouched(lib) && !lib.damaged());  // missing
    writeFile(index, "{ damaged");
    CHECK(untouched(lib) && lib.damaged());
    CHECK(lib.takeDamaged() && untouched(lib));  // told, and now set aside
    put(root / L"A" / L"1.mp4", 10);
    lib.add(root / L"A" / L"1.mp4", L"A", L"a.exe");
    CHECK(lib.pruneExports(0).deleted.size() == 1 && !fs::exists(old));  // a good one again
}

// The index goes bad while the app is running, not before it starts.
static void damagedLater(const fs::path& root) {
    const fs::path index = root / L"clips.json";
    put(root / L"A" / L"1.mp4", 10);
    put(root / L"A" / L"2.mp4", 10);
    ClipLibrary lib(root);
    lib.add(root / L"A" / L"1.mp4", L"A", L"a.exe");
    CHECK(!lib.takeDamaged());
    writeFile(index, "{ damaged");
    lib.refresh();
    CHECK(lib.damaged() && lib.clips().empty() && fs::exists(root / L"clips.json.damaged"));
    CHECK(lib.takeDamaged() && !lib.damaged() && !lib.takeDamaged());  // told once
    lib.refresh();
    CHECK(!lib.damaged());
    writeFile(index, "{ damaged again");
    lib.add(root / L"A" / L"2.mp4", L"A", L"a.exe");  // reads it again as well
    CHECK(lib.takeDamaged() && lib.clips().size() == 1);
    CHECK(ClipLibrary(root).clips().size() == 1 && fs::exists(root / L"A" / L"1.mp4"));
}

static void defaultFolder(const fs::path& videos) {
    fs::create_directories(videos);
    CHECK(ClipLibrary::defaultFolderIn(videos) == videos / L"Clips and Snips");
    put(videos / L"Clipper", 1);  // a file of that name is no clip folder
    CHECK(ClipLibrary::defaultFolderIn(videos) == videos / L"Clips and Snips");
    fs::remove(videos / L"Clipper");
    fs::create_directories(videos / L"Clips and Snips");
    fs::create_directories(videos / L"Clipper");
    CHECK(ClipLibrary::defaultFolderIn(videos) == videos / L"Clipper");  // clips from before the rename stay in view
}

// Under a name of its own, as the real recorder may be running.
static void recorderLink() {
    const std::wstring name = L"Local\\ClipsAndSnipsTest" + std::to_wstring(GetCurrentProcessId());
    CHECK(!readRecorder(name.c_str()));
    {
        RecorderPublisher link(name.c_str());
        CHECK(link.ok() && readRecorder(name.c_str()) == RecorderState());
        RecorderState s{RecorderState::Buffering, true, HWND(0x1234), L"Pok\u00e9mon", L"C:\\a.exe", L"Title", 5LL << 30, 6LL << 30, 42, 60};
        link.publish(s);
        CHECK(readRecorder(name.c_str()) == s);
        CHECK(readLevels(name.c_str()) == RecorderLevels());  // no track yet
        link.publishLevels({0.5f, 0});
        CHECK((readLevels(name.c_str()) == RecorderLevels{0.5f, 0}) && readRecorder(name.c_str()) == s);
        link.publish({});  // nothing is left of the longer texts
        CHECK(readRecorder(name.c_str()) == RecorderState());
        s.game = std::wstring(126, L'x') + L"\U0001F3AE!";  // the cut would fall inside the emoji
        link.publish(s);
        CHECK(readRecorder(name.c_str())->game == std::wstring(126, L'x'));

        // A reader never sees half of one state and half of another.
        std::atomic<bool> stop{false};
        std::thread writer([&] {
            for (int i = 0; !stop; ++i) {
                RecorderState w;
                w.bufferKeep = i % 26;
                w.title = std::wstring(200, wchar_t(L'a' + i % 26));
                link.publish(w);
                if (i % 50 == 0) Sleep(0);
            }
        });
        int read = 0, torn = 0;
        for (int i = 0; i < 20000; ++i)
            if (const auto r = readRecorder(name.c_str()); r && r->title.size() == 200) {
                ++read;
                torn += r->title != std::wstring(200, wchar_t(L'a' + r->bufferKeep));
            }
        stop = true;
        writer.join();
        CHECK(read > 1000 && torn == 0);
    }
    CHECK(!readRecorder(name.c_str()));  // the recorder ended
    CHECK(readLevels(name.c_str()) == RecorderLevels());
}

// In a key of its own, so nothing here really starts with Windows.
static void startup() {
    const std::wstring key = L"Software\\ClipsAndSnipsTest" + std::to_wstring(GetCurrentProcessId());
    const auto entry = [&] {
        wchar_t v[300] = L"";
        DWORD size = sizeof v;
        RegGetValueW(HKEY_CURRENT_USER, key.c_str(), L"ClipsAndSnips", RRF_RT_REG_SZ, nullptr, v, &size);
        return std::wstring(v);
    };
    const std::wstring a = L"C:\\My apps\\ClipsAndSnips.exe", b = L"D:\\ClipsAndSnips.exe";
    setStartup(false, a, key.c_str());  // nothing to remove
    CHECK(entry().empty());
    setStartup(true, a, key.c_str());
    CHECK(entry() == L"\"" + a + L"\"");
    setStartup(false, b, key.c_str());  // another copy's entry stays
    CHECK(entry() == L"\"" + a + L"\"");
    setStartup(true, b, key.c_str());  // the folder was moved
    CHECK(entry() == L"\"" + b + L"\"");
    setStartup(false, b, key.c_str());
    CHECK(entry().empty());
    RegDeleteTreeW(HKEY_CURRENT_USER, key.c_str());
}

static void icons() {
    wchar_t windows[MAX_PATH];
    GetWindowsDirectoryW(windows, MAX_PATH);
    for (const int size : {18, 40}) {
        const auto px = appIcon(windows + std::wstring(L"\\explorer.exe"), size);
        CHECK(px.size() == size_t(size) * size);
        CHECK(std::any_of(px.begin(), px.end(), [](uint32_t p) { return p >> 24 == 255; }));
    }
    CHECK(appIcon(L"C:\\no such file.exe", 40).empty() && appIcon(L"", 40).empty());
}

// With paths: only prints which game each is, going by what is installed here.
// With --recycle and a file: moves it to the Recycle Bin.
int wmain(int argc, wchar_t** argv) {
    if (argc == 3 && argv[1] == std::wstring(L"--recycle")) {
        winrt::init_apartment(winrt::apartment_type::single_threaded);
        try {
            recycle(argv[2]);
            puts("in the Recycle Bin");
            return 0;
        } catch (const std::exception& e) {
            printf("not recycled: %s\n", e.what());
            return 1;
        }
    }
    if (argc > 1) {
        GameDetector d;
        d.scan();
        for (int i = 1; i < argc; ++i) printf("%ls -> %ls\n", argv[i], d.resolve(argv[i], {}).value_or(L"(none)").c_str());
        return 0;
    }
    winrt::init_apartment();
    const fs::path tmp = fs::canonical(fs::temp_directory_path()) / (L"clipper-test-" + std::to_wstring(GetCurrentProcessId()));
    try {
        config();
        paths();
        configFile(tmp / L"config");
        detection(tmp / L"detect");
        library(tmp / L"clips");
        capitals(tmp / L"capitals");
        renaming(tmp / L"renaming");
        exportsPruned(tmp / L"exports");
        exportsKeptWithoutIndex(tmp / L"noindex");
        damagedLater(tmp / L"damaged");
        defaultFolder(tmp / L"videos");
        recorderLink();
        startup();
        icons();
    } catch (const std::exception& e) {
        printf("FAILED: %s\n", e.what());
        ++g_failed;
    }
    std::error_code ec;
    fs::remove_all(tmp, ec);
    puts(g_failed ? "library tests FAILED" : "library tests passed");
    return g_failed != 0;
}

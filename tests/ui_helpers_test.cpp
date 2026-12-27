// What the clip browser shows, worked out without a window: titles, times, totals, tracks, memory and the merge panel.
// The argument picks one part; without it all of them run.
#include "../src/browser_ui_helpers.h"
#include "../src/audio_mix.h"
#include "../src/clip_library.h"
#include "../src/ring_buffer.h"
#include "../src/text.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace fs = std::filesystem;

static int g_failed = 0;
#define CHECK(x) \
    do { if (!(x)) { printf("FAILED line %d: %s\n", __LINE__, #x); ++g_failed; } } while (0)

static void same(int line, const std::string& got, const std::string& want) {
    if (got == want) return;
    printf("FAILED line %d: got \"%s\", not \"%s\"\n", line, got.c_str(), want.c_str());
    ++g_failed;
}
#define SAME(got, want) same(__LINE__, got, want)

#define DOT "  \xC2\xB7  "

// ---- titles

static std::string title(const wchar_t* file, const wchar_t* game, bool exported = false) {
    return titleOf(fs::path(file).stem(), game, exported);
}

static void titles() {
    const wchar_t* lol = L"League of Legends";
    SAME(title(L"League of Legends 2026-12-26 20-37-20.mp4", lol), "League of Legends");
    SAME(title(L"League of Legends 2026-12-26 20-37-20 (2).mp4", lol), "League of Legends");
    // The game's own name, also where a file can't have all of it.
    const std::wstring game = L"Half-Life: Alyx";
    CHECK(ClipLibrary::folderName(game) != game);
    SAME(titleOf(ClipLibrary::folderName(game) + L" 2026-12-26 20-37-20", game, false), "Half-Life: Alyx");

    SAME(title(L"League of Legends 2026-12-26 20-37-20 20MB AV1.mp4", L"Exports", true), "League of Legends 20MB AV1");
    SAME(title(L"League of Legends 2026-12-26 20-37-20.mp4", L"Exports", true), "League of Legends");

    SAME(title(L"Baron steal.mp4", lol), "Baron steal");
    SAME(title(L"Baron steal 2026.mp4", lol), "Baron steal 2026");
    // With words after the time it was renamed, unless it is an export.
    SAME(title(L"League of Legends 2026-12-26 20-37-20 baron steal.mp4", lol), "League of Legends 2026-12-26 20-37-20 baron steal");
    SAME(title(L"2026-12-26 20-37-20.mp4", lol), "2026-12-26 20-37-20");
}

// ---- times

// 2026-12-26 at this time, on this PC's clock.
static std::string at(int hour, int minute) {
    SYSTEMTIME local{}, utc{};
    local.wYear = 2026;
    local.wMonth = 12;
    local.wDay = 26;
    local.wHour = WORD(hour);
    local.wMinute = WORD(minute);
    FILETIME f{};
    CHECK(TzSpecificLocalTimeToSystemTime(nullptr, &local, &utc) && SystemTimeToFileTime(&utc, &f));
    return localTime(fs::file_time_type(fs::file_time_type::duration((int64_t(f.dwHighDateTime) << 32) | f.dwLowDateTime)));
}

static void times() {
    SAME(at(0, 5), "2026-12-26 12:05 AM");
    SAME(at(9, 7), "2026-12-26 9:07 AM");
    SAME(at(11, 59), "2026-12-26 11:59 AM");
    SAME(at(12, 0), "2026-12-26 12:00 PM");
    SAME(at(16, 0), "2026-12-26 4:00 PM");
    SAME(at(20, 37), "2026-12-26 8:37 PM");
    SAME(at(20, 37).substr(0, 10), "2026-12-26");  // the window takes the two apart by position
    SAME(at(20, 37).substr(11), "8:37 PM");

    SAME(clock(0), "0:00.0");
    SAME(clock(59.96), "1:00.0");  // never 0:60.0
    SAME(clock(-1), "0:00.0");
    SAME(clock(61.4, false), "1:01");
    SAME(clock(3600, false), "60:00");
    SAME(timestamp(61.2345), "1:01.235");
    SAME(timestamp(-0.5), "0:00.000");

    const TrimParts brief = trimParts(2.0, 11.1, false);
    CHECK(brief.size() == 1);
    SAME(std::string(brief[0].first) + " " + brief[0].second, "Trim: 9.1s");

    // Ends that were dragged too far stay in the clip and leave a frame between them.
    const double frame = 1.0 / 50, length = 60;
    CHECK(clampIn(-5, 30, frame) == 0);
    CHECK(clampIn(12, 30, frame) == 12);
    CHECK(clampIn(40, 30, frame) == 30 - frame);
    CHECK(clampIn(5, 0.01, frame) == 0);
    CHECK(clampOut(75, 10, frame, length) == length);
    CHECK(clampOut(42, 10, frame, length) == 42);
    CHECK(clampOut(3, 10, frame, length) == 10 + frame);
    CHECK(clampOut(3, length, frame, length) == length);
    const auto ends = [](const TrimParts& parts) {
        std::string s;
        for (const auto& [name, value] : parts) s += std::string(name) + " " + value + ";";
        return s;
    };
    SAME(ends(trimParts(clampIn(-5, 30, frame), clampOut(75, 0, frame, length), true)), "In 0:00.000;Out 1:00.000;Length 1:00.000;");
    SAME(ends(trimParts(clampIn(40, 30, frame), 30, true)), "In 0:29.980;Out 0:30.000;Length 0:00.020;");
}

// ---- storage

static void storage() {
    constexpr int64_t kGB = int64_t(1) << 30;
    SAME(StorageSplit().text(), "0 clips, 0.0 GB");

    CHECK(isExport(L"Exports\\a 20MB AV1.mp4", false) && isExport(L"EXPORTS\\a.mp4", false));
    CHECK(!isExport(L"Exports\\a.mp4", true));  // in the index, so it is a clip
    CHECK(!isExport(L"League of Legends\\Exports\\a.mp4", false) && !isExport(L"a.mp4", false));

    const struct { const wchar_t* file; bool indexed; int64_t bytes; } files[] = {
        {L"League of Legends\\a.mp4", true, 2 * kGB}, {L"Diablo IV\\b.mp4", true, kGB}, {L"Exports\\c.mp4", true, kGB / 2},
        {L"Exports\\a 20MB AV1.mp4", false, kGB / 4}, {L"exports\\b.mp4", false, kGB / 4},
        {L"holiday.mp4", false, 4 * kGB}, {L"Diablo IV\\copied here.mp4", false, kGB}, {L"League of Legends\\old.mp4", false, kGB}};
    StorageSplit s;
    int64_t all = 0;
    for (const auto& f : files) {
        s.add(f.indexed, isExport(f.file, f.indexed), f.bytes);
        all += f.bytes;
    }
    CHECK(s.clips == 3 && s.exports == 2 && s.others == 3);
    CHECK(s.clipBytes == 3 * kGB + kGB / 2 && s.exportBytes == kGB / 2 && s.otherBytes == 6 * kGB);
    CHECK(s.clips + s.exports + s.others == std::size(files) && s.clipBytes + s.exportBytes + s.otherBytes == all);
    SAME(s.text(), "3 clips, 3.5 GB" DOT "5 exports and other files, 6.5 GB");

    StorageSplit clip;
    clip.add(true, true, kGB);  // both at once can't be, but would still count once
    CHECK(clip.clips == 1 && clip.exports == 0 && clip.exportBytes == 0);
    SAME(clip.text(), "1 clips, 1.0 GB");
}

// ---- tracks

// Such as "Mix-1 Game0": each row's name and track.
static std::string rowsOf(const std::vector<std::string>& titles) {
    std::string s;
    for (const TrackRow& r : trackRows(titles)) s += (s.empty() ? "" : " ") + r.name + std::to_string(r.track);
    return s;
}

static void tracks() {
    SAME(rowsOf({"Game", "Discord", "Microphone"}), "Mix-1 Game0 Discord1 Mic2");
    SAME(missingTracks({"Game", "Discord", "Microphone"}), "");
    SAME(rowsOf({"Microphone", "Game", "Discord"}), "Mix-1 Game1 Discord2 Mic0");  // always in the same order

    // No row for what isn't there, but a note.
    SAME(rowsOf({"Game", "Microphone"}), "Mix-1 Game0 Mic1");
    SAME(missingTracks({"Game", "Microphone"}), "No Discord track");
    SAME(rowsOf({"Game", "Discord"}), "Mix-1 Game0 Discord1");
    SAME(missingTracks({"Game", "Discord"}), "No Mic track");
    SAME(rowsOf({"Game"}), "Mix-1 Game0");
    SAME(missingTracks({"Game"}), "No Discord or Mic track");
    SAME(rowsOf({}), "Mix-1");
    SAME(missingTracks({}), "No sound in this clip");

    // An export with all of its sound in one track.
    SAME(rowsOf({kMixTitle}), "Mix-1 Game+Mic0");
    SAME(missingTracks({kMixTitle}), "");

    SAME(rowsOf({"System audio", "Microphone"}), "Mix-1 System0 Mic1");
    const std::string other = trackRows({std::string(40, 'x')}).back().name;
    SAME(other, std::string(23, 'x') + "\xE2\x80\xA6");
}

// ---- memory for the replay

static void memory() {
    constexpr uint64_t kGB = uint64_t(1) << 30;
    static_assert(ringLimit(8 * kGB) == 2 * kGB && ringLimit(16 * kGB) == 4 * kGB && ringLimit(64 * kGB) == 4 * kGB);
    const size_t quarter = ringLimit(8 * kGB), full = ringLimit(64 * kGB);

    // 30 Mbps x 1.4 is 5.25 MB a second; 3 s more than asked for are kept.
    const RingSize minute = ringSizeFor(30'000'000, 60, full);
    CHECK(minute.keep == 60 && minute.bytes == size_t(5'250'000) * 63);
    CHECK(std::abs(rateOfBuffer(int64_t(minute.bytes), minute.keep) - 30e6) < 1);
    const ReplayMemory normal = replayMemory(30e6, 60, full);
    SAME(normal.about, "About 315 MB of RAM at 30 Mbps, while a game is recorded.");
    SAME(normal.warning, "");
    SAME(normal.notice, "");

    // The notice alone: long, but it fits.
    SAME(replayMemory(30e6, 300, full).notice, "");
    const ReplayMemory longer = replayMemory(30e6, 301, full);
    SAME(longer.about, "About 1.5 GB of RAM at 30 Mbps, while a game is recorded.");
    SAME(longer.warning, "");
    SAME(longer.notice, "A long replay can reserve up to 4.0 GB of RAM, which the game then can't use.");

    // Too long for a quarter of 8 GB: shortened, and it says so.
    const RingSize cut = ringSizeFor(30'000'000, 600, quarter);
    CHECK(cut.keep == 406 && cut.bytes <= quarter);
    const ReplayMemory shorter = replayMemory(30e6, 600, quarter);
    SAME(shorter.about, "About 2.0 GB of RAM at 30 Mbps, while a game is recorded.");
    SAME(shorter.warning, "Only 406 s fit in 2.0 GB at this bitrate. Lower it for longer clips.");
    SAME(shorter.notice, "A long replay can reserve up to 2.0 GB of RAM, which the game then can't use.");
    SAME(replayMemory(30e6, 406, quarter).warning, "");
    CHECK(!replayMemory(30e6, 407, quarter).warning.empty());

    const ReplayMemory none = replayMemory(10e9, 60, full);
    SAME(none.about, "");
    SAME(none.warning, "Not even 5 s fit in 4.0 GB at this bitrate. Lower it.");
}

// ---- several clips at once

static void merge() {
    CHECK(!canMerge(0) && !canMerge(1) && canMerge(2));  // the panel shows from two on
    SAME(mergeSummary({}), "0 clips" DOT "0:00" DOT "0.0 MB");
    SAME(mergeSummary({{30.4, 5'000'000}}), "1 clips" DOT "0:30" DOT "5.0 MB");

    const std::vector<MergePart> clips{{30.4, 40'000'000}, {60.4, 80'000'000}, {5.4, 1'500'000}};
    std::vector<std::wstring> order{L"0", L"1", L"2"};
    const auto summary = [&] {
        std::vector<MergePart> parts;
        for (const auto& name : order) parts.push_back(clips[size_t(std::stoi(name))]);
        return mergeSummary(parts);
    };
    const std::string total = "3 clips" DOT "1:36" DOT "122 MB";  // rounded once, not per clip
    SAME(summary(), total);
    moveClip(order, 0, 2);
    CHECK((order == std::vector<std::wstring>{L"1", L"2", L"0"}));
    SAME(summary(), total);
    moveClip(order, 2, 1);
    CHECK((order == std::vector<std::wstring>{L"1", L"0", L"2"}));
    SAME(summary(), total);
    moveClip(order, 1, 1);
    CHECK((order == std::vector<std::wstring>{L"1", L"0", L"2"}));

    // No total time until all lengths are known; one that can't be read counts as 0.
    SAME(mergeSummary({{30.0, 1'000'000}, {std::nullopt, 1'000'000}}), "2 clips" DOT "\xE2\x80\xA6" DOT "2.0 MB");
    SAME(mergeSummary({{30.0, 1'000'000}, {0.0, 1'000'000}}), "2 clips" DOT "0:30" DOT "2.0 MB");
}

int main(int argc, char** argv) {
    const struct { const char* name; void (*run)(); } parts[] = {
        {"titles", titles}, {"times", times}, {"storage", storage}, {"tracks", tracks}, {"memory", memory}, {"merge", merge}};
    int ran = 0;
    for (const auto& p : parts) {
        if (argc > 1 && strcmp(argv[1], p.name)) continue;
        const int before = g_failed;
        p.run();
        printf("%s %s\n", p.name, g_failed == before ? "passed" : "FAILED");
        ++ran;
    }
    if (!ran) printf("FAILED: no part \"%s\"\n", argv[1]);
    return g_failed || !ran;
}

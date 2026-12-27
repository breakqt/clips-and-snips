#include "browser_ui_helpers.h"
#include "audio_mix.h"
#include "clip_library.h"
#include "ring_buffer.h"
#include "text.h"
#include <algorithm>
#include <cmath>
#include <regex>

namespace fs = std::filesystem;

std::string clock(double t, bool fraction) {
    char buf[32];
    if (fraction) {
        const int64_t tenths = std::llround(std::max(t, 0.0) * 10);
        snprintf(buf, sizeof buf, "%lld:%02lld.%lld", tenths / 600, tenths / 10 % 60, tenths % 10);
    } else {
        const int64_t s = std::llround(std::max(t, 0.0));
        snprintf(buf, sizeof buf, "%lld:%02lld", s / 60, s % 60);
    }
    return buf;
}

std::string gigabytes(int64_t bytes) {
    char buf[32];
    snprintf(buf, sizeof buf, "%.1f GB", double(bytes) / (1024.0 * 1024 * 1024));
    return buf;
}

std::string megabytes(int64_t bytes) {
    char buf[32];
    snprintf(buf, sizeof buf, bytes < 10'000'000 ? "%.1f MB" : "%.0f MB", double(bytes) / 1e6);
    return buf;
}

std::string timestamp(double t) {
    char buf[32];
    const int64_t ms = std::llround(std::max(t, 0.0) * 1000);
    snprintf(buf, sizeof buf, "%lld:%02lld.%03lld", ms / 60000, ms / 1000 % 60, ms % 1000);
    return buf;
}

std::string tenths(double seconds) {
    char buf[32];
    snprintf(buf, sizeof buf, "%.1fs", seconds);
    return buf;
}

std::string localTime(fs::file_time_type time) {
    const auto ticks = uint64_t(time.time_since_epoch().count());  // the same as a FILETIME's
    const FILETIME f{DWORD(ticks), DWORD(ticks >> 32)};
    SYSTEMTIME utc, t;
    if (!FileTimeToSystemTime(&f, &utc) || !SystemTimeToTzSpecificLocalTime(nullptr, &utc, &t)) return "";
    char buf[32];
    snprintf(buf, sizeof buf, "%04d-%02d-%02d %d:%02d %s", t.wYear, t.wMonth, t.wDay, t.wHour % 12 ? t.wHour % 12 : 12, t.wMinute,
             t.wHour < 12 ? "AM" : "PM");
    return buf;
}

std::string shortened(std::wstring s, size_t max) {
    if (s.size() > max) {
        s.resize(IS_HIGH_SURROGATE(s[max - 2]) ? max - 2 : max - 1);
        s += L'\x2026';
    }
    return utf8(s);
}

std::string titleOf(const std::wstring& stem, const std::wstring& game, bool exported) {
    static const std::wregex saved(LR"(^(.+) \d{4}-\d\d-\d\d \d\d-\d\d-\d\d(?: \(\d+\))?( .+)?$)");
    std::wsmatch m;
    if (!std::regex_match(stem, m, saved) || (m[2].matched && !exported)) return utf8(stem);
    // A file name can't have all that a game's name can.
    return utf8(m[1] == ClipLibrary::folderName(game) ? game : m[1].str() + m[2].str());
}

double clampIn(double t, double out, double frame) { return std::clamp(t, 0.0, std::max(0.0, out - frame)); }
double clampOut(double t, double in, double frame, double length) { return std::clamp(t, std::min(in + frame, length), length); }

TrimParts trimParts(double in, double out, bool ends) {
    if (ends) return {{"In", timestamp(in)}, {"Out", timestamp(out)}, {"Length", timestamp(out - in)}};
    return {{"Trim:", tenths(out - in)}};
}

bool isExport(const fs::path& file, bool indexed) { return !indexed && lower(*file.begin()) == L"exports"; }

void StorageSplit::add(bool indexed, bool exported, int64_t bytes) {
    ++(indexed ? clips : exported ? exports : others);
    (indexed ? clipBytes : exported ? exportBytes : otherBytes) += bytes;
}

std::string StorageSplit::text() const {
    std::string s = std::to_string(clips) + " clips, " + gigabytes(clipBytes);
    if (const size_t rest = exports + others) s += "  \xC2\xB7  " + std::to_string(rest) + " exports and other files, " + gigabytes(exportBytes + otherBytes);
    return s;
}

std::vector<TrackRow> trackRows(const std::vector<std::string>& titles) {
    std::vector<TrackRow> out{{"Mix", kMix}, {"Game", kNone}, {"Discord", kNone}, {"Mic", kNone}};
    std::vector<int> rest;
    for (int i = 0; i < int(titles.size()); ++i) {
        const std::string& title = titles[size_t(i)];
        const size_t slot = title == "Game" ? 1 : title == "Discord" ? 2 : title == "Microphone" ? 3 : 0;
        if (slot && out[slot].track == kNone) out[slot].track = i;
        else rest.push_back(i);
    }
    // Others keep their names: the PC's whole sound, or whatever a file from elsewhere has.
    for (const int i : rest) {
        const std::string& title = titles[size_t(i)];
        const TrackRow row{title == "System audio" ? "System" : title == kMixTitle ? "Game+Mic" : shortened(wide(title), 24), i};
        const auto free = std::find_if(out.begin(), out.end(), [](const TrackRow& r) { return r.track == kNone; });
        if (free != out.end()) *free = row;
        else out.push_back(row);
    }
    std::erase_if(out, [](const TrackRow& r) { return r.track == kNone; });
    return out;
}

std::string missingTracks(const std::vector<std::string>& titles) {
    if (titles.empty()) return "No sound in this clip";
    const auto has = [&](const char* title) { return std::find(titles.begin(), titles.end(), title) != titles.end(); };
    if (has(kMixTitle)) return "";
    const bool discord = has("Discord"), mic = has("Microphone");
    return discord && mic ? "" : discord ? "No Mic track" : mic ? "No Discord track" : "No Discord or Mic track";
}

double rateOfBuffer(int64_t bytes, int keep) { return double(bytes) / (keep + 3) * 8 / 1.4; }

ReplayMemory replayMemory(double bitRate, int seconds, size_t limit) {
    ReplayMemory m;
    const double gb = double(limit) / (1 << 30);
    char text[128];
    try {
        const RingSize ring = ringSizeFor(int64_t(bitRate), seconds, limit);
        const double size = double(ring.bytes);
        snprintf(text, sizeof text, size < (1 << 30) ? "About %.0f MB of RAM at %.0f Mbps, while a game is recorded." : "About %.1f GB of RAM at %.0f Mbps, while a game is recorded.",
                 size / (size < (1 << 30) ? 1 << 20 : 1 << 30), bitRate / 1e6);
        m.about = text;
        if (ring.keep < seconds) {
            snprintf(text, sizeof text, "Only %d s fit in %.1f GB at this bitrate. Lower it for longer clips.", ring.keep, gb);
            m.warning = text;
        }
    } catch (const std::exception&) {
        snprintf(text, sizeof text, "Not even 5 s fit in %.1f GB at this bitrate. Lower it.", gb);
        m.warning = text;
    }
    if (seconds > 300) {
        snprintf(text, sizeof text, "A long replay can reserve up to %.1f GB of RAM, which the game then can't use.", gb);
        m.notice = text;
    }
    return m;
}

std::string mergeSummary(const std::vector<MergePart>& parts) {
    double seconds = 0;
    int64_t bytes = 0;
    bool timed = true;
    for (const MergePart& p : parts) {
        timed = timed && p.seconds;
        seconds += p.seconds.value_or(0);
        bytes += p.bytes;
    }
    return std::to_string(parts.size()) + " clips  \xC2\xB7  " + (timed ? clock(seconds, false) : "\xE2\x80\xA6") + "  \xC2\xB7  " + megabytes(bytes);
}

void moveClip(std::vector<std::wstring>& order, size_t from, size_t to) {
    const std::wstring file = order[from];
    order.erase(order.begin() + ptrdiff_t(from));
    order.insert(order.begin() + ptrdiff_t(to), file);
}

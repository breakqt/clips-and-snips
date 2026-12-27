#pragma once
// What the clip browser works out before it draws: no window, no ImGui, so tests can call it.
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// ---- text

std::string clock(double t, bool fraction = true);
std::string gigabytes(int64_t bytes);
std::string megabytes(int64_t bytes);
// To the thousandth, for the ends of the trim.
std::string timestamp(double t);
// Such as "9.1s".
std::string tenths(double seconds);
// Such as "2026-07-04 4:05 PM", for display only. The day is always the first 10 characters.
std::string localTime(std::filesystem::file_time_type time);
std::string shortened(std::wstring s, size_t max);
// The game of a clip that still has the name it was saved with, or else the name as it is.
// An export's name goes on after that of its clip.
std::string titleOf(const std::wstring& stem, const std::wstring& game, bool exported);

// ---- the trim

// Where an end of the trim may go: at least a frame is kept, inside the clip.
double clampIn(double t, double out, double frame);
double clampOut(double t, double in, double frame, double length);
// Names and values: how long the trim is, or with `ends` also where it starts and ends.
using TrimParts = std::vector<std::pair<const char*, std::string>>;
TrimParts trimParts(double in, double out, bool ends);

// ---- what is in the folder

// Whether a file, relative to the clip folder, is one of the app's exports. A clip in the index never is.
bool isExport(const std::filesystem::path& file, bool indexed);

// Every file is in exactly one of the three. Only clips count towards the storage limit.
struct StorageSplit {
    size_t clips = 0, exports = 0, others = 0;
    int64_t clipBytes = 0, exportBytes = 0, otherBytes = 0;
    void add(bool indexed, bool exported, int64_t bytes);
    std::string text() const;
};

// ---- the tracks of a clip, from their titles

inline constexpr int kMix = -1, kNone = -2;  // the second: not in this clip, and never in trackRows()
struct TrackRow {
    std::string name;
    int track;
};
// The rows below the filmstrip. Mix is the preview as a whole; the others are the clip's own tracks.
std::vector<TrackRow> trackRows(const std::vector<std::string>& titles);
// Which of the usual tracks the clip lacks. Empty if none, or if they may be mixed into one.
std::string missingTracks(const std::vector<std::string>& titles);

// ---- memory for the replay

// The bitrate that a buffer of this size was made for: ringSizeFor() the other way around.
double rateOfBuffer(int64_t bytes, int keep);

// The lines below the slider; an empty one doesn't show.
struct ReplayMemory {
    std::string about, warning, notice;
};
ReplayMemory replayMemory(double bitRate, int seconds, size_t limit);

// ---- several clips at once

inline bool canMerge(size_t selected) { return selected > 1; }

struct MergePart {
    std::optional<double> seconds;  // nothing if not known yet
    int64_t bytes = 0;
};
std::string mergeSummary(const std::vector<MergePart>& parts);
// Moves one clip to another place in the order; the rest keep theirs.
void moveClip(std::vector<std::wstring>& order, size_t from, size_t to);

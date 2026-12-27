#pragma once
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

struct Clip {
    std::wstring file;  // relative to the clip folder
    std::wstring game, exe;
    int64_t bytes = 0;
    bool starred = false;
};

// The clips this app recorded, kept in clips.json inside the clip folder.
// Only files listed here, still at the size they were saved with, are ever
// deleted; anything else in the folder is somebody else's.
// The tray and the clip browser both change the index, so every change starts
// from what is on disk, under a lock shared by the two.
class ClipLibrary {
public:
    static std::filesystem::path defaultFolder();  // in the user's Videos folder
    // Clips and Snips, or Clipper (the app's old name) where that already exists.
    static std::filesystem::path defaultFolderIn(const std::filesystem::path& videos);
    // A game's name as a folder name, cut to `most` characters.
    static std::wstring folderName(const std::wstring& game, size_t most = 80);
    // Unused file name in the game's folder, which is created if needed.
    static std::filesystem::path newClipPath(const std::filesystem::path& root, const std::wstring& game);

    explicit ClipLibrary(std::filesystem::path root);
    const std::filesystem::path& root() const { return root_; }
    // Unused name for an export, in a folder of its own. Exports are never in the index.
    static std::filesystem::path exportPath(const std::filesystem::path& root, const std::filesystem::path& clip,
                                            const std::wstring& suffix = L"trim");

    // An index was unreadable and set aside. Any call that changes something can find that out, as can refresh().
    bool damaged() const { return damaged_; }
    bool takeDamaged() { return std::exchange(damaged_, false); }  // the same, but tells of each one once
    const std::vector<Clip>& clips() const { return clips_; }
    void refresh();  // picks up what the other process changed

    void add(const std::filesystem::path& file, const std::wstring& game, const std::wstring& exe);
    std::optional<Clip> last() const;  // newest one still there
    void setStarred(const std::wstring& file, bool starred) { setStarred(std::vector{file}, starred); }
    void setStarred(const std::vector<std::wstring>& files, bool starred);
    std::vector<std::wstring> games() const;

    struct Usage {
        int64_t total = 0, starred = 0;
    };
    Usage usage() const;

    struct Pruned {
        std::vector<std::wstring> deleted, inUse;
        bool starsOverLimit = false;  // nothing was deleted: it couldn't have been enough
    };
    // Deletes the oldest unstarred clips until the rest fits. `keep` is spared.
    Pruned prune(int64_t limit, const std::wstring& keep, bool dryRun = false);
    // Deletes the videos directly in the folder for exports past the newest `keepCount`, for good. `skip` and files
    // changed in the last minute are spared and not counted, nor are recorded clips of a game called "Exports" and
    // files without a name the app gives exports. Does nothing if the index is missing or damaged.
    Pruned pruneExports(size_t keepCount = 15, const std::filesystem::path& skip = {});

    size_t countElsewhere(const std::wstring& exe, const std::wstring& game) const;
    struct Moved {
        size_t moved = 0, failed = 0;
        std::vector<std::pair<std::wstring, std::wstring>> files;  // from and to, of those that moved
    };
    Moved moveTo(const std::wstring& exe, const std::wstring& game);
    // The same for these clips, whichever app they are from. Files that aren't in the index stay.
    Moved moveFiles(const std::vector<std::wstring>& files, const std::wstring& game);
    // Renames one file, in the index or not, and keeps its star. Returns its new path, relative like `file`.
    // Characters a file name can't have are left out. Throws if the name is taken or the file is in use.
    std::wstring rename(const std::wstring& file, const std::wstring& name);

private:
    Moved moveWhere(const std::function<bool(const Clip&)>& which, const std::wstring& game);
    bool ours(const Clip& c) const;
    void save() const;

    std::filesystem::path root_;
    std::vector<Clip> clips_;  // oldest first
    bool damaged_ = false;
};

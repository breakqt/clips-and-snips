#pragma once
#include <cstdint>
#include <filesystem>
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
    // A game's name as a folder name.
    static std::wstring folderName(const std::wstring& game);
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

    size_t countElsewhere(const std::wstring& exe, const std::wstring& game) const;
    struct Moved {
        size_t moved = 0, failed = 0;
    };
    Moved moveTo(const std::wstring& exe, const std::wstring& game);

private:
    bool ours(const Clip& c) const;
    void save() const;

    std::filesystem::path root_;
    std::vector<Clip> clips_;  // oldest first
    bool damaged_ = false;
};

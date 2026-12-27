#include "clip_library.h"
#include "text.h"
#include <algorithm>
#include <chrono>
#include <regex>
#include <set>
#include <shlobj.h>
#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.Collections.h>

namespace fs = std::filesystem;
using namespace winrt::Windows::Data::Json;

fs::path ClipLibrary::defaultFolder() {
    PWSTR videos = nullptr;
    const HRESULT hr = SHGetKnownFolderPath(FOLDERID_Videos, 0, nullptr, &videos);
    const fs::path p = SUCCEEDED(hr) ? videos : L"";
    CoTaskMemFree(videos);
    if (p.empty()) throw std::runtime_error("Windows has no Videos folder; choose a clip folder");
    return defaultFolderIn(p);
}

fs::path ClipLibrary::defaultFolderIn(const fs::path& videos) {
    std::error_code ec;
    const fs::path old = videos / L"Clipper";
    return fs::is_directory(old, ec) ? old : videos / kAppName;
}

std::wstring ClipLibrary::folderName(const std::wstring& game, size_t most) {
    std::wstring s;
    for (const wchar_t c : game.substr(0, most))
        if (c == L':') s += L" -";  // "Hades: II" reads better than "Hades II"
        else if (c >= 32 && !wcschr(L"<>\"/\\|?*", c)) s += c;
    while (!s.empty() && (s.back() == L' ' || s.back() == L'.')) s.pop_back();
    while (!s.empty() && s.front() == L' ') s.erase(0, 1);
    const std::wstring stem = lower(s.substr(0, s.find(L'.')));
    static const wchar_t* kReserved[] = {L"con", L"prn", L"aux", L"nul"};
    const bool port = stem.size() == 4 && (stem.starts_with(L"com") || stem.starts_with(L"lpt")) && iswdigit(stem[3]);
    if (port || std::any_of(std::begin(kReserved), std::end(kReserved), [&](auto* r) { return stem == r; })) s = L"_" + s;
    return s.empty() ? L"Unknown game" : s;
}

static fs::path unused(const fs::path& folder, const std::wstring& stem) {
    fs::path p = folder / (stem + L".mp4");
    for (int i = 2; fs::exists(p); ++i) p = folder / (stem + L" (" + std::to_wstring(i) + L").mp4");
    return p;
}

fs::path ClipLibrary::newClipPath(const fs::path& root, const std::wstring& game) {
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t when[32];
    swprintf_s(when, L" %04d-%02d-%02d %02d-%02d-%02d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    const std::wstring name = folderName(game);
    fs::create_directories(root / name);
    return unused(root / name, name + when);
}

fs::path ClipLibrary::exportPath(const fs::path& root, const fs::path& clip, const std::wstring& suffix) {
    fs::create_directories(root / L"Exports");
    return unused(root / L"Exports", clip.stem().native() + L" " + suffix);
}

namespace {
// Held while the index is read or changed. Nests within a thread.
class IndexLock {
public:
    IndexLock() : h_(CreateMutexW(nullptr, FALSE, L"Local\\ClipperIndex")) {
        const DWORD r = h_ ? WaitForSingleObject(h_.get(), 5000) : WAIT_FAILED;
        if (r != WAIT_OBJECT_0 && r != WAIT_ABANDONED) throw std::runtime_error("the clip index is busy");
    }
    ~IndexLock() { ReleaseMutex(h_.get()); }
    IndexLock(const IndexLock&) = delete;
    IndexLock& operator=(const IndexLock&) = delete;

private:
    winrt::handle h_;
};
}  // namespace

ClipLibrary::ClipLibrary(fs::path root) : root_(std::move(root)) { refresh(); }

void ClipLibrary::refresh() {
    const IndexLock lock;
    const fs::path index = root_ / L"clips.json";
    if (!fs::exists(index)) {
        clips_.clear();
        return;
    }
    const std::string text = readFile(index);  // a read error must not look like an empty library
    clips_.clear();
    try {
        for (const auto& v : JsonObject::Parse(winrt::to_hstring(text)).GetNamedArray(L"clips")) {
            const JsonObject o = v.GetObject();
            Clip c;
            c.file = o.GetNamedString(L"file");
            c.game = o.GetNamedString(L"game");
            c.exe = o.GetNamedString(L"exe");
            c.bytes = int64_t(o.GetNamedNumber(L"bytes"));
            c.starred = o.GetNamedBoolean(L"starred");
            clips_.push_back(std::move(c));
        }
    } catch (const winrt::hresult_error&) {
        // Without the index nothing old can be deleted, so this fails safe.
        clips_.clear();
        damaged_ = true;
        fs::path aside = index;
        aside += L".damaged";
        MoveFileExW(index.c_str(), aside.c_str(), MOVEFILE_REPLACE_EXISTING);
    }
}

void ClipLibrary::save() const {
    std::string s = "{\n  \"clips\": [";
    for (size_t i = 0; i < clips_.size(); ++i) {
        const Clip& c = clips_[i];
        s += (i ? ",\n    { \"file\": " : "\n    { \"file\": ") + jsonText(c.file) + ", \"game\": " + jsonText(c.game) +
             ", \"exe\": " + jsonText(c.exe) + ", \"bytes\": " + std::to_string(c.bytes) +
             ", \"starred\": " + (c.starred ? "true" : "false") + " }";
    }
    writeFile(root_ / L"clips.json", s + "\n  ]\n}\n");
}

bool ClipLibrary::ours(const Clip& c) const {
    const fs::path rel(c.file);
    if (rel.empty() || !rel.is_relative() || rel.has_root_path()) return false;
    if (lower(rel.extension()) != L".mp4") return false;
    for (const auto& part : rel)
        if (part == L"..") return false;
    std::error_code ec;
    const fs::path full = root_ / rel;
    if (!fs::is_regular_file(fs::symlink_status(full, ec))) return false;
    const auto size = fs::file_size(full, ec);
    return !ec && int64_t(size) == c.bytes;
}

void ClipLibrary::add(const fs::path& file, const std::wstring& game, const std::wstring& exe) {
    const IndexLock lock;
    refresh();
    // Entries whose file was deleted or renamed in Explorer end here. A file
    // that merely changed keeps its entry, and with it its star.
    std::erase_if(clips_, [&](const Clip& c) {
        std::error_code ec;
        return !fs::exists(root_ / c.file, ec) && !ec;
    });
    clips_.push_back({file.lexically_relative(root_), game, exe, int64_t(fs::file_size(file)), false});
    save();
}

std::optional<Clip> ClipLibrary::last() const {
    for (auto c = clips_.rbegin(); c != clips_.rend(); ++c) {
        std::error_code ec;
        if (fs::exists(root_ / c->file, ec)) return *c;
    }
    return std::nullopt;
}

void ClipLibrary::setStarred(const std::vector<std::wstring>& files, bool starred) {
    const IndexLock lock;
    refresh();
    // The window reads names from the disk, where a folder's capitals can differ from the index.
    for (auto& c : clips_)
        if (std::any_of(files.begin(), files.end(), [name = lower(c.file)](const auto& f) { return lower(f) == name; })) c.starred = starred;
    save();
}

std::vector<std::wstring> ClipLibrary::games() const {
    std::vector<std::wstring> out;
    for (const auto& c : clips_)
        if (std::find(out.begin(), out.end(), c.game) == out.end()) out.push_back(c.game);
    return out;
}

ClipLibrary::Usage ClipLibrary::usage() const {
    Usage u;
    for (const auto& c : clips_) {
        if (!ours(c)) continue;
        u.total += c.bytes;
        if (c.starred) u.starred += c.bytes;
    }
    return u;
}

ClipLibrary::Pruned ClipLibrary::prune(int64_t limit, const std::wstring& keep, bool dryRun) {
    Pruned out;
    if (limit <= 0) return out;
    const IndexLock lock;
    refresh();
    const Usage u = usage();
    if (u.starred > limit) {
        out.starsOverLimit = true;
        return out;
    }
    int64_t total = u.total;
    for (auto c = clips_.begin(); c != clips_.end() && total > limit;) {
        if (c->starred || c->file == keep || !ours(*c)) {
            ++c;
            continue;
        }
        // A clip that is open somewhere still counts as gone: it goes next time,
        // rather than a newer one in its place.
        total -= c->bytes;
        if (dryRun || DeleteFileW((root_ / c->file).c_str())) {
            out.deleted.push_back(c->file);
            c = dryRun ? c + 1 : clips_.erase(c);
        } else {
            out.inUse.push_back(c->file);
            ++c;
        }
    }
    if (!dryRun && !out.deleted.empty()) save();
    return out;
}

// Whether the app itself gave an export this name: "<clip> trim", "YouTube", "20MB" or "20MB AV1", perhaps with " (2)".
static bool exportName(const fs::path& file) {
    static const std::wregex ending(LR"(. (trim|YouTube|[0-9]+(\.[0-9]+)?MB( AV1)?)( \([0-9]+\))?$)");
    return std::regex_search(file.stem().native(), ending);
}

ClipLibrary::Pruned ClipLibrary::pruneExports(size_t keepCount, const fs::path& skip) {
    Pruned out;
    const IndexLock lock;
    refresh();
    std::error_code ec;
    // Without the index, recorded clips can't be told from exports.
    if (damaged_ || !fs::exists(root_ / L"clips.json", ec)) return out;
    std::set<std::wstring> recorded;
    for (const auto& c : clips_) recorded.insert(lower(c.file));
    const auto recent = fs::file_time_type::clock::now() - std::chrono::seconds(60);
    std::vector<std::pair<fs::file_time_type, fs::path>> found;
    for (fs::directory_iterator i(root_ / L"Exports", ec), end; !ec && i != end; i.increment(ec)) {
        std::error_code fe;
        const fs::path& p = i->path();
        if (lower(p.extension()) != L".mp4" || !exportName(p) || !i->is_regular_file(fe) || samePath(p, skip)) continue;
        if (recorded.contains(lower(p.lexically_relative(root_)))) continue;
        const auto when = i->last_write_time(fe);
        if (!fe && when < recent) found.emplace_back(when, p);
    }
    std::sort(found.rbegin(), found.rend());  // newest first
    for (size_t i = keepCount; i < found.size(); ++i) {
        std::error_code fe;
        const fs::path& p = found[i].second;
        (fs::remove(p, fe) ? out.deleted : out.inUse).push_back(p.lexically_relative(root_));
    }
    return out;
}

size_t ClipLibrary::countElsewhere(const std::wstring& exe, const std::wstring& game) const {
    return size_t(std::count_if(clips_.begin(), clips_.end(), [&](const Clip& c) {
        std::error_code ec;
        return lower(c.exe) == lower(exe) && c.game != game && fs::exists(root_ / c.file, ec);
    }));
}

ClipLibrary::Moved ClipLibrary::moveTo(const std::wstring& exe, const std::wstring& game) {
    return moveWhere([app = lower(exe)](const Clip& c) { return lower(c.exe) == app; }, game);
}

ClipLibrary::Moved ClipLibrary::moveFiles(const std::vector<std::wstring>& files, const std::wstring& game) {
    std::set<std::wstring> names;
    for (const auto& f : files) names.insert(lower(f));
    return moveWhere([&](const Clip& c) { return names.contains(lower(c.file)); }, game);
}

std::wstring ClipLibrary::rename(const std::wstring& file, const std::wstring& name) {
    if (name.find_first_not_of(L" .<>:\"/\\|?*") == std::wstring::npos) throw std::runtime_error("that name can't be used");
    const IndexLock lock;
    refresh();
    const fs::path from = root_ / file, to = from.parent_path() / (folderName(name, 150) + L".mp4");
    if (to == from) return file;
    std::error_code ec;
    if (lower(to) != lower(from) && fs::exists(to, ec)) throw std::runtime_error("a clip with that name is already there");
    if (!MoveFileW(from.c_str(), to.c_str())) throw std::runtime_error("the file is in use or can't be changed");
    const std::wstring now = to.lexically_relative(root_);
    const auto c = std::find_if(clips_.begin(), clips_.end(), [old = lower(file)](const Clip& x) { return lower(x.file) == old; });
    if (c != clips_.end()) {
        c->file = now;
        save();
    }
    return now;
}

ClipLibrary::Moved ClipLibrary::moveWhere(const std::function<bool(const Clip&)>& which, const std::wstring& game) {
    Moved out;
    const IndexLock lock;
    refresh();
    const std::wstring name = folderName(game);
    fs::create_directories(root_ / name);
    MoveFileW((root_ / name).c_str(), (root_ / name).c_str());  // a folder that was there takes on the new capitals
    for (auto& c : clips_) {
        if (c.game == game || !which(c)) continue;
        const fs::path from = root_ / c.file;
        std::error_code ec;
        if (!fs::exists(from, ec)) continue;
        std::wstring stem = from.stem();
        if (const std::wstring old = folderName(c.game); stem.starts_with(old)) stem = name + stem.substr(old.size());
        fs::path to = root_ / name / (stem + L".mp4");
        const bool same = lower(to) == lower(from);  // but for capitals: the name is only taken by the clip itself
        if (!same) to = unused(root_ / name, stem);
        if (!(same && to.filename() == from.filename()) && !MoveFileW(from.c_str(), to.c_str())) {
            ++out.failed;
            continue;
        }
        const std::wstring old = std::exchange(c.file, to.lexically_relative(root_).native());
        out.files.emplace_back(old, c.file);
        c.game = game;
        ++out.moved;
        if (from.parent_path() != root_) RemoveDirectoryW(from.parent_path().c_str());  // only works once empty
    }
    save();
    return out;
}

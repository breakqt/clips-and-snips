#pragma once
#include <windows.h>
#include <cstdint>
#include <optional>
#include <string>

// What the recorder is doing, for the window to show.
struct RecorderState {
    enum Phase { Waiting, Starting, Buffering, Stopping, Interrupted, Paused };
    Phase phase = Waiting;
    bool manual = false;       // the window was chosen by hand
    HWND hwnd = nullptr;       // the rest is empty while waiting
    std::wstring game, path, title;
    int64_t bufferUsed = 0, bufferSize = 0;  // bytes of video; all of bufferSize is reserved in RAM
    int bufferSeconds = 0, bufferKeep = 0;   // held now, and when full
    bool operator==(const RecorderState&) const = default;
};

// How loud each track is being recorded: its loudest recent sample, 0 to 1, or -1 if it isn't.
struct RecorderLevels {
    float sound = -1, mic = -1;
    bool operator==(const RecorderLevels&) const = default;
};

inline constexpr wchar_t kRecorderStateName[] = L"Local\\ClipsAndSnipsRecorder";

// The recorder's side: one block of shared memory that others can only read. It never
// waits for a reader, so a window that hangs or crashes can't hold up the recording.
class RecorderPublisher {
public:
    explicit RecorderPublisher(const wchar_t* name = kRecorderStateName);
    ~RecorderPublisher();
    RecorderPublisher(const RecorderPublisher&) = delete;
    RecorderPublisher& operator=(const RecorderPublisher&) = delete;

    bool ok() const { return block_ != nullptr; }
    void publish(const RecorderState& s);  // one thread only; long texts are cut
    void publishLevels(const RecorderLevels& l);  // any one thread, as they change all the time

private:
    HANDLE map_ = nullptr;
    struct RecorderBlock* block_ = nullptr;
};

// Nothing if no recorder is running, or one of another version.
std::optional<RecorderState> readRecorder(const wchar_t* name = kRecorderStateName);
RecorderLevels readLevels(const wchar_t* name = kRecorderStateName);

// Held by the recorder while it runs, of any version. The old name, so that this and a copy
// from before the rename never record at once.
inline constexpr wchar_t kRecorderMutex[] = L"Local\\ClipperTrayRunning";

// The recorder's hidden window. The class name predates the app's name.
inline constexpr wchar_t kRecorderClass[] = L"ClipperTray";
inline constexpr UINT WM_CAPTURE = WM_APP + 7;  // lParam: the window to record, 0 = automatic

// Asks the recorder to record this window; null = back to automatic. False if it can't be asked.
bool requestCapture(HWND target);

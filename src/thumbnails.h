#pragma once
#include "common.h"
#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

struct Thumbnail {
    com_ptr<ID3D11ShaderResourceView> image;  // null = couldn't be read
    double seconds = 0;
    uint64_t used = 0;  // the frame it was last asked for in
};

// Makes thumbnails on its own thread, in memory only.
class Thumbnails {
public:
    static constexpr int kWidth = 384, kHeight = 216;
    static constexpr size_t kMost = 300;  // about 100 MB

    Thumbnails(ID3D11Device* dev, std::function<void()> wake);
    ~Thumbnails();

    const Thumbnail* find(const std::wstring& key);  // null = not made yet; valid until the frame after
    // Once a frame, after every find(): replaces the list of what to make next, whatever is on screen now,
    // and drops the thumbnails that went unused the longest.
    void want(std::vector<std::pair<std::wstring, std::filesystem::path>> list);
    // While paused no file is open, so one can be deleted. Waits for the one that is being read.
    void pause(bool on);

private:
    void loop();
    Thumbnail make(const std::filesystem::path& file);

    com_ptr<ID3D11Device> dev_;
    std::function<void()> wake_;
    std::mutex m_;
    std::condition_variable cv_;
    std::vector<std::pair<std::wstring, std::filesystem::path>> wanted_;
    std::map<std::wstring, Thumbnail> done_;
    uint64_t frame_ = 1;
    std::atomic<bool> quit_{false}, paused_{false};
    bool reading_ = false;
    std::thread thread_;
};

// Small pictures along one clip, a second apart or more, made on its own thread.
// Destroying it stops that within a picture.
class Filmstrip {
public:
    static constexpr int kHeight = 90, kMost = 300;  // a long clip gets fewer pictures a second
    struct Picture {
        double at = 0;  // seconds
        com_ptr<ID3D11ShaderResourceView> image;
    };

    Filmstrip(ID3D11Device* dev, std::filesystem::path file, std::function<void()> wake);
    ~Filmstrip();
    std::vector<Picture> pictures();  // those made so far, in order
    bool finished() const { return finished_; }

private:
    void load();

    com_ptr<ID3D11Device> dev_;
    std::filesystem::path file_;
    std::function<void()> wake_;
    std::mutex m_;
    std::vector<Picture> done_;
    std::atomic<bool> finished_{false};
    std::atomic<bool> quit_{false};
    std::thread thread_;
};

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
};

// Makes thumbnails on its own thread, in memory only.
class Thumbnails {
public:
    static constexpr int kWidth = 384, kHeight = 216;

    Thumbnails(ID3D11Device* dev, std::function<void()> wake);
    ~Thumbnails();

    const Thumbnail* find(const std::wstring& key);  // null = not made yet
    // Replaces the list of what to make next: whatever is on screen now.
    void want(std::vector<std::pair<std::wstring, std::filesystem::path>> list);

private:
    void loop();
    Thumbnail make(const std::filesystem::path& file);

    com_ptr<ID3D11Device> dev_;
    std::function<void()> wake_;
    std::mutex m_;
    std::condition_variable cv_;
    std::vector<std::pair<std::wstring, std::filesystem::path>> wanted_;
    std::map<std::wstring, Thumbnail> done_;
    std::atomic<bool> quit_{false};
    std::thread thread_;
};

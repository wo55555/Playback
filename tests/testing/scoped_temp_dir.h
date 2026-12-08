#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace playback::testing {

class ScopedTempDir {
public:
    explicit ScopedTempDir(std::string_view prefix = "playback_test") {
        static std::atomic<std::uint64_t> counter{0};
        auto const ticks = static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
        auto const id    = counter.fetch_add(1, std::memory_order_relaxed);

        std::string folder;
        folder.reserve(prefix.size() + 44);
        folder.append(prefix);
        folder.push_back('_');
        folder.append(std::to_string(ticks));
        folder.push_back('_');
        folder.append(std::to_string(id));

        std::error_code ec;
        auto            base = std::filesystem::temp_directory_path(ec);
        if (ec || base.empty()) {
            base = std::filesystem::current_path(ec);
        }
        path_ = base / "playback-tests" / folder;
        std::filesystem::create_directories(path_, ec);
    }

    ~ScopedTempDir() { cleanup(); }

    ScopedTempDir(ScopedTempDir const&)            = delete;
    ScopedTempDir& operator=(ScopedTempDir const&) = delete;

    ScopedTempDir(ScopedTempDir&& other) noexcept : path_(std::move(other.path_)) { other.path_.clear(); }

    ScopedTempDir& operator=(ScopedTempDir&& other) noexcept {
        if (this != &other) {
            cleanup();
            path_ = std::move(other.path_);
            other.path_.clear();
        }
        return *this;
    }

    [[nodiscard]] std::filesystem::path const& path() const noexcept { return path_; }

    [[nodiscard]] std::filesystem::path child(std::filesystem::path const& rel) const { return path_ / rel; }

private:
    void cleanup() noexcept {
        if (path_.empty()) {
            return;
        }
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }

    std::filesystem::path path_;
};

} // namespace playback::testing

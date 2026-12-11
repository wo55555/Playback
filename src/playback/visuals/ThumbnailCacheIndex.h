#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>

namespace playback::visuals {

inline constexpr size_t   kThumbnailTextureLimit    = 64;
inline constexpr uint64_t kThumbnailMemoryBudget    = 64ull * 1024 * 1024;
inline constexpr unsigned kThumbnailUploadsPerFrame = 2;

struct ThumbnailStamp {
    int64_t  lastModified{};
    uint64_t fileSize{};

    bool operator==(ThumbnailStamp const&) const = default;
};

using ThumbnailStampMap = std::unordered_map<std::string, ThumbnailStamp>;

[[nodiscard]] inline bool isThumbnailStampUnchanged(
    ThumbnailStampMap const& before,
    ThumbnailStampMap const& after,
    std::string const&       key
) noexcept {
    auto const beforeIt = before.find(key);
    auto const afterIt  = after.find(key);
    return beforeIt != before.end() && afterIt != after.end() && beforeIt->second == afterIt->second;
}

[[nodiscard]] inline bool
hasRewrittenThumbnailStamp(ThumbnailStampMap const& before, ThumbnailStampMap const& after) noexcept {
    return std::any_of(after.begin(), after.end(), [&](auto const& entry) noexcept {
        auto const beforeIt = before.find(entry.first);
        return beforeIt != before.end() && beforeIt->second != entry.second;
    });
}

struct ThumbnailFrameBudget {
    uint64_t currentFrame{0};
    unsigned uploadsThisFrame{0};

    void beginFrame() noexcept {
        ++currentFrame;
        uploadsThisFrame = 0;
    }

    [[nodiscard]] bool canUpload(unsigned limit = kThumbnailUploadsPerFrame) const noexcept {
        return uploadsThisFrame < limit;
    }

    void recordUpload() noexcept { ++uploadsThisFrame; }
};

struct ThumbnailCacheLimits {
    size_t   maxTextures{kThumbnailTextureLimit};
    uint64_t maxBytes{kThumbnailMemoryBudget};
    uint64_t minAgeFrames{1};
};

template <class Map, class GetBytesFn, class GetLastUsedFrameFn, class IsEvictableFn, class EraseFn>
[[nodiscard]] inline bool makeThumbnailCacheRoom(
    Map&                        map,
    uint64_t                    bytesNeeded,
    uint64_t                    currentFrame,
    ThumbnailCacheLimits const& limits,
    GetBytesFn&&                getBytes,
    GetLastUsedFrameFn&&        getLastUsedFrame,
    IsEvictableFn&&             isEvictable,
    EraseFn&&                   eraseEntry
) {
    if (bytesNeeded > limits.maxBytes) return false;

    uint64_t used = 0;
    for (auto const& [key, entry] : map) {
        (void)key;
        used += static_cast<uint64_t>(getBytes(entry));
    }

    while (map.size() >= limits.maxTextures || used > limits.maxBytes - bytesNeeded) {
        auto     oldest          = map.end();
        uint64_t oldestUsedFrame = 0;
        for (auto it = map.begin(); it != map.end(); ++it) {
            uint64_t const lastUsed = static_cast<uint64_t>(getLastUsedFrame(it->second));
            bool const     oldEnough =
                limits.minAgeFrames == 0
                || (currentFrame > limits.minAgeFrames && lastUsed < currentFrame - limits.minAgeFrames);
            if (!oldEnough || !isEvictable(it->second)) continue;
            if (oldest == map.end() || lastUsed < oldestUsedFrame) {
                oldest          = it;
                oldestUsedFrame = lastUsed;
            }
        }
        if (oldest == map.end()) return false;

        uint64_t const entryBytes = static_cast<uint64_t>(getBytes(oldest->second));
        used                      = entryBytes >= used ? 0 : used - entryBytes;
        eraseEntry(oldest);
    }

    return true;
}

} // namespace playback::visuals

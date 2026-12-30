#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <list>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace playback::core::replay {

inline constexpr float kMinAudibleMemorySoundVolume = 0.005f;
inline constexpr std::size_t kMaxMemorySoundPayloadBytes = 16u * 1024u * 1024u;
inline constexpr std::size_t kMaxActiveMemorySoundVoices = 64u;

struct MemorySoundRequestSpec {
    std::size_t byteSize{};
    float       volume{1.f};
    float       pitch{1.f};
    float       minDistance{};
    float       maxDistance{};
};

[[nodiscard]] bool isValidMemorySoundRequest(MemorySoundRequestSpec const& spec) noexcept;
[[nodiscard]] bool isValidAudioListenerPos(float x, float y, float z) noexcept;
[[nodiscard]] bool isValidMasterGain(std::optional<float> gain) noexcept;

[[nodiscard]] constexpr bool shouldEvictMemorySoundVoice(
    std::size_t activeCount,
    std::size_t limit = kMaxActiveMemorySoundVoices
) noexcept {
    return activeCount >= limit;
}

struct MemorySoundDispatchState {
    bool seekPending{false};
    bool processingSnapshot{false};
    bool paused{false};
    bool continuousExport{false};
    bool dropNewPreviewSounds{false};
};

[[nodiscard]] bool shouldDispatchReplayMemorySounds(MemorySoundDispatchState const& state) noexcept;

// Computes effective playback volume for a recorded memory sound using distance attenuation.
[[nodiscard]] float computeMemorySoundVolume(
    float baseVolume,
    bool  isFirstPersonRecorderFollow,
    bool  is3D,
    float minDistance,
    float maxDistance,
    float cameraDistanceToRecorder
) noexcept;

[[nodiscard]] std::optional<float> resolveMemorySoundEffectiveVolume(
    float baseVolume,
    bool  isFirstPersonRecorderFollow,
    bool  is3D,
    float minDistance,
    float maxDistance,
    float cameraDistanceToRecorder
) noexcept;

// Formats the archive entry path for a content-addressed memory sound blob.
[[nodiscard]] std::string formatMemorySoundArchivePath(uint64_t contentHash);

// Pure, size-capped FIFO cache for decoded/archived memory sound blobs keyed by content hash.
class ReplayMemorySoundCache {
public:
    static constexpr std::size_t kDefaultMaxCacheBytes = 64u * 1024u * 1024u;

    explicit ReplayMemorySoundCache(std::size_t maxCacheBytes = kDefaultMaxCacheBytes) noexcept;

    [[nodiscard]] std::vector<uint8_t> const* find(uint64_t contentHash) const noexcept;

    // Inserts bytes for contentHash, evicting oldest FIFO entries if needed to stay within maxCacheBytes.
    // Returns nullptr without modifying the cache if bytes.size() exceeds maxCacheBytes.
    [[nodiscard]] std::vector<uint8_t> const* put(uint64_t contentHash, std::vector<uint8_t> bytes);

    // Returns a cached entry or loads it from archive via formatMemorySoundArchivePath(contentHash).
    [[nodiscard]] std::vector<uint8_t> const*
    getOrLoadFromArchive(std::filesystem::path const& archivePath, uint64_t contentHash);

    void clear() noexcept;

    [[nodiscard]] std::size_t cachedBytes() const noexcept;
    [[nodiscard]] std::size_t entryCount() const noexcept;

private:
    struct Entry {
        std::vector<uint8_t>          bytes;
        std::list<uint64_t>::iterator orderIt;
    };

    std::size_t                         mMaxCacheBytes{kDefaultMaxCacheBytes};
    std::size_t                         mCachedBytes{0};
    std::list<uint64_t>                 mFifoOrder;
    std::unordered_map<uint64_t, Entry> mEntries;
};

} // namespace playback::core::replay

#pragma once

#include <cstddef>
#include <cstdint>
#include <unordered_map>

namespace playback::core::replay {

struct ReplayHotbarCacheEpoch {
    std::uint64_t worldSessionId{};
    std::uint64_t seekGeneration{};
    std::uint64_t poseStoreToken{};
    std::int64_t  lastCommittedTick{-1};
    std::uint64_t resetToken{};

    [[nodiscard]] constexpr bool matchesSessionEpoch(ReplayHotbarCacheEpoch const& other) const noexcept {
        return worldSessionId == other.worldSessionId && seekGeneration == other.seekGeneration
            && poseStoreToken == other.poseStoreToken && resetToken == other.resetToken;
    }

    [[nodiscard]] constexpr bool operator==(ReplayHotbarCacheEpoch const& other) const noexcept = default;
};

[[nodiscard]] constexpr bool shouldInvalidateHotbarCache(
    ReplayHotbarCacheEpoch const& current, ReplayHotbarCacheEpoch const& next
) noexcept {
    if (!current.matchesSessionEpoch(next)) return true;
    return current.lastCommittedTick >= 0 && next.lastCommittedTick >= 0
        && next.lastCommittedTick < current.lastCommittedTick;
}

template <class THotbar>
class ReplayHotbarCache {
public:
    using EntryMap = std::unordered_map<std::uint64_t, THotbar>;

    // Returns true if the cache was invalidated and cleared.
    bool syncEpoch(ReplayHotbarCacheEpoch const& next) noexcept {
        if (!mInitialized) {
            bool const invalidated = !mEntries.empty() && shouldInvalidateHotbarCache(mEpoch, next);
            if (invalidated) mEntries.clear();
            mEpoch       = next;
            mInitialized = true;
            return invalidated;
        }
        if (shouldInvalidateHotbarCache(mEpoch, next)) {
            mEntries.clear();
            mEpoch = next;
            return true;
        }
        if (next.lastCommittedTick > mEpoch.lastCommittedTick) {
            mEpoch.lastCommittedTick = next.lastCommittedTick;
        }
        return false;
    }

    bool syncResetToken(std::uint64_t resetToken) noexcept {
        auto next       = mEpoch;
        next.resetToken = resetToken;
        return syncEpoch(next);
    }

    void clear() noexcept { mEntries.clear(); }

    void reset() noexcept {
        mEntries.clear();
        mEpoch       = {};
        mInitialized = false;
    }

    [[nodiscard]] bool                          initialized() const noexcept { return mInitialized; }
    [[nodiscard]] ReplayHotbarCacheEpoch const& epoch() const noexcept { return mEpoch; }

    [[nodiscard]] bool        empty() const noexcept { return mEntries.empty(); }
    [[nodiscard]] std::size_t size() const noexcept { return mEntries.size(); }

    [[nodiscard]] THotbar* find(std::uint64_t runtimeId) {
        auto it = mEntries.find(runtimeId);
        return it == mEntries.end() ? nullptr : &it->second;
    }

    [[nodiscard]] THotbar const* find(std::uint64_t runtimeId) const {
        auto it = mEntries.find(runtimeId);
        return it == mEntries.end() ? nullptr : &it->second;
    }

    THotbar& getOrCreate(std::uint64_t runtimeId) { return mEntries[runtimeId]; }

    void erase(std::uint64_t runtimeId) { mEntries.erase(runtimeId); }

    [[nodiscard]] EntryMap&       entries() noexcept { return mEntries; }
    [[nodiscard]] EntryMap const& entries() const noexcept { return mEntries; }

private:
    EntryMap               mEntries{};
    ReplayHotbarCacheEpoch mEpoch{};
    bool                   mInitialized{};
};

} // namespace playback::core::replay

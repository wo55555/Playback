#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <list>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <tuple>
#include <utility>
#include <vector>

namespace playback::core::protocol {

using PlayerUuid                                               = std::array<std::uint8_t, 16>;
inline constexpr std::uint32_t kMaxReplaySkinDimension         = 4096;
inline constexpr std::size_t   kDefaultReplaySkinCacheCapacity = 512;

[[nodiscard]] bool isZeroPlayerUuid(PlayerUuid const& uuid) noexcept;
[[nodiscard]] bool isValidSkinRgbaDimensions(std::uint32_t width, std::uint32_t height, std::size_t byteCount) noexcept;
[[nodiscard]] bool hasUsablePlayerSkinWirePayload(std::span<std::uint8_t const> payload, bool usesTwoLeadingStrings) noexcept;

template <class SkinHandle>
class ReplaySkinCache {
    using Entries = std::list<std::pair<PlayerUuid, SkinHandle>>;

    // Keep nodes in last-update order. The index is only for lookup; reads never refresh an entry.
    struct OrderedSkins {
        Entries                                          entries;
        std::map<PlayerUuid, typename Entries::iterator> index;

        OrderedSkins()                               = default;
        OrderedSkins(OrderedSkins const&)            = delete;
        OrderedSkins& operator=(OrderedSkins const&) = delete;
        OrderedSkins(OrderedSkins&&)                 = default;
        OrderedSkins& operator=(OrderedSkins&&)      = default;

        SkinHandle const* find(PlayerUuid const& uuid) const noexcept {
            auto const it = index.find(uuid);
            return it == index.end() ? nullptr : std::addressof(it->second->second);
        }

        void erase(PlayerUuid const& uuid) {
            auto node = index.extract(uuid);
            if (node) entries.erase(node.mapped());
        }
    };

public:
    struct Batch {
        [[nodiscard]] bool           empty() const noexcept { return adds.entries.empty() && removals.empty(); }
        [[nodiscard]] Entries const&              stagedAdds() const noexcept { return adds.entries; }
        [[nodiscard]] std::vector<PlayerUuid>     stagedAddKeys() const {
            std::vector<PlayerUuid> keys;
            keys.reserve(adds.entries.size());
            for (auto const& entry : adds.entries) keys.push_back(entry.first);
            return keys;
        }
        [[nodiscard]] std::set<PlayerUuid> const& stagedRemovals() const noexcept { return removals; }
        [[nodiscard]] SkinHandle const* findAdded(PlayerUuid const& uuid) const noexcept { return adds.find(uuid); }

    private:
        friend class ReplaySkinCache;
        OrderedSkins         adds;
        std::set<PlayerUuid> removals;
    };

    explicit ReplaySkinCache(std::size_t capacity = kDefaultReplaySkinCacheCapacity) : mCapacity(capacity) {}

    // Only stage validated skins. A rejected payload leaves the previous update intact.
    bool stageAdd(Batch& batch, PlayerUuid const& uuid, SkinHandle handle) {
        return stageEmplace(batch, uuid, std::move(handle));
    }

    // Construct non-movable owners directly in their final node.
    template <class... Args>
    bool stageEmplace(Batch& batch, PlayerUuid const& uuid, Args&&... args) {
        if (isZeroPlayerUuid(uuid)) return false;
        auto&   adds = batch.adds;
        Entries pending;
        pending.emplace_back(
            std::piecewise_construct,
            std::forward_as_tuple(uuid),
            std::forward_as_tuple(std::forward<Args>(args)...)
        );
        auto [it, inserted] = adds.index.try_emplace(uuid, pending.begin());
        if (!inserted) {
            adds.entries.erase(it->second);
            it->second = pending.begin();
        }
        batch.removals.erase(it->first);
        adds.entries.splice(adds.entries.end(), pending);
        return true;
    }

    void stageRemove(Batch& batch, PlayerUuid const& uuid) {
        if (isZeroPlayerUuid(uuid)) return;
        batch.removals.insert(uuid);
        batch.adds.erase(uuid);
    }

    [[nodiscard]] SkinHandle const* resolveFallback(PlayerUuid const& uuid, Batch const& batch) const noexcept {
        if (auto const* handle = batch.findAdded(uuid)) return handle;
        return batch.removals.contains(uuid) ? nullptr : find(uuid);
    }

    [[nodiscard]] SkinHandle const* find(PlayerUuid const& uuid) const noexcept { return mSkins.find(uuid); }

    void commitBatch(Batch&& batch) {
        for (auto const& uuid : batch.removals) mSkins.erase(uuid);
        batch.removals.clear();
        for (auto const& entry : batch.adds.entries) mSkins.erase(entry.first);
        mSkins.entries.splice(mSkins.entries.end(), batch.adds.entries);
        mSkins.index.merge(batch.adds.index);
        while (size() > mCapacity) mSkins.erase(mSkins.entries.front().first);
    }

    void clear() noexcept {
        mSkins.index.clear();
        mSkins.entries.clear();
    }

    [[nodiscard]] std::size_t size() const noexcept { return mSkins.entries.size(); }
    [[nodiscard]] std::size_t capacity() const noexcept { return mCapacity; }

private:
    std::size_t  mCapacity;
    OrderedSkins mSkins;
};

} // namespace playback::core::protocol

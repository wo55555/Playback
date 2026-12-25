#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace playback::core::model {

// Per-scene block override entry keyed by (dim, x, y, z, layer).
struct BlockOverrideEntry {
    int32_t                 dim{0};
    int32_t                 x{0};
    int32_t                 y{0};
    int32_t                 z{0};
    uint32_t                layer{0};
    std::string             canonical;
    std::optional<uint32_t> runtimeId;

    [[nodiscard]] constexpr auto positionKey() const noexcept { return std::tuple{dim, x, y, z, layer}; }

    [[nodiscard]] constexpr bool operator<(BlockOverrideEntry const& other) const noexcept {
        return positionKey() < other.positionKey();
    }

    bool operator==(BlockOverrideEntry const&) const = default;
};

// Per-scene collection of block overrides kept sorted and unique by (dim, x, y, z, layer).
struct BlockOverrideSet {
    std::vector<BlockOverrideEntry> entries;

    [[nodiscard]] bool isDefault() const noexcept { return entries.empty(); }

    void clear() noexcept { entries.clear(); }

    // Sort by (dim, x, y, z, layer) and keep the last entry for duplicate coordinates.
    void normalize() {
        if (entries.size() <= 1) return;
        std::stable_sort(entries.begin(), entries.end(), [](BlockOverrideEntry const& a, BlockOverrideEntry const& b) {
            return a.positionKey() < b.positionKey();
        });
        size_t write = 0;
        for (size_t i = 1; i < entries.size(); ++i) {
            if (entries[i].positionKey() == entries[write].positionKey()) {
                entries[write] = std::move(entries[i]);
            } else {
                ++write;
                if (write != i) {
                    entries[write] = std::move(entries[i]);
                }
            }
        }
        entries.erase(entries.begin() + static_cast<std::ptrdiff_t>(write + 1), entries.end());
    }

private:
    using Key = std::tuple<int32_t, int32_t, int32_t, int32_t, uint32_t>;

    [[nodiscard]] std::vector<BlockOverrideEntry>::iterator lowerBoundKey(Key const& key) {
        return std::lower_bound(
            entries.begin(),
            entries.end(),
            key,
            [](BlockOverrideEntry const& entry, Key const& target) noexcept { return entry.positionKey() < target; }
        );
    }

    [[nodiscard]] std::vector<BlockOverrideEntry>::const_iterator lowerBoundKey(Key const& key) const noexcept {
        return std::lower_bound(
            entries.begin(),
            entries.end(),
            key,
            [](BlockOverrideEntry const& entry, Key const& target) noexcept { return entry.positionKey() < target; }
        );
    }

public:
    void set(BlockOverrideEntry entry) {
        auto const key = entry.positionKey();
        auto const it  = lowerBoundKey(key);
        if (it != entries.end() && it->positionKey() == key) {
            *it = std::move(entry);
        } else {
            entries.insert(it, std::move(entry));
        }
    }

    bool remove(int32_t dim, int32_t x, int32_t y, int32_t z, uint32_t layer = 0) {
        auto const key = std::tuple{dim, x, y, z, layer};
        auto const it  = lowerBoundKey(key);
        if (it == entries.end() || it->positionKey() != key) return false;
        entries.erase(it);
        return true;
    }

    [[nodiscard]] BlockOverrideEntry const*
    find(int32_t dim, int32_t x, int32_t y, int32_t z, uint32_t layer = 0) const noexcept {
        auto const key = std::tuple{dim, x, y, z, layer};
        auto const it  = lowerBoundKey(key);
        if (it == entries.end() || it->positionKey() != key) return nullptr;
        return &*it;
    }

    bool operator==(BlockOverrideSet const&) const = default;
};

} // namespace playback::core::model

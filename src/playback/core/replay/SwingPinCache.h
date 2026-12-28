#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <unordered_map>
#include <unordered_set>

namespace playback::core::replay {

struct SwingPinEpoch {
    std::uint64_t sessionId{};
    std::uint64_t seekGeneration{};
    bool          hasEntityTime{};
    std::int64_t  timeNumerator{};
    std::int64_t  timeDenominator{};

    [[nodiscard]] bool operator==(SwingPinEpoch const&) const = default;
};

struct SwingPinKey {
    std::int64_t   uniqueId{};
    std::uintptr_t actorAddr{};

    [[nodiscard]] bool operator==(SwingPinKey const&) const = default;
};

struct SwingPinKeyHash {
    [[nodiscard]] std::size_t operator()(SwingPinKey const& k) const noexcept {
        std::uint64_t const a = static_cast<std::uint64_t>(k.uniqueId);
        std::uint64_t const b = static_cast<std::uint64_t>(k.actorAddr);
        return std::hash<std::uint64_t>{}(a ^ (b + 0x9e3779b97f4a7c15ULL + (a << 6U) + (a >> 2U)));
    }
};

using SwingPinKeySet = std::unordered_set<SwingPinKey, SwingPinKeyHash>;

// Rebuild-safe identity: prefer uniqueId with actorAddr = 0 whenever uniqueId is valid.
[[nodiscard]] constexpr SwingPinKey makeSwingPinKey(std::int64_t uniqueId, std::uintptr_t actorAddr) noexcept {
    if (uniqueId != 0 && uniqueId != -1) return {uniqueId, 0};
    return {0, actorAddr};
}

template <class TSnapshot>
struct PinnedSwingCache {
    bool                                                        valid{};
    SwingPinEpoch                                               epoch{};
    std::unordered_map<SwingPinKey, TSnapshot, SwingPinKeyHash> entries;

    void clear() noexcept {
        valid = false;
        epoch = {};
        entries.clear();
    }

    void syncEpoch(SwingPinEpoch const& next) noexcept {
        if (!valid || epoch != next) {
            clear();
            valid = true;
            epoch = next;
        }
    }

    [[nodiscard]] TSnapshot const& pin(SwingPinKey const& key, TSnapshot const& live, SwingPinKeySet& visited) {
        visited.insert(key);
        return entries.try_emplace(key, live).first->second;
    }

    void pruneUnvisited(SwingPinKeySet const& visited, bool visitedOk = true) {
        if (!visitedOk || visited.empty()) {
            entries.clear();
            return;
        }
        std::erase_if(entries, [&](auto const& entry) { return !visited.contains(entry.first); });
    }
};

struct SwingAttackAnimFreeze {
    bool  writeAttackAnim{};
    float attackAnim{};
    bool  writeOAttackAnim{};
    float oAttackAnim{};
};

[[nodiscard]] inline SwingAttackAnimFreeze makeSwingAttackAnimFreeze(
    bool  hasAttackAnim,
    float attackAnim,
    bool  hasOAttackAnim,
    float oAttackAnim
) noexcept {
    if (hasAttackAnim && std::isfinite(attackAnim)) {
        return {true, attackAnim, true, attackAnim};
    }
    if (hasOAttackAnim && std::isfinite(oAttackAnim)) {
        return {false, 0.0f, true, oAttackAnim};
    }
    return {};
}

} // namespace playback::core::replay

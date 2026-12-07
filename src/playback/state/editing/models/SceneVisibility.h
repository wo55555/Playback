#pragma once

#include <algorithm>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace playback::state::editing::model {

// Per-scene world visibility. Applies to both preview and export.
struct SceneVisibility {
    // Replay-stable entity keys, the same strings the subject pickers use: a player UUID, "" for the recording
    // player, or "entity:<ActorUniqueID>" for other entities. Kept sorted and unique.
    std::vector<std::string> hiddenEntities;

    bool hidePlayers{false};
    bool hideSpectators{false};
    bool hideHostileMobs{false};
    bool hidePassiveMobs{false};
    bool hideItemDrops{false};
    bool hideXpOrbs{false};
    bool hideProjectiles{false};
    bool hideOtherEntities{false};
    bool hideParticles{false};

    [[nodiscard]] bool isDefault() const noexcept {
        return hiddenEntities.empty() && !hidePlayers && !hideSpectators && !hideHostileMobs && !hidePassiveMobs
            && !hideItemDrops && !hideXpOrbs && !hideProjectiles && !hideOtherEntities && !hideParticles;
    }

    [[nodiscard]] bool isHidden(std::string_view key) const noexcept {
        return std::ranges::binary_search(hiddenEntities, key, std::less<>{});
    }

    // Returns true when the list changed.
    bool setHidden(std::string_view key, bool hidden) {
        auto const it      = std::ranges::lower_bound(hiddenEntities, key, std::less<>{});
        bool const present = it != hiddenEntities.end() && *it == key;
        if (hidden == present) return false;
        if (hidden) hiddenEntities.emplace(it, key);
        else hiddenEntities.erase(it);
        return true;
    }

    void normalize() {
        std::ranges::sort(hiddenEntities);
        auto const tail = std::ranges::unique(hiddenEntities);
        hiddenEntities.erase(tail.begin(), tail.end());
    }

    bool operator==(SceneVisibility const&) const = default;
};

} // namespace playback::state::editing::model

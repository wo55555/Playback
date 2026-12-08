#pragma once

#include "playback/state/editing/models/SceneVisibility.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string_view>
#include <unordered_set>

namespace playback::core::replay {

struct EntityVisibilityState {
    std::unordered_set<int64_t> hiddenUniqueIds;

    bool hidePlayers{false};
    bool hideSpectators{false};
    bool hideHostileMobs{false};
    bool hidePassiveMobs{false};
    bool hideItemDrops{false};
    bool hideXpOrbs{false};
    bool hideProjectiles{false};
    bool hideOtherEntities{false};
    bool hideParticles{false};

    bool operator==(EntityVisibilityState const&) const = default;
};

// Pure diff engine resolving SceneVisibility keys to actor IDs and returning updates only on change.
class EntityVisibilityDiff {
public:
    using SubjectIdResolver = std::function<std::optional<int64_t>(std::string_view)>;

    [[nodiscard]] std::optional<EntityVisibilityState> computeUpdate(
        state::editing::model::SceneVisibility const& visibility,
        std::size_t                                   subjectGeneration,
        SubjectIdResolver const&                      resolveSubject
    );

    void invalidate() noexcept;

private:
    std::optional<state::editing::model::SceneVisibility> mVisibility;
    std::optional<EntityVisibilityState>                  mPushed;
    std::size_t                                           mSubjectGeneration{};
};

} // namespace playback::core::replay

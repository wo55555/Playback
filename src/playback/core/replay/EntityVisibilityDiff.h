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

enum class EntityFilterCategory : uint8_t {
    Players,
    HostileMobs,
    PassiveMobs,
    ItemDrops,
    XpOrbs,
    Projectiles,
    Other,
};

inline constexpr uint32_t kActorCategoryMob         = 1u << 1;
inline constexpr uint32_t kActorCategoryMonster     = 1u << 2;
inline constexpr uint32_t kActorTypeItemEntity      = 64u;
inline constexpr uint32_t kActorTypeExperience      = 69u;
inline constexpr uint32_t kActorTypeEyeOfEnder      = 70u;
inline constexpr uint32_t kActorTypeFireworksRocket = 72u;
inline constexpr uint32_t kActorTypeFishingHook     = 77u;
inline constexpr uint32_t kActorTypeArmorStand      = 317u;
inline constexpr uint32_t kActorTypeProjectileFlag  = 0x00400000u;

// Function object avoids ADL collisions with platform-local helpers taking EntityVisibilityState.
struct FiltersAnyActorFn {
    [[nodiscard]] bool operator()(EntityVisibilityState const& s) const noexcept {
        return !s.hiddenUniqueIds.empty() || s.hidePlayers || s.hideSpectators || s.hideHostileMobs || s.hidePassiveMobs
            || s.hideItemDrops || s.hideXpOrbs || s.hideProjectiles || s.hideOtherEntities;
    }
};

inline constexpr FiltersAnyActorFn filtersAnyActor{};

[[nodiscard]] inline bool isProjectileActorType(uint32_t type) noexcept {
    return (type & kActorTypeProjectileFlag) == kActorTypeProjectileFlag || type == kActorTypeFireworksRocket
        || type == kActorTypeFishingHook || type == kActorTypeEyeOfEnder;
}

[[nodiscard]] inline EntityFilterCategory
classifyEntityFilterCategory(bool isPlayer, uint32_t actorType, uint32_t actorCategories) noexcept {
    if (isPlayer) return EntityFilterCategory::Players;
    if (actorType == kActorTypeItemEntity) return EntityFilterCategory::ItemDrops;
    if (actorType == kActorTypeExperience) return EntityFilterCategory::XpOrbs;
    if (isProjectileActorType(actorType)) return EntityFilterCategory::Projectiles;
    if (actorType == kActorTypeArmorStand) return EntityFilterCategory::Other;
    if ((actorCategories & kActorCategoryMonster) == kActorCategoryMonster) return EntityFilterCategory::HostileMobs;
    if ((actorCategories & kActorCategoryMob) == kActorCategoryMob) return EntityFilterCategory::PassiveMobs;
    return EntityFilterCategory::Other;
}

[[nodiscard]] inline bool isEntityCategoryHidden(
    EntityVisibilityState const& s,
    bool                         isPlayer,
    bool                         isSpectator,
    EntityFilterCategory         category
) noexcept {
    if (isPlayer) {
        return s.hidePlayers || (s.hideSpectators && isSpectator);
    }
    switch (category) {
    case EntityFilterCategory::Players:
        return s.hidePlayers || (s.hideSpectators && isSpectator);
    case EntityFilterCategory::ItemDrops:
        return s.hideItemDrops;
    case EntityFilterCategory::XpOrbs:
        return s.hideXpOrbs;
    case EntityFilterCategory::Projectiles:
        return s.hideProjectiles;
    case EntityFilterCategory::HostileMobs:
        return s.hideHostileMobs;
    case EntityFilterCategory::PassiveMobs:
        return s.hidePassiveMobs;
    case EntityFilterCategory::Other:
    default:
        return s.hideOtherEntities;
    }
}

[[nodiscard]] inline bool isEntityFilteredOut(
    EntityVisibilityState const& s,
    bool                         isPlayer,
    bool                         isSpectator,
    std::optional<int64_t>       uniqueId,
    std::optional<uint32_t>      actorType,
    std::optional<uint32_t>      actorCategories
) noexcept {
    if (!s.hiddenUniqueIds.empty() && uniqueId && *uniqueId != -1 && s.hiddenUniqueIds.contains(*uniqueId)) {
        return true;
    }
    if (isPlayer) {
        return s.hidePlayers || (s.hideSpectators && isSpectator);
    }
    if (!actorType) {
        return false;
    }
    return isEntityCategoryHidden(
        s,
        false,
        false,
        classifyEntityFilterCategory(false, *actorType, actorCategories.value_or(0u))
    );
}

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

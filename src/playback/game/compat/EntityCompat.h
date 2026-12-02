#pragma once

#include "mc/deps/ecs/gamerefs_entity/EntityContext.h"
#include "mc/entity/components/DimensionStateComponent.h"
#include "mc/entity/components/LoadingStateComponent.h"
#include "mc/world/actor/Actor.h"
#include "mc/world/actor/ActorFlags.h"
#if __has_include("mc/entity/components/MobWalkAnimationComponent.h")
#include "mc/entity/components/MobWalkAnimationComponent.h"
#include "mc/world/actor/ActorType.h"
#include "mc/world/actor/BuiltInMobComponents.h"
#include "mc/world/actor/Mob.h"
#else
#include "mc/entity/components/ActorWalkAnimationComponent.h"
#include "mc/world/actor/BuiltInActorComponents.h"
#endif
#include "mc/world/actor/player/Player.h"
#include "mc/world/effect/EffectDuration.h"
#include "mc/world/effect/MobEffect.h"
#include "mc/world/effect/MobEffectInstance.h"
#include "mc/world/item/ItemStack.h"

namespace playback::game::compat {

void                     setActorStatusFlag(Actor& actor, ActorFlags flag, bool value);
[[nodiscard]] bool       isActorInsidePortal(Actor const& actor);
[[nodiscard]] MobEffect* confusionMobEffect();

[[nodiscard]] inline int mobEffectDuration(MobEffectInstance const& effect) noexcept {
    return effect.mDuration->mValue;
}

[[nodiscard]] inline bool isActorRiding(Actor const& actor) {
    return actor.getVehicle() != nullptr;
}

#if __has_include("mc/entity/components/MobWalkAnimationComponent.h")
using WalkAnimationComponent = MobWalkAnimationComponent;

[[nodiscard]] inline WalkAnimationComponent* walkAnimationComponent(Actor& actor) {
    if (!actor.isType(ActorType::Mob)) return nullptr;
    return static_cast<Mob&>(actor).mBuiltInMobComponents->mWalkAnimationComponent.get();
}
#else
using WalkAnimationComponent = ActorWalkAnimationComponent;

[[nodiscard]] inline WalkAnimationComponent* walkAnimationComponent(Actor& actor) {
    return actor.mBuiltInComponents->mWalkAnimationComponent.get();
}
#endif

[[nodiscard]] inline bool isPlayerScoping(Player const& player) { return player.isScoping(); }

[[nodiscard]] inline bool isActorOnFire(Actor const& actor) { return actor.isOnFire(); }

[[nodiscard]] inline bool sameHandItem(ItemStack const& a, ItemStack const& b) {
    return a.isNull() ? b.isNull() : !b.isNull() && a.getId() == b.getId() && a.hasSameAuxValue(b);
}

[[nodiscard]] bool hasFinishedDimensionLoading(EntityContext const& context);

inline void forceFinishDimensionLoadingComponents(EntityContext& context) {
    auto* dimension    = context.tryGetComponent<DimensionStateComponent>().as_ptr();
    auto* loadingState = context.tryGetComponent<LoadingStateComponent>().as_ptr();
    if (dimension) dimension->mDimensionState = DimensionStateComponent::DimensionState::Ready;
    if (loadingState) loadingState->mLoadingState = LoadingState::Done;
}

} // namespace playback::game::compat

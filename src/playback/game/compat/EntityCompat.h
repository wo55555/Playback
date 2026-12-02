#pragma once

#include "playback/game/sym/GameSymbols.h"
#include "playback/generated/SdkExports.h"

#include "mc/deps/ecs/gamerefs_entity/EntityContext.h"
#include "mc/entity/components/DimensionStateComponent.h"
#include "mc/entity/components/InsideBlockComponent.h"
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
#include "mc/world/actor/provider/SynchedActorDataAccess.h"
#include "mc/world/effect/EffectDuration.h"
#include "mc/world/effect/MobEffect.h"
#if !PLAYBACK_SDK_HAS_MC_MOB_EFFECT_CONFUSION
#include "mc/world/effect/MobEffectIds.h"
#endif
#include "mc/world/effect/MobEffectInstance.h"
#include "mc/world/item/ItemStack.h"
#include "mc/world/level/block/Block.h"
#include "mc/world/level/block/BlockType.h"
#include "mc/world/level/block/VanillaBlockTypeIds.h"

#if PLAYBACK_SDK_HAS_MC_HAS_FINISHED_LOADING
#include "mc/deps/ecs/gamerefs_entity/GameRefsEntity.h"
#include "mc/entity/systems/ClientLoadingProgressTickingSystem.h"
#endif

namespace playback::game::compat {

inline void setActorStatusFlag(Actor& actor, ActorFlags flag, bool value) {
#if PLAYBACK_SDK_HAS_MC_ACTOR_SET_STATUS_FLAG
    actor.setStatusFlag(flag, value);
#else
    SynchedActorDataAccess::setActorFlag(actor.getEntityContext(), flag, value);
#endif
}

[[nodiscard]] inline bool isActorInsidePortal(Actor const& actor) {
#if PLAYBACK_SDK_HAS_MC_ACTOR_IS_INSIDE_PORTAL
    return actor.isInsidePortal();
#else
    auto const*  inside = actor.getEntityContext().tryGetComponent<InsideBlockComponent>().as_ptr();
    Block const* block  = inside ? inside->mInsideBlock : nullptr;
    if (!block) return false;
    auto const& name = block->getBlockType().mNameInfo->mFullName.get();
    return name == VanillaBlockTypeIds::Portal() || name == VanillaBlockTypeIds::EndPortal();
#endif
}

[[nodiscard]] inline MobEffect* confusionMobEffect() {
#if PLAYBACK_SDK_HAS_MC_MOB_EFFECT_CONFUSION
    return MobEffect::CONFUSION();
#else
    return MobEffect::mMobEffects()[MobEffectIds::Confusion].get();
#endif
}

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

[[nodiscard]] inline bool hasFinishedDimensionLoading(EntityContext const& context) {
#if PLAYBACK_SDK_HAS_MC_HAS_FINISHED_LOADING
    return ClientLoadingProgressTickingSystem::hasFinishedLoading(context);
#else
    if (auto const fn =
            game::sym::resolveOptionalFunction<bool (*)(EntityContext const&)>(game::sym::keys::HasFinishedLoading)) {
        return fn(context);
    }
    auto const* loadingState = context.tryGetComponent<LoadingStateComponent>().as_ptr();
    return !loadingState || loadingState->mLoadingState == LoadingState::Done;
#endif
}

inline void forceFinishDimensionLoadingComponents(EntityContext& context) {
    auto* dimension    = context.tryGetComponent<DimensionStateComponent>().as_ptr();
    auto* loadingState = context.tryGetComponent<LoadingStateComponent>().as_ptr();
    if (dimension) dimension->mDimensionState = DimensionStateComponent::DimensionState::Ready;
    if (loadingState) loadingState->mLoadingState = LoadingState::Done;
}

} // namespace playback::game::compat

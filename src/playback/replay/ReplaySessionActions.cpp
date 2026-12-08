#include "ReplaySessionInternal.h"

#include "playback/game/compat/EntityCompat.h"

#include "mc/deps/vanilla_components/OnGroundFlagComponent.h"
#include "mc/entity/components/ActorRotationComponent.h"
#include "mc/entity/components/MobBodyRotationComponent.h"
#include "mc/entity/components/MovementInterpolatorComponent.h"
#include "mc/entity/components/RenderPositionComponent.h"
#include "mc/entity/components/RenderRotationComponent.h"
#include "mc/entity/components/WalkDistComponent.h"
#include "mc/world/actor/BuiltInActorComponents.h"
#include "mc/world/level/Level.h"

#include <algorithm>
#include <cmath>
#include <optional>
#include <unordered_map>
#include <unordered_set>

namespace playback::replay {
namespace detail {

void resetReplayWalkAnimation(Actor& actor, std::optional<visuals::EntityRenderKey> renderKey) {
    gReplayWalkAnimState.erase(actor.getOrCreateUniqueID().rawID);
    if (auto* walk = game::compat::walkAnimationComponent(actor)) {
        walk->mWalkAnimSpeedO   = 0.0f;
        walk->mWalkAnimSpeed    = 0.0f;
        walk->mWalkAnimPos      = 0.0f;
        walk->mMovementThisTick = 0.0f;
    }
    if (renderKey) {
        visuals::removeReplayEntityWalkAnimation(*renderKey);
    }
}

void advanceReplayWalkAnimation(
    Actor&                                  actor,
    float                                   horizontalDistance,
    bool                                    riding,
    int                                     tick,
    std::optional<visuals::EntityRenderKey> renderKey
) {
    auto&       state        = gReplayWalkAnimState[actor.getOrCreateUniqueID().rawID];
    float const prevSpeed    = state.speedNew;
    float const prevPos      = state.pos;
    float const targetSpeed  = riding ? 0.0f : std::min(horizontalDistance * 4.0f, 1.0f);
    state.speedOld           = state.speedNew;
    state.speedNew          += (targetSpeed - state.speedNew) * 0.4f;
    state.pos               += state.speedNew;
    state.lastTick           = tick;

    if (auto* walk = game::compat::walkAnimationComponent(actor)) {
        walk->mWalkAnimSpeedO = state.speedOld;
        walk->mWalkAnimSpeed  = state.speedNew;
        walk->mWalkAnimPos    = state.pos;
    }
    if (renderKey) {
        visuals::queueReplayEntityWalkAnimation(*renderKey, prevSpeed, state.speedNew, prevPos, state.pos);
    }
}

void decayIdleReplayWalkAnimation(
    Level&                                                             level,
    Actor const*                                                       replayPlayer,
    std::unordered_set<ActorUniqueID> const&                           recordedEntityIds,
    std::unordered_map<ActorUniqueID, visuals::EntityRenderKey> const& entityRenderKeys,
    int                                                                tick
) {
    for (auto it = gReplayWalkAnimState.begin(); it != gReplayWalkAnimState.end();) {
        auto& state = it->second;
        if (state.lastTick == tick) {
            ++it;
            continue;
        }
        ActorUniqueID const id{it->first};
        if (!recordedEntityIds.contains(id)) {
            it = gReplayWalkAnimState.erase(it);
            continue;
        }
        auto* actor = level.fetchEntity(id, false);
        if (!actor || actor == replayPlayer) {
            ++it;
            continue;
        }
        float const prevSpeed  = state.speedNew;
        float const prevPos    = state.pos;
        state.speedOld         = state.speedNew;
        state.speedNew        += (0.0f - state.speedNew) * 0.4f;
        state.pos             += state.speedNew;
        state.lastTick         = tick;

        bool const settled = state.speedNew < 1e-4f && state.speedOld < 1e-4f;
        if (settled) {
            state.speedOld = 0.0f;
            state.speedNew = 0.0f;
        }
        if (auto* walk = game::compat::walkAnimationComponent(*actor)) {
            walk->mWalkAnimSpeedO = state.speedOld;
            walk->mWalkAnimSpeed  = state.speedNew;
            walk->mWalkAnimPos    = state.pos;
        }
        if (auto distance = actor->getEntityContext().tryGetComponent<WalkDistComponent>()) {
            distance->mPrevious = distance->mCurrent;
        }
        if (auto const keyIt = entityRenderKeys.find(id); keyIt != entityRenderKeys.end()) {
            visuals::queueReplayEntityWalkAnimation(keyIt->second, prevSpeed, state.speedNew, prevPos, state.pos);
        }
        if (settled) {
            it = gReplayWalkAnimState.erase(it);
        } else {
            ++it;
        }
    }
}

// Replay disables interpolation steps, so packet head/body yaw must be applied directly.
void pinReplayEntityHeadRotation(Actor& actor, float headYaw, float bodyYaw) {
    actor.setYHeadRotations(headYaw, headYaw);
    if (auto bodyRotation = actor.getEntityContext().tryGetComponent<MobBodyRotationComponent>()) {
        bodyRotation->mYBodyRot  = bodyYaw;
        bodyRotation->mYBodyRotO = bodyYaw;
    }
}

// Bedrock's WalkDistComponent advances by exactly the horizontal distance moved (measured live, ratio 1.000).
constexpr float WalkDistancePerBlock = 1.0f;

void applyReplayEntityMovement(
    Actor&                                  actor,
    Vec3 const&                             position,
    visuals::EntityRenderPose const&        previousPose,
    Vec2 const&                             rotation,
    float                                   headYaw,
    bool                                    onGround,
    int                                     tick,
    std::optional<visuals::EntityRenderKey> renderKey
) {
    Vec3 const previousPosition{
        previousPose.position.x,
        previousPose.position.y,
        previousPose.position.z,
    };
    auto& state     = *actor.mBuiltInComponents->mStateVectorComponent;
    state.mPos      = position;
    state.mPosPrev  = previousPosition;
    state.mPosDelta = Vec3{
        position.x - previousPosition.x,
        position.y - previousPosition.y,
        position.z - previousPosition.z,
    };

    auto& entityContext = actor.getEntityContext();
    if (onGround) {
        if (!entityContext.hasComponent<OnGroundFlagComponent>()) {
            entityContext.getRegistry().emplace<OnGroundFlagComponent>(entityContext.mEntity);
        }
    } else {
        entityContext.removeComponent<OnGroundFlagComponent>();
    }

    float const horizontal = std::hypot(state.mPosDelta->x, state.mPosDelta->z);
    bool const  riding     = isActorRiding(actor);
    if (auto distance = entityContext.tryGetComponent<WalkDistComponent>()) {
        distance->mPrevious = distance->mCurrent;
        if (!riding) {
            distance->mCurrent += horizontal * WalkDistancePerBlock;
        }
    }
    advanceReplayWalkAnimation(actor, horizontal, riding, tick, renderKey);
    if (actor.isPlayer()) {
        updateReplayHandBob(actor, riding ? 0.0f : horizontal);
        gReplayHandBobTick[actor.getOrCreateUniqueID().rawID] = tick;
    }
    actor.mBuiltInComponents->mActorRotationComponent->mRot     = rotation;
    actor.mBuiltInComponents->mActorRotationComponent->mRotPrev = rotation;
    syncReplayRenderTransform(actor, position, rotation);
    visuals::syncReplayEntityBoundingBox(actor, {position.x, position.y, position.z});

    auto const interpolator = actor.getEntityContext().tryGetComponent<MovementInterpolatorComponent>();
    if (!interpolator) return;
    *interpolator->mPos          = position;
    *interpolator->mRot          = rotation;
    interpolator->mHeadYaw       = headYaw;
    interpolator->mPositionSteps = 0;
    interpolator->mRotationSteps = 0;
    interpolator->mHeadYawSteps  = 0;
}

void applyReplayRidingMovement(
    Actor&                                  actor,
    Vec3 const&                             position,
    Vec2 const&                             rotation,
    float                                   headYaw,
    float                                   bodyYaw,
    bool                                    onGround,
    bool                                    snapMovement,
    int                                     tick,
    std::optional<visuals::EntityRenderKey> renderKey
) {
    actor.mBuiltInComponents->mActorRotationComponent->mRot     = rotation;
    actor.mBuiltInComponents->mActorRotationComponent->mRotPrev = rotation;
    pinReplayEntityHeadRotation(actor, headYaw, bodyYaw);

    auto& entityContext = actor.getEntityContext();
    if (auto renderRotation = entityContext.tryGetComponent<RenderRotationComponent>()) {
        renderRotation->mRot = rotation;
    }

    if (onGround) {
        if (!entityContext.hasComponent<OnGroundFlagComponent>()) {
            entityContext.getRegistry().emplace<OnGroundFlagComponent>(entityContext.mEntity);
        }
    } else {
        entityContext.removeComponent<OnGroundFlagComponent>();
    }

    if (auto interpolator = entityContext.tryGetComponent<MovementInterpolatorComponent>()) {
        *interpolator->mRot          = rotation;
        interpolator->mHeadYaw       = headYaw;
        interpolator->mRotationSteps = 0;
        interpolator->mHeadYawSteps  = 0;
    }

    if (auto distance = entityContext.tryGetComponent<WalkDistComponent>()) {
        distance->mPrevious = distance->mCurrent;
    }
    if (snapMovement) {
        resetReplayWalkAnimation(actor, renderKey);
    } else if (gReplayWalkAnimState.contains(actor.getOrCreateUniqueID().rawID)) {
        advanceReplayWalkAnimation(actor, 0.0f, true, tick, renderKey);
    } else if (auto* walk = game::compat::walkAnimationComponent(actor)) {
        walk->mWalkAnimSpeedO = 0.0f;
        walk->mWalkAnimSpeed  = 0.0f;
    }
    if (actor.isPlayer()) {
        updateReplayHandBob(actor, 0.0f);
        gReplayHandBobTick[actor.getOrCreateUniqueID().rawID] = tick;
    }

    if (snapMovement) {
        Actor* vehicle        = actor.getVehicle();
        bool   farFromVehicle = false;
        if (vehicle) {
            Vec3 const delta = actor.getPosition() - vehicle->getPosition();
            farFromVehicle   = delta.x * delta.x + delta.y * delta.y + delta.z * delta.z > 16.0f;
        }
        if (!vehicle || farFromVehicle) {
            auto& state     = *actor.mBuiltInComponents->mStateVectorComponent;
            state.mPos      = position;
            state.mPosPrev  = position;
            state.mPosDelta = Vec3{};
            if (auto renderPosition = entityContext.tryGetComponent<RenderPositionComponent>()) {
                renderPosition->mValue = position;
            }
            visuals::syncReplayEntityBoundingBox(actor, {position.x, position.y, position.z});
        }
    }
}

} // namespace detail
} // namespace playback::replay

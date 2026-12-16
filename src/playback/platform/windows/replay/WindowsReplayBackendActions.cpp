#include "playback/platform/windows/replay/WindowsReplayBackendInternal.h"

#include "playback/CompatApi.h"
#include "playback/audio/MemorySoundHooks.h"
#include "playback/audio/PreviewAudio.h"
#include "playback/core/replay/ReplayEngine.h"
#include "playback/core/replay/ReplayExportTimelineState.h"
#include "playback/core/replay/ReplayMemorySoundCache.h"
#include "playback/editor/graphics/CameraRenderHooks.h"
#include "playback/game/Services.h"
#include "playback/game/compat/EntityCompat.h"
#include "playback/game/compat/SdkCompat.h"
#include "playback/integration/CompatClock.h"
#include "playback/integration/ModDataRegistry.h"
#include "playback/visuals/ReplayEntityInterpolator.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/network/LegacyClientNetworkHandler.h"
#include "mc/client/sound/SoundEngine.h"
#include "mc/deps/core/file/Path.h"
#include "mc/deps/ecs/strict/StrictEntityContext.h"
#include "mc/deps/vanilla_components/OnGroundFlagComponent.h"
#include "mc/deps/vanilla_components/PlayerBobComponent.h"
#include "mc/deps/vanilla_components/StateVectorComponent.h"
#include "mc/entity/components/ActorHeadRotationComponent.h"
#include "mc/entity/components/ActorRotationComponent.h"
#include "mc/entity/components/DynamicRenderOffsetComponent.h"
#include "mc/entity/components/FallFlyTicksComponent.h"
#include "mc/entity/components/MobBodyRotationComponent.h"
#include "mc/entity/components/MovementInterpolatorComponent.h"
#include "mc/entity/components/MovementWasCorrectedComponent.h"
#include "mc/entity/components/RenderPositionComponent.h"
#include "mc/entity/components/RenderRotationComponent.h"
#include "mc/entity/components/WalkDistComponent.h"
#include "mc/network/IPacketHandlerDispatcher.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/packet/MoveActorAbsolutePacket.h"
#include "mc/network/packet/MovePlayerPacket.h"
#include "mc/world/actor/ActorFlags.h"
#include "mc/world/actor/BuiltInActorComponents.h"
#include "mc/world/attribute/AttributeData.h"
#include "mc/world/attribute/AttributeInstance.h"
#include "mc/world/attribute/AttributeModificationContext.h"
#include "mc/world/attribute/SharedAttributes.h"
#include "mc/world/level/Level.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <format>
#include <memory>
#include <optional>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace playback::platform::windows::replay {

namespace detail {

namespace {

// Bedrock's WalkDistComponent advances by exactly the horizontal distance moved (measured live, ratio 1.000).
constexpr float WalkDistancePerBlock = 1.0f;

// GlideInputSystem only ticks players with a local/server input request, leaving RemotePlayer::FallFlyTicksComponent
// stuck at 0 so getDamageOrGlidingXYRotation keeps the gliding body nearly upright.
constexpr int FullGlideFallFlyTicks = 10;

template <class MapT>
void notifyAttributeModified(MapT& attributes, AttributeInstance& instance) {
    if constexpr (requires { attributes.mOnAttributeModified.get(); }) {
        if (auto const onModified = attributes.mOnAttributeModified.get()) {
            (attributes.*onModified)(instance);
        }
    } else if constexpr (requires { attributes.mOnAttributeModified; }) {
        if (auto const onModified = attributes.mOnAttributeModified) {
            (attributes.*onModified)(instance);
        }
    }
}

} // namespace

std::optional<visuals::EntityRenderKey> replayEntityRenderKey(Level const& level, ActorUniqueID id) {
    auto const context = level.fetchStrictEntity(id, false);
    auto const entity  = *context.mEntity;
    if (entity.isNull()) return std::nullopt;
    return visuals::EntityRenderKey{context.mRegistryId, entity.mRawId};
}

visuals::EntityRenderPose replayRenderPose(Actor const& actor) {
    auto const& context  = actor.getEntityContext();
    auto const  rotation = actor.getRotation();

    float headYaw = rotation.y;
    if (auto const headRotation = context.tryGetComponent<ActorHeadRotationComponent>()) {
        headYaw = headRotation->mYHeadRot;
    }

    float bodyYaw = rotation.y;
    if (auto const bodyRotation = context.tryGetComponent<MobBodyRotationComponent>()) {
        bodyYaw = bodyRotation->mYBodyRot;
    }

    return {replayRenderPosition(actor.getPosition()), rotation.x, rotation.y, headYaw, bodyYaw};
}

void syncReplayRenderTransform(Actor& actor, Vec3 const& position, Vec2 const& rotation) {
    auto& context = actor.getEntityContext();
    if (auto renderPos = context.tryGetComponent<RenderPositionComponent>()) renderPos->mValue = position;
    if (auto renderRot = context.tryGetComponent<RenderRotationComponent>()) renderRot->mRot = rotation;
}

std::vector<visuals::EntityRenderTarget> collectEntityRenderTargets(
    Level&                                                             level,
    std::unordered_map<ActorUniqueID, visuals::EntityRenderKey> const& renderKeys
) {
    std::vector<visuals::EntityRenderTarget> targets;
    targets.reserve(renderKeys.size());
    for (auto const& [id, key] : renderKeys) {
        targets.push_back({key, level.fetchEntity(id, false)});
    }
    return targets;
}

void resetReplayWalkAnimation(
    Actor&                                                 actor,
    std::unordered_map<int64_t, ReplayWalkAnimationState>& walkAnimations,
    std::optional<visuals::EntityRenderKey>                renderKey
) {
    walkAnimations.erase(actor.getOrCreateUniqueID().rawID);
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
    Actor&                                                 actor,
    std::unordered_map<int64_t, ReplayWalkAnimationState>& walkAnimations,
    float                                                  horizontalDistance,
    bool                                                   riding,
    int                                                    tick,
    std::optional<visuals::EntityRenderKey>                renderKey
) {
    auto&       state        = walkAnimations[actor.getOrCreateUniqueID().rawID];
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
    std::unordered_map<int64_t, ReplayWalkAnimationState>&             walkAnimations,
    int                                                                tick
) {
    for (auto it = walkAnimations.begin(); it != walkAnimations.end();) {
        auto& state = it->second;
        if (state.lastTick == tick) {
            ++it;
            continue;
        }
        ActorUniqueID const id{it->first};
        if (!recordedEntityIds.contains(id)) {
            it = walkAnimations.erase(it);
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
            it = walkAnimations.erase(it);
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

void applyReplayEntityMovement(
    Actor&                                                 actor,
    Vec3 const&                                            position,
    visuals::EntityRenderPose const&                       previousPose,
    Vec2 const&                                            rotation,
    float                                                  headYaw,
    bool                                                   onGround,
    int                                                    tick,
    std::unordered_map<int64_t, ReplayWalkAnimationState>& walkAnimations,
    std::unordered_map<int64_t, int>&                      handBobTicks,
    std::optional<visuals::EntityRenderKey>                renderKey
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
    advanceReplayWalkAnimation(actor, walkAnimations, horizontal, riding, tick, renderKey);
    if (actor.isPlayer()) {
        updateReplayHandBob(actor, riding ? 0.0f : horizontal);
        handBobTicks[actor.getOrCreateUniqueID().rawID] = tick;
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
    Actor&                                                 actor,
    Vec3 const&                                            position,
    Vec2 const&                                            rotation,
    float                                                  headYaw,
    float                                                  bodyYaw,
    bool                                                   onGround,
    bool                                                   snapMovement,
    int                                                    tick,
    std::unordered_map<int64_t, ReplayWalkAnimationState>& walkAnimations,
    std::unordered_map<int64_t, int>&                      handBobTicks,
    std::optional<visuals::EntityRenderKey>                renderKey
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
        resetReplayWalkAnimation(actor, walkAnimations, renderKey);
    } else if (walkAnimations.contains(actor.getOrCreateUniqueID().rawID)) {
        advanceReplayWalkAnimation(actor, walkAnimations, 0.0f, true, tick, renderKey);
    } else if (auto* walk = game::compat::walkAnimationComponent(actor)) {
        walk->mWalkAnimSpeedO = 0.0f;
        walk->mWalkAnimSpeed  = 0.0f;
    }
    if (actor.isPlayer()) {
        updateReplayHandBob(actor, 0.0f);
        handBobTicks[actor.getOrCreateUniqueID().rawID] = tick;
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

void cancelNativeMovementInterpolation(
    Actor&                                                 actor,
    Vec3 const&                                            position,
    Vec2 const&                                            rotation,
    float                                                  headYaw,
    std::unordered_map<int64_t, ReplayWalkAnimationState>& walkAnimations
) {
    // Pin the pose directly so the vanilla movement system cannot re-apply the previous one.
    actor.mBuiltInComponents->mStateVectorComponent->mPos       = position;
    actor.mBuiltInComponents->mStateVectorComponent->mPosPrev   = position;
    actor.mBuiltInComponents->mStateVectorComponent->mPosDelta  = Vec3{};
    actor.mBuiltInComponents->mActorRotationComponent->mRot     = rotation;
    actor.mBuiltInComponents->mActorRotationComponent->mRotPrev = rotation;
    syncReplayRenderTransform(actor, position, rotation);
    visuals::syncReplayEntityBoundingBox(actor, {position.x, position.y, position.z});

    auto& context = actor.getEntityContext();
    context.removeComponent<MovementWasCorrectedComponent>();
    if (auto dynamicOffset = context.tryGetComponent<DynamicRenderOffsetComponent>()) {
        dynamicOffset->mCurrentOffset      = Vec3{};
        dynamicOffset->mNormalizedOffset   = Vec3{};
        dynamicOffset->mPreviousOffset     = Vec3{};
        dynamicOffset->mInterpolationSpeed = 0.0f;
        dynamicOffset->mCurrentPosDelta    = Vec3{};
    }

    resetReplayWalkAnimation(actor, walkAnimations);

    auto const interpolator = context.tryGetComponent<MovementInterpolatorComponent>();
    if (!interpolator) return;

    *interpolator->mPos          = position;
    *interpolator->mRot          = rotation;
    interpolator->mHeadYaw       = headYaw;
    interpolator->mPositionSteps = 0;
    interpolator->mRotationSteps = 0;
    interpolator->mHeadYawSteps  = 0;
}

// PlayerTickBobSystem (1.26.20.04): the held map sways from this component. A remote player never runs that system.
void updateReplayHandBob(Actor& actor, float horizontalSpeed) {
    auto& context = actor.getEntityContext();
    auto  bob     = context.tryGetComponent<PlayerBobComponent>();
    if (!bob) {
        context.getRegistry().emplace<PlayerBobComponent>(context.mEntity);
        bob = context.tryGetComponent<PlayerBobComponent>();
        if (!bob) return;
    }
    float const target  = actor.getStatusFlag(ActorFlags::Swimming) ? 0.0f : std::min(0.1f, horizontalSpeed);
    bob->mBobPrev       = bob->mBob;
    bob->mBob          += (target - bob->mBob) * 0.08f;
}

void updateReplayGlidingTicks(Player& player, bool snapToFull) {
    auto& context = player.getEntityContext();
    auto  fallFly = context.tryGetComponent<FallFlyTicksComponent>();
    if (!fallFly) {
        context.getRegistry().emplace<FallFlyTicksComponent>(context.mEntity);
        fallFly = context.tryGetComponent<FallFlyTicksComponent>();
        if (!fallFly) return;
    }
    int& ticks = fallFly->mValue;
    if (player.getStatusFlag(ActorFlags::Gliding)) {
        ticks = snapToFull ? std::max(ticks, FullGlideFallFlyTicks) : (ticks + 1);
    } else {
        ticks = 0;
    }
}

// The attributes the HUD draws: hearts, absorption, hunger, saturation and the experience bar.
std::array<Attribute const*, 6> hudAttributes() {
    return {
        &SharedAttributes::HEALTH(),
        &SharedAttributes::ABSORPTION(),
        &Player::HUNGER(),
        &Player::SATURATION(),
        &Player::LEVEL(),
        &Player::EXPERIENCE(),
    };
}

bool isHudAttribute(HashedString const& name) {
    auto const attributes = hudAttributes();
    return std::any_of(attributes.begin(), attributes.end(), [&](Attribute const* attribute) {
        return *attribute->mName == name;
    });
}

bool isValidAttributeInstance(AttributeInstance const* ptr) { return game::compat::isValidAttributeInstance(ptr); }

void updateAttributeValue(
    AttributeData const&          data,
    AttributeInstanceRef          instance,
    AttributeModificationContext& context
) {
    BaseAttributeMap::updateAttribute(data, instance, context);
}

// BaseAttributeMap::updateAttribute applies value changes via AttributeInstance::addBuff, whose
// HealthAttributeDelegate rejects decreases on the invulnerable spectator observer and reverts
// mCurrentValue. Write the target value directly before and after updateAttribute so modifiers,
// bounds, defaults, and attribute-modified notifications still follow the normal update path.
void applyHudAttribute(BaseAttributeMap& attributes, AttributeData const& data, AttributeInstanceRef instance) {
    if (!instance.mPtr) return;
    if (std::isfinite(data.mCurrentValue)) {
        instance.mPtr->mCurrentValue = data.mCurrentValue;
    }
    AttributeModificationContext context{};
    context.mAttributeMap = &attributes;
    updateAttributeValue(data, instance, context);
    auto const minValue = std::min<float>(instance.mPtr->mCurrentMinValue, instance.mPtr->mCurrentMaxValue);
    auto const maxValue = std::max<float>(instance.mPtr->mCurrentMinValue, instance.mPtr->mCurrentMaxValue);
    if (std::isfinite(data.mCurrentValue) && std::isfinite(minValue) && std::isfinite(maxValue)) {
        auto const clampedValue = std::clamp<float>(data.mCurrentValue, minValue, maxValue);
        if (instance.mPtr->mCurrentValue != clampedValue) {
            instance.mPtr->mCurrentValue = clampedValue;
            notifyAttributeModified(attributes, *instance.mPtr);
        }
    }
}

} // namespace detail

void WindowsReplayBackend::applyEntityMoves(std::span<core::format::EntityMoveSample const> moves) {
    bool const observerIsFree = !mIsPaused;
    bool const snapMovement   = mSeekTargetTick >= 0 && mSnapMovementDuringSeek;
    auto quantizeRotation     = [](float degrees) { return static_cast<schar>(std::floor(degrees * 256.0f / 360.0f)); };

    for (auto const& sample : moves) {
        ActorUniqueID const id{sample.actorUniqueId};
        if (!mRecordedEntityIds.contains(id) || !mReplayPlayer) continue;
        auto* actor = mReplayPlayer->getLevel().fetchEntity(id, false);
        if (!actor) continue;
        // The observer is the free camera; skip its recorded movement.
        if (observerIsFree && actor == mReplayPlayer) {
            continue;
        }

        Vec3 const position{sample.x, sample.y, sample.z};
        Vec2 const rotation{sample.pitch, sample.yaw};
        auto const previousPose = detail::replayRenderPose(*actor);
        auto const renderKey    = detail::replayEntityRenderKey(actor->getLevel(), id);
        auto const currentPose  = visuals::EntityRenderPose{
            detail::replayRenderPosition(position),
            sample.pitch,
            sample.yaw,
            sample.headYaw,
            sample.bodyYaw,
        };

        if (renderKey) {
            mEntityRenderKeys.insert_or_assign(id, *renderKey);
            visuals::queueReplayEntityPose(*renderKey, previousPose, currentPose);
        }

        if (detail::isActorRiding(*actor)) {
            detail::applyReplayRidingMovement(
                *actor,
                position,
                rotation,
                sample.headYaw,
                sample.bodyYaw,
                sample.onGround,
                snapMovement,
                mCurrentTick,
                mReplayWalkAnimations,
                mReplayHandBobTick,
                renderKey
            );
            continue;
        }

        std::shared_ptr<Packet> packet;
        if (actor->isPlayer()) {
            packet = MinecraftPackets::createPacket(MinecraftPacketIds::MovePlayer);
            if (packet) {
                auto& move          = static_cast<MovePlayerPacket&>(*packet);
                move.mPlayerID      = actor->getRuntimeID();
                move.mPos           = position;
                move.mRot           = rotation;
                move.mYHeadRot      = sample.headYaw;
                move.mResetPosition = PlayerPositionModeComponent::PositionMode::Teleport;
                detail::setMovePlayerTeleportData(move);
                move.mOnGround = sample.onGround;
            }
        } else {
            packet = MinecraftPackets::createPacket(MinecraftPacketIds::MoveAbsoluteActor);
            if (packet) {
                auto& move         = *static_cast<MoveActorAbsolutePacket&>(*packet).mMoveData;
                move.mRuntimeId    = actor->getRuntimeID();
                move.mHeader->mRaw = static_cast<uchar>((sample.onGround ? 1 : 0) | 2);
                move.mPos          = position;
                move.mRotX         = quantizeRotation(sample.pitch);
                move.mRotY         = quantizeRotation(sample.yaw);
                move.mRotYHead     = quantizeRotation(sample.headYaw);
                move.mRotYBody     = quantizeRotation(sample.bodyYaw);
            }
        }

        if (!dispatchEntityMovementPacket(packet)) return;

        detail::pinReplayEntityHeadRotation(*actor, sample.headYaw, sample.bodyYaw);
        if (snapMovement) {
            detail::cancelNativeMovementInterpolation(
                *actor,
                position,
                rotation,
                sample.headYaw,
                mReplayWalkAnimations
            );
            if (renderKey) visuals::removeReplayEntityWalkAnimation(*renderKey);
        } else {
            detail::applyReplayEntityMovement(
                *actor,
                position,
                previousPose,
                rotation,
                sample.headYaw,
                sample.onGround,
                mCurrentTick,
                mReplayWalkAnimations,
                mReplayHandBobTick,
                renderKey
            );
        }
    }
}

void WindowsReplayBackend::onLocalCameraOffset(ports::ReplayCameraOffsetEvent const& event) {
    std::optional<visuals::EntityRenderPose> view;
    if (event.hasView) {
        view = visuals::EntityRenderPose{
            {event.viewX, event.viewY, event.viewZ},
            event.viewPitch,
            event.viewYaw,
            event.viewYaw,
            event.viewYaw
        };
    }
    visuals::queueReplaySubjectCameraOffset({event.offsetX, event.offsetY, event.offsetZ}, event.fov, view);
}

void WindowsReplayBackend::onLocalViewSamples(std::span<ports::ReplayLocalViewSample const> samples) {
    if (isInSeekBulkCatchUp()) return;
    if (!mRecordedLocalPlayerId || !mReplayPlayer) return;
    auto* actor = mReplayPlayer->getLevel().fetchEntity(*mRecordedLocalPlayerId, false);
    // The observer is the free camera; its view is not the recording's.
    if (!actor || (!mIsPaused && actor == mReplayPlayer)) return;
    auto const renderKey = detail::replayEntityRenderKey(actor->getLevel(), *mRecordedLocalPlayerId);
    if (!renderKey) return;

    std::vector<visuals::LocalViewSample> visualSamples;
    visualSamples.reserve(samples.size());
    for (auto const& sample : samples) {
        visualSamples.push_back({sample.fraction, sample.pitch, sample.yaw});
    }
    visuals::queueReplayLocalViewSamples(*renderKey, std::move(visualSamples));
}

void WindowsReplayBackend::onMemorySound(ports::ReplayMemorySoundEvent const& event) {
    if (!shouldDispatchMemorySounds()) return;

    auto const compatCamera = resolveEffectiveCompatCamera();
    bool const isFirstPersonRecorderFollow =
        compatCamera.firstPersonFollow && compatCamera.followedSubject.has_value() && mRecordedLocalPlayerId.has_value()
        && resolveReplaySubjectId(*compatCamera.followedSubject) == mRecordedLocalPlayerId;
    float distanceToRecorder = -1.0f;
    if (!isFirstPersonRecorderFollow && !event.is3D) {
        std::optional<Vec3> recorderPos;
        auto const          sampleTime = mEngine ? mEngine->getCameraRenderSampleTime()
                                                 : (mSession ? mSession->getCameraRenderSampleTime() : std::nullopt);
        if (sampleTime) {
            if (auto const anchor = sampleNativeEntityAnchor(*sampleTime, "")) {
                recorderPos = Vec3{anchor->x, anchor->y, anchor->z};
            }
        }
        if (!recorderPos && mReplayPlayer && mRecordedLocalPlayerId) {
            if (auto* recordedActor = mReplayPlayer->getLevel().fetchEntity(*mRecordedLocalPlayerId, false)) {
                recorderPos = recordedActor->getPosition();
            }
        }
        std::optional<Vec3> cameraPos;
        if (auto const cam = editor::graphics::currentRendererCameraState()) {
            cameraPos = Vec3{cam->x, cam->y, cam->z};
        } else if (mReplayPlayer) {
            cameraPos = mReplayPlayer->getPosition();
        }
        if (recorderPos && cameraPos) {
            float const dx     = cameraPos->x - recorderPos->x;
            float const dy     = cameraPos->y - recorderPos->y;
            float const dz     = cameraPos->z - recorderPos->z;
            distanceToRecorder = std::sqrt(dx * dx + dy * dy + dz * dz);
        }
    }
    auto const effectiveVolume = core::replay::resolveMemorySoundEffectiveVolume(
        event.volume,
        isFirstPersonRecorderFollow,
        event.is3D,
        event.minDistance,
        event.maxDistance,
        distanceToRecorder
    );
    if (!effectiveVolume) return;

    if (!event.blob || event.blob->empty()) return;

    auto client = playback::game::clientInstance();
    if (!client) return;
    auto const soundEngine = client->getSoundEngine().get();
    if (!soundEngine) return;

    uint8_t const slot = mMemorySoundSlot;
    mMemorySoundSlot   = static_cast<uint8_t>((mMemorySoundSlot + 1) & 7);
    auto const alias   = std::format("playback_mem/{:016x}#{}", event.contentHash, slot);

    audio::MemorySoundReplayScope const replayScope;
    (void)audio::playMemorySound(
        *soundEngine,
        Core::Path(alias),
        reinterpret_cast<char const*>(event.blob->data()),
        static_cast<uint64_t>(event.blob->size()),
        event.is3D,
        event.minDistance,
        event.maxDistance,
        *effectiveVolume,
        event.pitch,
        event.useLegacyMaxDistance,
        event.isTTS
    );
}

void WindowsReplayBackend::onModData(ports::ReplayModRecordEvent const& event) {
    int64_t actorRuntimeId = event.actorRuntimeId;
    if (event.isLocalPlayer) {
        if (int64_t const liveRecordedPlayerId = getRecordedPlayerRuntimeId(); liveRecordedPlayerId != 0) {
            actorRuntimeId = liveRecordedPlayerId;
        }
    }
    uint32_t flags = PLAYBACK_RECORD_NONE;
    if (event.isBaseline) flags |= PLAYBACK_RECORD_BASELINE;
    if (event.catchUp || isInSeekBulkCatchUp()) flags |= PLAYBACK_RECORD_CATCH_UP;
    integration::ModDataRegistry::instance().deliverModRecord(
        event.channelName,
        event.kind,
        event.version,
        event.tick,
        actorRuntimeId,
        flags,
        event.payload
    );
}

bool WindowsReplayBackend::shouldDispatchMemorySounds() const noexcept {
    bool const isSeekPending = mBulkSeekActive || mSeekTargetTick >= 0 || (mEngine && mEngine->isSeekPending());
    bool const isContinuousExport =
        mEngine && mEngine->exportPhase() == core::replay::ReplayExportTimelinePhase::Continuous;
    return core::replay::shouldDispatchReplayMemorySounds(
        core::replay::MemorySoundDispatchState{
            .seekPending          = isSeekPending,
            .processingSnapshot   = mIsProcessingSnapshot,
            .paused               = mIsPaused,
            .continuousExport     = isContinuousExport,
            .dropNewPreviewSounds = audio::preview::shouldDropNewSounds()
        }
    );
}

void WindowsReplayBackend::setBulkSeekMode(bool active) {
    if (mBulkSeekActive == active) return;
    mBulkSeekActive = active;
    if (active) {
        mSeekBulkCatchUpDirty = true;
    } else if (mSeekBulkCatchUpDirty) {
        restoreAfterSeekBulkCatchUp(true);
    }
}

void WindowsReplayBackend::onTickAdvanced(int32_t currentTick, bool bulkSeek) {
    mCurrentTick = currentTick;
    if (bulkSeek || isInSeekBulkCatchUp()) {
        integration::setCompatReplayClock(mCurrentTick, false);
        mEnvironment.state().advanceRecordedTime();
        mSeekBulkCatchUpDirty = true;
        return;
    }

    // A tick a player did not move still has to settle that player's map bob; the last step would otherwise stick.
    if (mReplayPlayer) {
        auto& level = mReplayPlayer->getLevel();
        for (auto& [rawId, bobTick] : mReplayHandBobTick) {
            if (bobTick == mCurrentTick) continue;
            ActorUniqueID const id{rawId};
            if (!mRecordedEntityIds.contains(id)) continue;
            auto* actor = level.fetchEntity(id, false);
            if (!actor || actor == mReplayPlayer || !actor->isPlayer()) continue;
            detail::updateReplayHandBob(*actor, 0.0f);
            bobTick = mCurrentTick;
        }
        decayIdleAnimationsForTick(mCurrentTick);
        level.forEachPlayer([&](Player& player) {
            if (&player == mReplayPlayer) return true;
            if (!mRecordedEntityIds.contains(player.getOrCreateUniqueID())) return true;
            detail::updateReplayGlidingTicks(player, false);
            return true;
        });
    }
    visuals::commitReplayEntityPoses(static_cast<int64_t>(mCurrentTick));
    if (mReplayPlayer) {
        visuals::refreshReplayRidingAttachments(
            detail::collectEntityRenderTargets(mReplayPlayer->getLevel(), mEntityRenderKeys)
        );
    }
    integration::setCompatReplayClock(mCurrentTick, false);
    mEnvironment.state().advanceRecordedTime();
    enforceReplayWorldTime();
    updateReplaySubjectPosture(false);
}

bool WindowsReplayBackend::dispatchEntityMovementPacket(std::shared_ptr<Packet>& packet) {
    if (!mNetworkHandler) {
        mReplayFailed = true;
        return false;
    }
    if (!packet || !packet->mHandler) {
        if (isCrossVersionMode()) {
            recordDroppedEntities();
            return true;
        }
        mReplayFailed = true;
        return false;
    }
    mInjectingPacket.store(packet.get(), std::memory_order_release);
    detail::InjectionReset reset{mInjectingPacket};
    if (isCrossVersionMode()) {
        try {
            packet->mHandler->handle(mNetworkHandler->mServerGuid.get(), *mNetworkHandler, packet);
        } catch (...) {
            recordDroppedEntities();
        }
    } else {
        packet->mHandler->handle(mNetworkHandler->mServerGuid.get(), *mNetworkHandler, packet);
    }
    return true;
}

void WindowsReplayBackend::decayIdleAnimationsForTick(int tick) {
    if (!mReplayPlayer) return;
    detail::decayIdleReplayWalkAnimation(
        mReplayPlayer->getLevel(),
        mReplayPlayer,
        mRecordedEntityIds,
        mEntityRenderKeys,
        mReplayWalkAnimations,
        tick
    );
}

} // namespace playback::platform::windows::replay

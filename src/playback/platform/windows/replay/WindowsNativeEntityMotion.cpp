#include "playback/platform/windows/replay/WindowsNativeEntityView.h"

#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/editor/input/EditorInput.h"
#include "playback/platform/windows/game/compat/EntityCompat.h"
#include "playback/ports/PacketCodec.h"

#include "mc/client/network/LegacyClientNetworkHandler.h"
#include "mc/deps/core/math/Vec2.h"
#include "mc/deps/ecs/strict/StrictEntityContext.h"
#include "mc/deps/vanilla_components/OnGroundFlagComponent.h"
#include "mc/deps/vanilla_components/PlayerBobComponent.h"
#include "mc/deps/vanilla_components/StateVectorComponent.h"
#include "mc/entity/components/ActorHeadRotationComponent.h"
#include "mc/entity/components/ActorRotationComponent.h"
#include "mc/entity/components/DynamicRenderOffsetComponent.h"
#include "mc/entity/components/FallFlyTicksComponent.h"
#include "mc/entity/components/ItemInUseComponent.h"
#include "mc/entity/components/ItemInUseTicksDuringMovementComponent.h"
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
#include "mc/world/actor/BuiltInActorComponents.h"
#include "mc/world/level/Level.h"

#include <algorithm>
#include <cmath>
#include <type_traits>
#include <utility>

namespace playback::platform::windows::replay {
namespace {

std::optional<visuals::EntityRenderKey> motionRenderKey(Level const& level, ActorUniqueID id) {
    auto const context = level.fetchStrictEntity(id, false);
    auto const entity  = *context.mEntity;
    if (entity.isNull()) return std::nullopt;
    return visuals::EntityRenderKey{context.mRegistryId, entity.mRawId};
}

std::vector<visuals::EntityRenderTarget> renderTargets(Level& level, auto const& keys) {
    std::vector<visuals::EntityRenderTarget> targets;
    targets.reserve(keys.size());
    for (auto const& [id, key] : keys) targets.push_back({key, level.fetchEntity(id, false)});
    return targets;
}

visuals::EntityRenderPose motionPose(Actor const& actor) {
    auto const& context = actor.getEntityContext();
    auto const  pos     = actor.getPosition();
    auto const  rot     = actor.getRotation();
    float       head    = rot.y;
    float       body    = rot.y;
    if (auto value = context.tryGetComponent<ActorHeadRotationComponent>()) head = value->mYHeadRot;
    if (auto value = context.tryGetComponent<MobBodyRotationComponent>()) body = value->mYBodyRot;
    return {
        {pos.x, pos.y, pos.z},
        rot.x,
        rot.y,
        head,
        body
    };
}

std::shared_ptr<Packet> playerMove(Actor& actor, Vec3 const& pos, Vec2 const& rot, float head, bool grounded) {
    auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::MovePlayer);
    if (!packet) return {};
    auto& move          = static_cast<MovePlayerPacket&>(*packet);
    move.mPlayerID      = actor.getRuntimeID();
    move.mPos           = pos;
    move.mRot           = rot;
    move.mYHeadRot      = head;
    move.mResetPosition = PlayerPositionModeComponent::PositionMode::Teleport;
    move.mOnGround      = grounded;
    [](auto& value) {
        if constexpr (requires { value.mTeleportData; }) {
            using Data          = typename std::remove_cvref_t<decltype(*value.mTeleportData)>::value_type;
            value.mTeleportData = Data{0, -1};
        }
    }(move);
    return packet;
}

void pinMotion(Actor& actor, Vec3 const& pos, Vec3 const& prev, Vec2 const& rot, float head, float body, bool riding) {
    auto& context = actor.getEntityContext();
    actor.setYHeadRotations(head, head);
    if (auto yaw = context.tryGetComponent<MobBodyRotationComponent>()) {
        yaw->mYBodyRot  = body;
        yaw->mYBodyRotO = body;
    }
    actor.mBuiltInComponents->mActorRotationComponent->mRot     = rot;
    actor.mBuiltInComponents->mActorRotationComponent->mRotPrev = rot;
    if (auto rotation = context.tryGetComponent<RenderRotationComponent>()) rotation->mRot = rot;
    // The vehicle owns the passenger's position, including the seat offset.
    if (!riding) {
        auto& state     = *actor.mBuiltInComponents->mStateVectorComponent;
        state.mPos      = pos;
        state.mPosPrev  = prev;
        state.mPosDelta = pos - prev;
        if (auto position = context.tryGetComponent<RenderPositionComponent>()) position->mValue = pos;
        visuals::syncReplayEntityBoundingBox(actor, {pos.x, pos.y, pos.z});
    }
    if (auto interp = context.tryGetComponent<MovementInterpolatorComponent>()) {
        if (!riding) {
            *interp->mPos          = pos;
            interp->mPositionSteps = 0;
        }
        *interp->mRot          = rot;
        interp->mHeadYaw       = head;
        interp->mRotationSteps = 0;
        interp->mHeadYawSteps  = 0;
    }
}

bool advanceWalk(
    Actor&                                  actor,
    ReplayWalkAnimationState&               state,
    float                                   distance,
    int                                     tick,
    std::optional<visuals::EntityRenderKey> key
) {
    float const oldPos  = state.pos;
    state.speedOld      = state.speedNew;
    state.speedNew     += (std::min(distance * 4.0f, 1.0f) - state.speedNew) * 0.4f;
    state.pos          += state.speedNew;
    state.lastTick      = tick;
    bool const settled  = distance == 0 && state.speedOld < 1e-4f && state.speedNew < 1e-4f;
    if (settled) state.speedNew = state.speedOld = 0.0f;
    if (auto* walk = game::compat::walkAnimationComponent(actor)) {
        walk->mWalkAnimSpeedO = state.speedOld;
        walk->mWalkAnimSpeed  = state.speedNew;
        walk->mWalkAnimPos    = state.pos;
    }
    if (auto dist = actor.getEntityContext().tryGetComponent<WalkDistComponent>()) {
        dist->mPrevious  = dist->mCurrent;
        dist->mCurrent  += distance;
    }
    if (key) visuals::queueReplayEntityWalkAnimation(*key, state.speedOld, state.speedNew, oldPos, state.pos);
    return settled;
}

void handBob(Actor& actor, float speed) {
    auto& context = actor.getEntityContext();
    if (!context.hasComponent<PlayerBobComponent>()) context.getRegistry().emplace<PlayerBobComponent>(context.mEntity);
    if (auto bob = context.tryGetComponent<PlayerBobComponent>()) {
        float const target  = actor.getStatusFlag(ActorFlags::Swimming) ? 0.0f : std::min(0.1f, speed);
        bob->mBobPrev       = bob->mBob;
        bob->mBob          += (target - bob->mBob) * 0.08f;
    }
}

void glide(Actor& actor, bool spawn) {
    auto& context = actor.getEntityContext();
    if (!context.hasComponent<FallFlyTicksComponent>())
        context.getRegistry().emplace<FallFlyTicksComponent>(context.mEntity);
    if (auto fly = context.tryGetComponent<FallFlyTicksComponent>()) {
        int& ticks = fly->mValue;
        ticks      = actor.getStatusFlag(ActorFlags::Gliding) ? (spawn ? std::max(ticks, 10) : ticks + 1) : 0;
    }
}

} // namespace

std::optional<keyframe::CameraRenderState>
WindowsNativeEntityView::sampleEntityAnchor(core::replay::ReplaySampleTime const& time, int64_t actorId) const {
    EntityAnchorMeta meta;
    {
        std::lock_guard lock(mEntityAnchorMutex);
        auto const      it = mEntityAnchors.find(actorId);
        if (it == mEntityAnchors.end()) return std::nullopt;
        meta = it->second;
    }
    if (meta.renderKey) {
        if (auto pose = visuals::sampleReplayEntityPose(
                *meta.renderKey,
                time,
                meta.isRecorder,
                meta.isPlayer,
                meta.eyeHeight,
                meta.postureOffsetY
            )) {
            return keyframe::CameraRenderState{
                pose->position.x,
                pose->position.y,
                pose->position.z,
                pose->yaw,
                pose->pitch
            };
        }
    }
    // The game thread snapshots the live actor's eye position and rotation for off-thread camera evaluation.
    if (!std::isfinite(meta.fallbackX) || !std::isfinite(meta.fallbackY) || !std::isfinite(meta.fallbackZ)) return {};
    return keyframe::CameraRenderState{
        meta.fallbackX,
        meta.fallbackY,
        meta.fallbackZ,
        meta.fallbackYaw,
        meta.fallbackPitch
    };
}

std::unique_ptr<WindowsNativeEntityView::RenderPoseScope>
WindowsNativeEntityView::createReplayEntityRenderScope(core::replay::ReplaySampleTime const& sample) {
    struct Scope final : RenderPoseScope {
        std::unique_ptr<visuals::ScopedReplayEntityPose> pose;
    };
    auto pose = createTypedReplayEntityRenderScope(sample);
    if (!pose) return {};
    auto scope  = std::make_unique<Scope>();
    scope->pose = std::move(pose);
    return scope;
}

std::unique_ptr<visuals::ScopedReplayEntityPose>
WindowsNativeEntityView::createTypedReplayEntityRenderScope(core::replay::ReplaySampleTime const& sampleTime) {
    if (!sampleTime.isValid() || !mContext.sessionActive || !mContext.joined || !mContext.worldReady) return {};
    auto* player = mContext.refreshReplayPlayerAndDimension();
    if (!player) return {};
    return visuals::createReplayEntityRenderScope(renderTargets(player->getLevel(), mEntityRenderKeys), sampleTime);
}

bool WindowsNativeEntityView::dispatchEntityMovementPacket(std::shared_ptr<Packet>& packet) {
    if (!packet || !packet->mHandler) return false;
    LegacyClientNetworkHandler* handler;
    {
        std::lock_guard lock(mContext.stateMutex);
        handler = mContext.networkHandler;
    }
    if (!handler) return false;
    WindowsReplayContext::InjectionGuard guard{mContext, packet.get()};
    packet->mHandler->handle(handler->mServerGuid.get(), *handler, packet);
    return true;
}

void WindowsNativeEntityView::applyEntityMoves(std::span<core::format::EntityMoveSample const> moves) {
    auto* player = mContext.refreshReplayPlayerAndDimension();
    if (!player) return;
    auto& level    = player->getLevel();
    auto  quantize = [](float degrees) { return static_cast<schar>(std::floor(degrees * 256.0f / 360.0f)); };
    for (auto const& s : moves) {
        ActorUniqueID const id{s.actorUniqueId};
        if (!mRecordedEntityIds.contains(id)) continue;
        auto* actor = level.fetchEntity(id, false);
        if (!actor || (actor == player && !mContext.paused)) continue;
        Vec3 const pos{s.x, s.y, s.z};
        Vec2 const rot{s.pitch, s.yaw};
        auto const prev   = motionPose(*actor);
        auto const key    = motionRenderKey(level, id);
        bool const riding = game::compat::isActorRiding(*actor);
        if (!riding) {
            std::shared_ptr<Packet> packet;
            if (actor->isPlayer()) {
                packet = playerMove(*actor, pos, rot, s.headYaw, s.onGround);
            } else {
                packet = MinecraftPackets::createPacket(MinecraftPacketIds::MoveAbsoluteActor);
                if (!packet) return;
                auto& move         = *static_cast<MoveActorAbsolutePacket&>(*packet).mMoveData;
                move.mRuntimeId    = actor->getRuntimeID();
                move.mHeader->mRaw = static_cast<uchar>((s.onGround ? 1 : 0) | 2);
                move.mPos          = pos;
                move.mRotX         = quantize(s.pitch);
                move.mRotY         = quantize(s.yaw);
                move.mRotYHead     = quantize(s.headYaw);
                move.mRotYBody     = quantize(s.bodyYaw);
            }
            if (!dispatchEntityMovementPacket(packet)) return;
        }
        if (key) {
            mEntityRenderKeys.insert_or_assign(id, *key);
            visuals::queueReplayEntityPose(
                *key,
                prev,
                {
                    {s.x, s.y, s.z},
                    s.pitch,
                    s.yaw,
                    s.headYaw,
                    s.bodyYaw
            }
            );
        }
        Vec3 const old{prev.position.x, prev.position.y, prev.position.z};
        pinMotion(*actor, pos, old, rot, s.headYaw, s.bodyYaw, riding);
        auto& context = actor->getEntityContext();
        if (!s.onGround) context.removeComponent<OnGroundFlagComponent>();
        else if (!context.hasComponent<OnGroundFlagComponent>())
            context.getRegistry().emplace<OnGroundFlagComponent>(context.mEntity);
        float const distance = riding ? 0.0f : std::hypot(pos.x - old.x, pos.z - old.z);
        advanceWalk(*actor, mReplayWalkAnimations[s.actorUniqueId], distance, mCurrentTick, key);
        if (actor->isPlayer()) {
            handBob(*actor, distance);
            mReplayHandBobTick[s.actorUniqueId] = mCurrentTick;
        }
    }
}

void WindowsNativeEntityView::applyLocalViewSamples(std::span<ports::ReplayLocalViewSample const> samples) {
    std::optional<ActorUniqueID> id;
    {
        std::lock_guard lock(mContext.stateMutex);
        id = mContext.recordedLocalPlayerId;
    }
    if (!id) return;
    auto* player = mContext.refreshReplayPlayerAndDimension();
    if (!player) return;
    auto* actor = player->getLevel().fetchEntity(*id, false);
    if (!actor || (actor == player && !mContext.paused)) return;
    auto const key = motionRenderKey(actor->getLevel(), *id);
    if (!key) return;
    std::vector<visuals::LocalViewSample> views;
    views.reserve(samples.size());
    for (auto const& s : samples) views.push_back({s.fraction, s.pitch, s.yaw});
    visuals::queueReplayLocalViewSamples(*key, std::move(views));
}

void WindowsNativeEntityView::holdItemUseBetweenTicks() {
    auto* level = mContext.replayLevel();
    if (!level) return;
    for (auto id : mRecordedPlayerIds) {
        auto* actor = level->fetchEntity(id, false);
        if (!actor || !actor->isPlayer()) continue;
        auto use = actor->getEntityContext().tryGetComponent<ItemInUseComponent>();
        if (!use) {
            mHeldItemUse.erase(id);
            continue;
        }
        int&        duration = use->mDuration;
        void const* item     = use->mItem.get().get();
        auto [it, inserted]  = mHeldItemUse.try_emplace(id, HeldItemUse{item, duration});
        if (!inserted && it->second.item == item) duration = std::max(duration, it->second.duration);
        it->second = {item, duration};
    }
}

void WindowsNativeEntityView::decayIdleAnimationsForTick(int tick) {
    auto* player = mContext.refreshReplayPlayerAndDimension();
    if (!player) return;
    auto& level = player->getLevel();
    for (auto it = mReplayWalkAnimations.begin(); it != mReplayWalkAnimations.end();) {
        auto current = it++;
        if (current->second.lastTick == tick) continue;
        ActorUniqueID const id{current->first};
        auto*               actor = level.fetchEntity(id, false);
        if (!mRecordedEntityIds.contains(id) || !actor || actor == player) {
            mReplayWalkAnimations.erase(current);
            continue;
        }
        if (advanceWalk(*actor, current->second, 0.0f, tick, motionRenderKey(level, id)))
            mReplayWalkAnimations.erase(current);
    }
    mHeldItemUse.clear();
    for (auto id : mRecordedPlayerIds) {
        auto* actor = level.fetchEntity(id, false);
        if (!actor || actor == player || !actor->isPlayer()) continue;
        auto bob = mReplayHandBobTick.find(id.rawID);
        if (bob != mReplayHandBobTick.end() && bob->second != tick) {
            handBob(*actor, 0.0f);
            bob->second = tick;
        }
        glide(*actor, false);
        auto& context = actor->getEntityContext();
        if (auto use = context.tryGetComponent<ItemInUseComponent>()) {
            int& duration = use->mDuration;
            if (duration > 1 && context.hasComponent<ItemInUseTicksDuringMovementComponent>()) --duration;
            mHeldItemUse[id] = {use->mItem.get().get(), duration};
        }
    }
    visuals::commitReplayEntityPoses(tick);
    visuals::refreshReplayRidingAttachments(renderTargets(level, mEntityRenderKeys));
    refreshReplayPlayerRoster();
    refreshReplayEntityList();
}

void WindowsNativeEntityView::beforePreviewTickAdvance(int nextTick) {
    // Finish the tick whose moves are queued before assigning the incoming tick to new moves.
    if (nextTick != mCurrentTick) decayIdleAnimationsForTick(mCurrentTick);
    mCurrentTick = nextTick;
    if (!mContext.sessionActive || !mContext.joined || !mContext.worldReady || mContext.dimensionTransitionPending
        || mContext.exportTimelineActive || mContext.cleanupPending || editor::input::isGameInputCaptured())
        return;
    auto const state = mContext.snapshotObserverRenderState();
    if (state.followViewActive || state.parkPending || state.waitingForScreenClose || !state.evaluatedCamera) return;
    auto const& pose = *state.evaluatedCamera;
    if (!std::isfinite(pose.x) || !std::isfinite(pose.y) || !std::isfinite(pose.z) || !std::isfinite(pose.pitch)
        || !std::isfinite(pose.yaw))
        return;
    auto* player = mContext.refreshReplayPlayerAndDimension();
    if (!player) return;
    Vec3 const pos{pose.x, pose.y, pose.z};
    Vec2 const rot{pose.pitch, pose.yaw};
    auto       packet = playerMove(*player, pos, rot, pose.yaw, false);
    if (!dispatchEntityMovementPacket(packet)) return;
    pinMotion(*player, pos, pos, rot, pose.yaw, pose.yaw, false);
    auto& context = player->getEntityContext();
    context.removeComponent<MovementWasCorrectedComponent>();
    if (auto offset = context.tryGetComponent<DynamicRenderOffsetComponent>()) {
        offset->mCurrentOffset      = Vec3{};
        offset->mNormalizedOffset   = Vec3{};
        offset->mPreviousOffset     = Vec3{};
        offset->mCurrentPosDelta    = Vec3{};
        offset->mInterpolationSpeed = 0.0f;
    }
}

void WindowsNativeEntityView::updateEntityComponents(int64_t actorId, uint16_t packetId, std::string_view payload) {
    ActorUniqueID const id{actorId};
    auto const          type = static_cast<MinecraftPacketIds>(packetId);
    if (type == MinecraftPacketIds::RemoveActor) {
        mRecordedEntityIds.erase(id);
        mRecordedPlayerIds.erase(id);
        mHeldItemUse.erase(id);
        mReplayHandBobTick.erase(actorId);
        mReplayWalkAnimations.erase(actorId);
        if (auto node = mEntityRenderKeys.extract(id)) {
            visuals::removeReplayEntityPose(node.mapped());
            if (visuals::isReplaySubject(node.mapped())) visuals::setReplaySubject(std::nullopt);
        }
        markReplayPlayerAbsent(id);
        {
            std::lock_guard lock(mContext.stateMutex);
            if (mContext.recordedLocalPlayerId == id) mContext.recordedLocalPlayerId.reset();
        }
        std::lock_guard lock(mEntityAnchorMutex);
        mEntityAnchors.erase(actorId);
        if (mRecorderAnchorId == actorId) mRecorderAnchorId.reset();
        return;
    }
    if (type != MinecraftPacketIds::AddActor && type != MinecraftPacketIds::AddItemActor
        && type != MinecraftPacketIds::AddPainting && type != MinecraftPacketIds::AddPlayer)
        return;
    mRecordedEntityIds.insert(id);
    if (type == MinecraftPacketIds::AddPlayer) {
        mRecordedPlayerIds.insert(id);
        auto header   = ports::packetCodec().parseAddPlayerHeader(payload);
        bool recorder = actorId == core::protocol::kRecordedPlayerUniqueId
                     || (header && header->runtimeId == core::protocol::kRecordedPlayerRuntimeId);
        {
            std::lock_guard lock(mContext.stateMutex);
            if (recorder) mContext.recordedLocalPlayerId = id;
            else recorder = mContext.recordedLocalPlayerId == id;
        }
        if (header && core::protocol::isNonZeroUuid(header->uuid)) {
            rememberReplayPlayer(core::protocol::formatUuidString(header->uuid), std::move(header->name), id, recorder);
        }
    }
    auto* level = mContext.replayLevel();
    auto* actor = level ? level->fetchEntity(id, false) : nullptr;
    if (!actor) return;
    if (actor->isPlayer()) {
        if (actor->getStatusFlag(ActorFlags::Gliding)) glide(*actor, true);
    } else {
        auto& context = actor->getEntityContext();
        if (auto pos = context.tryGetComponent<RenderPositionComponent>()) pos->mValue = actor->getPosition();
        if (auto rot = context.tryGetComponent<RenderRotationComponent>()) rot->mRot = actor->getRotation();
    }
    if (auto key = motionRenderKey(*level, id)) {
        auto const pose = motionPose(*actor);
        mEntityRenderKeys.insert_or_assign(id, *key);
        visuals::queueReplayEntityPose(*key, pose, pose);
    }
}

} // namespace playback::platform::windows::replay

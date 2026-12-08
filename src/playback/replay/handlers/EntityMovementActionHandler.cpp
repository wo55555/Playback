#include "playback/replay/ReplaySession.h"

#include "playback/replay/ReplaySessionInternal.h"

#include "mc/client/network/LegacyClientNetworkHandler.h"
#include "mc/network/IPacketHandlerDispatcher.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/packet/MoveActorAbsolutePacket.h"
#include "mc/world/level/Level.h"

#include <atomic>
#include <cmath>
#include <memory>
#include <span>

namespace playback::replay {
using namespace detail;

void ReplaySession::onMoveEntities(std::span<core::format::EntityMoveSample const> samples) {
    auto dispatchMovementPacket = [this](std::shared_ptr<Packet>& packet) {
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
        InjectionReset reset{mInjectingPacket};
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
    };

    bool const observerIsFree = !mIsPaused;
    if (isInSeekBulkCatchUp()) {
        for (auto const& sample : samples) {
            ActorUniqueID const id{sample.actorUniqueId};
            if (!mRecordedEntityIds.contains(id) || !mReplayPlayer) continue;
            mDeferredSeekMoves.recordMove(sample);
            mSeekBulkCatchUpDirty = true;
        }
        return;
    }

    bool const snapMovement = mSeekTargetTick >= 0 && mSnapMovementDuringSeek;
    auto quantizeRotation   = [](float degrees) { return static_cast<schar>(std::floor(degrees * 256.0f / 360.0f)); };

    for (auto const& sample : samples) {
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
        auto const previousPose = replayRenderPose(*actor);
        auto const renderKey    = replayEntityRenderKey(actor->getLevel(), id);
        auto const currentPose  = visuals::EntityRenderPose{
            replayRenderPosition(position),
            sample.pitch,
            sample.yaw,
            sample.headYaw,
            sample.bodyYaw,
        };

        if (renderKey) {
            mEntityRenderKeys.insert_or_assign(id, *renderKey);
            visuals::queueReplayEntityPose(*renderKey, previousPose, currentPose);
        }

        if (isActorRiding(*actor)) {
            applyReplayRidingMovement(
                *actor,
                position,
                rotation,
                sample.headYaw,
                sample.bodyYaw,
                sample.onGround,
                snapMovement,
                mCurrentTick,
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
                setMovePlayerTeleportData(move);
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

        if (!dispatchMovementPacket(packet)) return;

        pinReplayEntityHeadRotation(*actor, sample.headYaw, sample.bodyYaw);
        if (snapMovement) {
            cancelNativeMovementInterpolation(*actor, position, rotation, sample.headYaw);
            if (renderKey) visuals::removeReplayEntityWalkAnimation(*renderKey);
        } else {
            applyReplayEntityMovement(
                *actor,
                position,
                previousPose,
                rotation,
                sample.headYaw,
                sample.onGround,
                mCurrentTick,
                renderKey
            );
        }
    }
}

} // namespace playback::replay

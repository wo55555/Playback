#include "ReplayActionHandlers.h"

#include "playback/replay/ReplaySessionInternal.h"

#include "mc/client/network/LegacyClientNetworkHandler.h"
#include "mc/network/IPacketHandlerDispatcher.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/packet/MoveActorAbsolutePacket.h"
#include "mc/world/level/Level.h"

#include <atomic>
#include <cmath>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string_view>

namespace playback::replay {
using namespace detail;

namespace {

float decodeRotationByte(uchar value) { return static_cast<float>(static_cast<schar>(value)) * (360.0f / 256.0f); }

} // namespace

class ReplaySessionActionAccess::MoveEntitiesActionHandler final : public ReplaySessionActionHandler {
public:
    [[nodiscard]] std::string_view name() const noexcept override { return action::ActionNames::MoveEntities; }

    void handleSession(ReplaySession& session, core::format::ByteBuffer& data) override {
        auto dispatchMovementPacket = [&session](std::shared_ptr<Packet>& packet) {
            if (!session.mNetworkHandler) {
                session.mReplayFailed = true;
                return false;
            }
            if (!packet || !packet->mHandler) {
                if (session.isCrossVersionMode()) {
                    session.recordDroppedEntities();
                    return true;
                }
                session.mReplayFailed = true;
                return false;
            }
            session.mInjectingPacket.store(packet.get(), std::memory_order_release);
            InjectionReset reset{session.mInjectingPacket};
            if (session.isCrossVersionMode()) {
                try {
                    packet->mHandler
                        ->handle(session.mNetworkHandler->mServerGuid.get(), *session.mNetworkHandler, packet);
                } catch (...) {
                    session.recordDroppedEntities();
                }
            } else {
                packet->mHandler->handle(session.mNetworkHandler->mServerGuid.get(), *session.mNetworkHandler, packet);
            }
            return true;
        };

        bool const observerIsFree = !session.mIsPaused;
        bool const bulkCatchUp    = session.isInSeekBulkCatchUp();

        auto const markerOrCount = data.getVarInt().value();
        if (markerOrCount == 0) {
            auto const count = data.getVarInt().value();
            if (count < 0) throw std::runtime_error("Entity movement count cannot be negative");

            if (bulkCatchUp) {
                for (int index = 0; index < count; ++index) {
                    ActorUniqueID const id{data.getVarInt64().value()};
                    Vec3 const  position{data.getFloat().value(), data.getFloat().value(), data.getFloat().value()};
                    Vec2 const  rotation{data.getFloat().value(), data.getFloat().value()};
                    float const headYaw  = data.getFloat().value();
                    float const bodyYaw  = data.getFloat().value();
                    bool const  onGround = data.getBool().value();
                    if (!session.mRecordedEntityIds.contains(id) || !session.mReplayPlayer) continue;
                    session.mDeferredSeekMoves.recordMove(
                        core::format::EntityMoveSample{
                            .actorUniqueId = id.rawID,
                            .x             = position.x,
                            .y             = position.y,
                            .z             = position.z,
                            .pitch         = rotation.x,
                            .yaw           = rotation.y,
                            .headYaw       = headYaw,
                            .bodyYaw       = bodyYaw,
                            .onGround      = onGround,
                        }
                    );
                    session.mSeekBulkCatchUpDirty = true;
                }
                return;
            }

            bool const snapMovement = session.mSeekTargetTick >= 0 && session.mSnapMovementDuringSeek;
            for (int index = 0; index < count; ++index) {
                ActorUniqueID const id{data.getVarInt64().value()};
                Vec3 const          position{data.getFloat().value(), data.getFloat().value(), data.getFloat().value()};
                Vec2 const          rotation{data.getFloat().value(), data.getFloat().value()};
                float const         headYaw  = data.getFloat().value();
                float const         bodyYaw  = data.getFloat().value();
                bool const          onGround = data.getBool().value();

                if (!session.mRecordedEntityIds.contains(id) || !session.mReplayPlayer) continue;
                auto* actor = session.mReplayPlayer->getLevel().fetchEntity(id, false);
                if (!actor) continue;
                // The observer is the free camera; skip its recorded movement.
                if (observerIsFree && actor == session.mReplayPlayer) {
                    continue;
                }

                auto const previousPose = replayRenderPose(*actor);
                auto const renderKey    = replayEntityRenderKey(actor->getLevel(), id);
                auto const currentPose  = visuals::EntityRenderPose{
                    replayRenderPosition(position),
                    rotation.x,
                    rotation.y,
                    headYaw,
                    bodyYaw,
                };

                if (renderKey) {
                    session.mEntityRenderKeys.insert_or_assign(id, *renderKey);
                    visuals::queueReplayEntityPose(*renderKey, previousPose, currentPose);
                }

                if (isActorRiding(*actor)) {
                    applyReplayRidingMovement(
                        *actor,
                        position,
                        rotation,
                        headYaw,
                        bodyYaw,
                        onGround,
                        snapMovement,
                        session.mCurrentTick,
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
                        move.mYHeadRot      = headYaw;
                        move.mResetPosition = PlayerPositionModeComponent::PositionMode::Teleport;
                        setMovePlayerTeleportData(move);
                        move.mOnGround = onGround;
                    }
                } else {
                    auto quantizeRotation = [](float degrees) {
                        return static_cast<schar>(std::floor(degrees * 256.0f / 360.0f));
                    };

                    packet = MinecraftPackets::createPacket(MinecraftPacketIds::MoveAbsoluteActor);
                    if (packet) {
                        auto& move         = *static_cast<MoveActorAbsolutePacket&>(*packet).mMoveData;
                        move.mRuntimeId    = actor->getRuntimeID();
                        move.mHeader->mRaw = static_cast<uchar>((onGround ? 1 : 0) | 2);
                        move.mPos          = position;
                        move.mRotX         = quantizeRotation(rotation.x);
                        move.mRotY         = quantizeRotation(rotation.y);
                        move.mRotYHead     = quantizeRotation(headYaw);
                        move.mRotYBody     = quantizeRotation(bodyYaw);
                    }
                }

                if (!dispatchMovementPacket(packet)) return;

                pinReplayEntityHeadRotation(*actor, headYaw, bodyYaw);
                if (snapMovement) {
                    cancelNativeMovementInterpolation(*actor, position, rotation, headYaw);
                    if (renderKey) visuals::removeReplayEntityWalkAnimation(*renderKey);
                } else {
                    applyReplayEntityMovement(
                        *actor,
                        position,
                        previousPose,
                        rotation,
                        headYaw,
                        onGround,
                        session.mCurrentTick,
                        renderKey
                    );
                }
            }
            return;
        }

        auto const count = markerOrCount;
        if (count < 0) throw std::runtime_error("Entity movement count cannot be negative");

        if (bulkCatchUp) {
            for (int index = 0; index < count; ++index) {
                ActorUniqueID const id{data.getVarInt64().value()};
                bool const          isPlayer = data.getBool().value();
                auto const          x        = data.getFloat().value();
                auto const          y        = data.getFloat().value();
                auto const          z        = data.getFloat().value();
                Vec3 const          targetPosition{x, y, z};
                if (isPlayer) {
                    auto const pitch    = data.getFloat().value();
                    auto const yaw      = data.getFloat().value();
                    auto const headYaw  = data.getFloat().value();
                    bool const onGround = data.getBool().value();
                    if (!session.mRecordedEntityIds.contains(id) || !session.mReplayPlayer) continue;
                    session.mDeferredSeekMoves.recordMove(
                        core::format::EntityMoveSample{
                            .actorUniqueId = id.rawID,
                            .x             = targetPosition.x,
                            .y             = targetPosition.y,
                            .z             = targetPosition.z,
                            .pitch         = pitch,
                            .yaw           = yaw,
                            .headYaw       = headYaw,
                            .bodyYaw       = yaw,
                            .onGround      = onGround,
                            .isPlayer      = true,
                        }
                    );
                    session.mSeekBulkCatchUpDirty = true;
                } else {
                    auto const header   = data.getByte().value();
                    auto const rotX     = data.getByte().value();
                    auto const rotY     = data.getByte().value();
                    auto const headRotY = data.getByte().value();
                    auto const bodyRotY = data.getByte().value();
                    bool const onGround = (header & 1) != 0;
                    if (!session.mRecordedEntityIds.contains(id) || !session.mReplayPlayer) continue;
                    session.mDeferredSeekMoves.recordMove(
                        core::format::EntityMoveSample{
                            .actorUniqueId = id.rawID,
                            .x             = targetPosition.x,
                            .y             = targetPosition.y,
                            .z             = targetPosition.z,
                            .pitch         = decodeRotationByte(rotX),
                            .yaw           = decodeRotationByte(rotY),
                            .headYaw       = decodeRotationByte(headRotY),
                            .bodyYaw       = decodeRotationByte(bodyRotY),
                            .onGround      = onGround,
                            .isPlayer      = false,
                        }
                    );
                    session.mSeekBulkCatchUpDirty = true;
                }
            }
            return;
        }

        bool const snapMovement = session.mSeekTargetTick >= 0 && session.mSnapMovementDuringSeek;
        for (int index = 0; index < count; ++index) {
            ActorUniqueID const id{data.getVarInt64().value()};
            bool const          isPlayer = data.getBool().value();
            auto const          x        = data.getFloat().value();
            auto const          y        = data.getFloat().value();
            auto const          z        = data.getFloat().value();

            Vec3 const                              targetPosition{x, y, z};
            visuals::EntityRenderPose               previousPose{};
            visuals::EntityRenderPose               currentPose{};
            std::optional<visuals::EntityRenderKey> renderKey;
            std::shared_ptr<Packet>                 packet;
            Actor*                                  actor{};
            bool                                    onGround = false;
            if (isPlayer) {
                auto const pitch   = data.getFloat().value();
                auto const yaw     = data.getFloat().value();
                auto const headYaw = data.getFloat().value();
                onGround           = data.getBool().value();

                if (!session.mRecordedEntityIds.contains(id) || !session.mReplayPlayer) continue;
                actor = session.mReplayPlayer->getLevel().fetchEntity(id, false);
                if (!actor || !actor->isPlayer()) continue;
                // The observer is the free camera; skip its recorded movement.
                if (observerIsFree && actor == session.mReplayPlayer) {
                    continue;
                }

                previousPose = replayRenderPose(*actor);
                renderKey    = replayEntityRenderKey(actor->getLevel(), id);
                Vec2 const rotation{pitch, yaw};
                currentPose = {
                    replayRenderPosition(targetPosition),
                    pitch,
                    yaw,
                    headYaw,
                    yaw,
                };

                if (!isActorRiding(*actor)) {
                    packet = MinecraftPackets::createPacket(MinecraftPacketIds::MovePlayer);
                    if (!packet) {
                        session.mReplayFailed = true;
                        return;
                    }
                    auto& move          = static_cast<MovePlayerPacket&>(*packet);
                    move.mPlayerID      = actor->getRuntimeID();
                    move.mPos           = targetPosition;
                    move.mRot           = rotation;
                    move.mYHeadRot      = headYaw;
                    move.mResetPosition = PlayerPositionModeComponent::PositionMode::Teleport;
                    setMovePlayerTeleportData(move);
                    move.mOnGround = onGround;
                }
            } else {
                auto const header   = data.getByte().value();
                auto const rotX     = data.getByte().value();
                auto const rotY     = data.getByte().value();
                auto const headRotY = data.getByte().value();
                auto const bodyRotY = data.getByte().value();
                onGround            = (header & 1) != 0;

                if (!session.mRecordedEntityIds.contains(id) || !session.mReplayPlayer) continue;
                actor = session.mReplayPlayer->getLevel().fetchEntity(id, false);
                if (!actor || actor->isPlayer()) continue;

                previousPose = replayRenderPose(*actor);
                renderKey    = replayEntityRenderKey(actor->getLevel(), id);
                Vec2 const rotation{decodeRotationByte(rotX), decodeRotationByte(rotY)};
                currentPose = {
                    replayRenderPosition(targetPosition),
                    rotation.x,
                    rotation.y,
                    decodeRotationByte(headRotY),
                    decodeRotationByte(bodyRotY),
                };

                if (!isActorRiding(*actor)) {
                    packet = MinecraftPackets::createPacket(MinecraftPacketIds::MoveAbsoluteActor);
                    if (!packet) {
                        session.mReplayFailed = true;
                        return;
                    }
                    auto& move         = *static_cast<MoveActorAbsolutePacket&>(*packet).mMoveData;
                    move.mRuntimeId    = actor->getRuntimeID();
                    move.mHeader->mRaw = static_cast<uchar>(header | 2);
                    move.mPos          = targetPosition;
                    move.mRotX         = static_cast<schar>(rotX);
                    move.mRotY         = static_cast<schar>(rotY);
                    move.mRotYHead     = static_cast<schar>(headRotY);
                    move.mRotYBody     = static_cast<schar>(bodyRotY);
                }
            }

            if (actor && isActorRiding(*actor)) {
                if (renderKey) {
                    session.mEntityRenderKeys.insert_or_assign(id, *renderKey);
                    visuals::queueReplayEntityPose(*renderKey, previousPose, currentPose);
                }
                applyReplayRidingMovement(
                    *actor,
                    targetPosition,
                    Vec2{currentPose.pitch, currentPose.yaw},
                    currentPose.headYaw,
                    currentPose.bodyYaw,
                    onGround,
                    snapMovement,
                    session.mCurrentTick,
                    renderKey
                );
                continue;
            }

            if (!dispatchMovementPacket(packet)) return;
            if (renderKey) {
                session.mEntityRenderKeys.insert_or_assign(id, *renderKey);
                visuals::queueReplayEntityPose(*renderKey, previousPose, currentPose);
            }
            if (actor) {
                Vec2 const rotation{currentPose.pitch, currentPose.yaw};
                pinReplayEntityHeadRotation(*actor, currentPose.headYaw, currentPose.bodyYaw);
                if (snapMovement) {
                    cancelNativeMovementInterpolation(*actor, targetPosition, rotation, currentPose.headYaw);
                    if (renderKey) visuals::removeReplayEntityWalkAnimation(*renderKey);
                } else {
                    applyReplayEntityMovement(
                        *actor,
                        targetPosition,
                        previousPose,
                        rotation,
                        currentPose.headYaw,
                        onGround,
                        session.mCurrentTick,
                        renderKey
                    );
                }
            }
        }
    }
};

void registerEntityMovementActionHandlers(action::ActionHandlerRegistry& registry) {
    (void)registry.registerHandler(std::make_unique<ReplaySessionActionAccess::MoveEntitiesActionHandler>());
}

} // namespace playback::replay

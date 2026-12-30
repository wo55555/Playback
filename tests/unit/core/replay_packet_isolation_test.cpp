#include "playback/core/model/PacketIds.h"
#include "playback/core/protocol/PacketLifecycle.h"
#include "playback/game/caps/WorldTypes.h"

#include "testing/test_framework.h"

namespace playback::core::protocol {
namespace {

ReplayPacketIsolationContext joinedReplay() {
    ReplayPacketIsolationContext context;
    context.replayActive = true;
    context.worldJoined  = true;
    return context;
}

TEST(ReplayPacketIsolationTest, DropsRecordedWorldPacketsAfterJoin) {
    auto context                        = joinedReplay();
    context.dropLocalServerWorldPackets = true;
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::FullChunkData), ReplayPacketIsolation::Drop);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::SubChunkPacket), ReplayPacketIsolation::Drop);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::SetTime), ReplayPacketIsolation::Drop);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::AddActor), ReplayPacketIsolation::Drop);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::AddItemActor), ReplayPacketIsolation::Drop);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::AddPlayer), ReplayPacketIsolation::Drop);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::RemoveActor), ReplayPacketIsolation::Drop);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::MoveAbsoluteActor), ReplayPacketIsolation::Drop);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::MoveDeltaActor), ReplayPacketIsolation::Drop);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::SetActorData), ReplayPacketIsolation::Drop);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::SetActorMotion), ReplayPacketIsolation::Drop);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::LevelEvent), ReplayPacketIsolation::Drop);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::GameRulesChanged), ReplayPacketIsolation::Drop);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::MovePlayer), ReplayPacketIsolation::Drop);
    EXPECT_EQ(
        decideReplayPacketIsolation(context, PacketIds::CorrectPlayerMovePredictionPacket),
        ReplayPacketIsolation::Drop
    );
}

TEST(ReplayPacketIsolationTest, ForwardsContainerCloseAcksAndInjectedClosesOnly) {
    auto context                        = joinedReplay();
    context.dropLocalServerWorldPackets = true;
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::ContainerClose), ReplayPacketIsolation::Drop);
    context.containerCloseIsAck = true;
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::ContainerClose), ReplayPacketIsolation::Forward);
    context.containerCloseIsAck = false;
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::ContainerClose), ReplayPacketIsolation::Drop);
    context.injected = true;
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::ContainerClose), ReplayPacketIsolation::Forward);
}

TEST(ReplayPacketIsolationTest, ForwardsPacketsTheReplayDoesNotReplace) {
    auto context                        = joinedReplay();
    context.dropLocalServerWorldPackets = true;
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::StartGame), ReplayPacketIsolation::Forward);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::UpdateBlock), ReplayPacketIsolation::Forward);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::ItemRegistryPacket), ReplayPacketIsolation::Forward);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::SubChunkRequestPacket), ReplayPacketIsolation::Forward);
}

TEST(ReplayPacketIsolationTest, ForwardsEverythingWhileReplayIsInactive) {
    ReplayPacketIsolationContext context;
    context.dropLocalServerWorldPackets = true;
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::MovePlayer), ReplayPacketIsolation::Forward);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::FullChunkData), ReplayPacketIsolation::Forward);
    EXPECT_EQ(
        decideReplayPacketIsolation(context, PacketIds::CorrectPlayerMovePredictionPacket),
        ReplayPacketIsolation::Forward
    );
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::CustomRuntimePacket), ReplayPacketIsolation::Forward);
}

TEST(ReplayPacketIsolationTest, ForwardsInjectedPackets) {
    auto context                        = joinedReplay();
    context.injected                    = true;
    context.dropLocalServerWorldPackets = true;
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::MovePlayer), ReplayPacketIsolation::Forward);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::FullChunkData), ReplayPacketIsolation::Forward);
    EXPECT_EQ(
        decideReplayPacketIsolation(context, PacketIds::CorrectPlayerMovePredictionPacket),
        ReplayPacketIsolation::Forward
    );
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::CustomRuntimePacket), ReplayPacketIsolation::Forward);
}

TEST(ReplayPacketIsolationTest, KeepsMovePlayerUntilTheReplayWorldHasJoined) {
    ReplayPacketIsolationContext context;
    context.replayActive                = true;
    context.dropLocalServerWorldPackets = true;
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::MovePlayer), ReplayPacketIsolation::Forward);
    EXPECT_EQ(
        decideReplayPacketIsolation(context, PacketIds::CorrectPlayerMovePredictionPacket),
        ReplayPacketIsolation::Drop
    );
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::FullChunkData), ReplayPacketIsolation::Drop);
}

TEST(ReplayPacketIsolationTest, ForwardsMovePlayerDuringADimensionTransition) {
    auto context                        = joinedReplay();
    context.dimensionTransitionPending  = true;
    context.dropLocalServerWorldPackets = true;
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::MovePlayer), ReplayPacketIsolation::Forward);
    EXPECT_EQ(
        decideReplayPacketIsolation(context, PacketIds::CorrectPlayerMovePredictionPacket),
        ReplayPacketIsolation::Drop
    );
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::SetTime), ReplayPacketIsolation::Drop);
}

TEST(ReplayPacketIsolationTest, SkipsMovementFilteringWhenDisabled) {
    auto context                          = joinedReplay();
    context.filterMovementPackets         = false;
    context.recordedItemRegistryAvailable = true;
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::MovePlayer), ReplayPacketIsolation::Forward);
    EXPECT_EQ(
        decideReplayPacketIsolation(context, PacketIds::CorrectPlayerMovePredictionPacket),
        ReplayPacketIsolation::Forward
    );
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::CustomRuntimePacket), ReplayPacketIsolation::Drop);
    EXPECT_EQ(
        decideReplayPacketIsolation(context, PacketIds::ItemRegistryPacket),
        ReplayPacketIsolation::ReplaceWithRecorded
    );
}

TEST(ReplayPacketIsolationTest, ForwardsLocalServerWorldPacketsWhenWorldDropDisabled) {
    auto context                        = joinedReplay();
    context.dropLocalServerWorldPackets = false;
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::FullChunkData), ReplayPacketIsolation::Forward);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::SubChunkPacket), ReplayPacketIsolation::Forward);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::SetTime), ReplayPacketIsolation::Forward);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::AddActor), ReplayPacketIsolation::Forward);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::AddItemActor), ReplayPacketIsolation::Forward);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::AddPlayer), ReplayPacketIsolation::Forward);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::RemoveActor), ReplayPacketIsolation::Forward);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::MoveAbsoluteActor), ReplayPacketIsolation::Forward);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::MoveDeltaActor), ReplayPacketIsolation::Forward);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::SetActorData), ReplayPacketIsolation::Forward);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::SetActorMotion), ReplayPacketIsolation::Forward);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::LevelEvent), ReplayPacketIsolation::Forward);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::GameRulesChanged), ReplayPacketIsolation::Forward);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::MovePlayer), ReplayPacketIsolation::Drop);
    EXPECT_EQ(
        decideReplayPacketIsolation(context, PacketIds::CorrectPlayerMovePredictionPacket),
        ReplayPacketIsolation::Drop
    );
}

TEST(ReplayPacketIsolationTest, DropsLocalServerWorldPacketsWhenEnabledDuringDimensionTransition) {
    auto context                        = joinedReplay();
    context.dropLocalServerWorldPackets = true;
    context.dimensionTransitionPending  = true;
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::FullChunkData), ReplayPacketIsolation::Forward);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::SubChunkPacket), ReplayPacketIsolation::Forward);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::SetTime), ReplayPacketIsolation::Drop);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::AddActor), ReplayPacketIsolation::Drop);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::AddItemActor), ReplayPacketIsolation::Drop);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::AddPlayer), ReplayPacketIsolation::Drop);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::RemoveActor), ReplayPacketIsolation::Drop);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::MoveAbsoluteActor), ReplayPacketIsolation::Drop);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::MoveDeltaActor), ReplayPacketIsolation::Drop);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::SetActorData), ReplayPacketIsolation::Drop);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::SetActorMotion), ReplayPacketIsolation::Drop);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::LevelEvent), ReplayPacketIsolation::Drop);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::GameRulesChanged), ReplayPacketIsolation::Drop);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::MovePlayer), ReplayPacketIsolation::Forward);
    EXPECT_EQ(
        decideReplayPacketIsolation(context, PacketIds::CorrectPlayerMovePredictionPacket),
        ReplayPacketIsolation::Drop
    );
}

TEST(ReplayPacketIsolationTest, DropsPostJoinCustomRuntimePacketsExceptRegistration) {
    auto const context = joinedReplay();
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::CustomRuntimePacket), ReplayPacketIsolation::Drop);
    auto registration                      = context;
    registration.customRuntimeRegistration = true;
    EXPECT_EQ(
        decideReplayPacketIsolation(registration, PacketIds::CustomRuntimePacket),
        ReplayPacketIsolation::Forward
    );

    ReplayPacketIsolationContext beforeJoin;
    beforeJoin.replayActive = true;
    EXPECT_EQ(decideReplayPacketIsolation(beforeJoin, PacketIds::CustomRuntimePacket), ReplayPacketIsolation::Forward);
}

TEST(ReplayPacketIsolationTest, SwapsTheLocalItemRegistryForTheRecordedOne) {
    auto context = joinedReplay();
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::ItemRegistryPacket), ReplayPacketIsolation::Forward);
    context.recordedItemRegistryAvailable = true;
    EXPECT_EQ(
        decideReplayPacketIsolation(context, PacketIds::ItemRegistryPacket),
        ReplayPacketIsolation::ReplaceWithRecorded
    );

    auto injected     = context;
    injected.injected = true;
    EXPECT_EQ(decideReplayPacketIsolation(injected, PacketIds::ItemRegistryPacket), ReplayPacketIsolation::Forward);

    ReplayPacketIsolationContext inactive;
    inactive.recordedItemRegistryAvailable = true;
    EXPECT_EQ(decideReplayPacketIsolation(inactive, PacketIds::ItemRegistryPacket), ReplayPacketIsolation::Forward);
}

TEST(ReplayPacketIsolationTest, AndroidWorldDropForwardsMovePlayerDuringDimensionTransition) {
    ReplayPacketIsolationContext context;
    context.replayActive                = true;
    context.worldJoined                 = true;
    context.dimensionTransitionPending  = false;
    context.injected                    = false;
    context.filterMovementPackets       = true;
    context.dropLocalServerWorldPackets = true;

    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::FullChunkData), ReplayPacketIsolation::Drop);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::MovePlayer), ReplayPacketIsolation::Drop);
    EXPECT_EQ(
        decideReplayPacketIsolation(context, PacketIds::CorrectPlayerMovePredictionPacket),
        ReplayPacketIsolation::Drop
    );
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::StartGame), ReplayPacketIsolation::Forward);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::ItemRegistryPacket), ReplayPacketIsolation::Forward);

    context.dimensionTransitionPending = true;
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::MovePlayer), ReplayPacketIsolation::Forward);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::FullChunkData), ReplayPacketIsolation::Forward);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::SubChunkPacket), ReplayPacketIsolation::Forward);
    EXPECT_EQ(
        decideReplayPacketIsolation(context, PacketIds::CorrectPlayerMovePredictionPacket),
        ReplayPacketIsolation::Drop
    );
}

TEST(ReplayPacketIsolationTest, DimensionTransitionAllowsTerrainChunksOnly) {
    // Dev-P1-05: allow chunk streams during dimension transition while keeping other world state blocked.
    auto context                        = joinedReplay();
    context.dropLocalServerWorldPackets = true;
    context.dimensionTransitionPending  = true;
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::FullChunkData), ReplayPacketIsolation::Forward);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::SubChunkPacket), ReplayPacketIsolation::Forward);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::SetTime), ReplayPacketIsolation::Drop);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::AddActor), ReplayPacketIsolation::Drop);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::AddItemActor), ReplayPacketIsolation::Drop);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::AddPlayer), ReplayPacketIsolation::Drop);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::RemoveActor), ReplayPacketIsolation::Drop);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::MoveAbsoluteActor), ReplayPacketIsolation::Drop);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::MoveDeltaActor), ReplayPacketIsolation::Drop);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::SetActorData), ReplayPacketIsolation::Drop);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::SetActorMotion), ReplayPacketIsolation::Drop);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::LevelEvent), ReplayPacketIsolation::Drop);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::GameRulesChanged), ReplayPacketIsolation::Drop);

    context.dimensionTransitionPending = false;
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::FullChunkData), ReplayPacketIsolation::Drop);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::SubChunkPacket), ReplayPacketIsolation::Drop);
}

TEST(ReplayPacketIsolationTest, TransitionTerrainRequiresTheTargetDimensionAndALiveSession) {
    auto context                        = joinedReplay();
    context.dropLocalServerWorldPackets = true;
    context.dimensionTransitionPending  = true;
    game::DimensionStatus transition{game::NativeProgress::Pending, 17, 1, false, {}};
    auto checkTerrain = [&](ReplayTransitionChunkTarget target, std::optional<int32_t> dimension,
                            ReplayPacketIsolation expected) {
        context.transitionChunkAllowed = target.allows(dimension);
        EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::FullChunkData), expected);
        EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::SubChunkPacket), expected);
        EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::MovePlayer), ReplayPacketIsolation::Forward);
        EXPECT_EQ(
            decideReplayPacketIsolation(context, PacketIds::CorrectPlayerMovePredictionPacket),
            ReplayPacketIsolation::Drop
        );
    };
    auto const target = replayTransitionChunkTarget(transition, 17, false, true);
    checkTerrain(target, 1, ReplayPacketIsolation::Forward);
    checkTerrain(target, 0, ReplayPacketIsolation::Drop);
    checkTerrain(target, std::nullopt, ReplayPacketIsolation::Drop);
    checkTerrain(replayTransitionChunkTarget(transition, 0, true, true), 1, ReplayPacketIsolation::Drop);
    checkTerrain(replayTransitionChunkTarget(transition, 18, true, true), 1, ReplayPacketIsolation::Drop);
    checkTerrain(replayTransitionChunkTarget(transition, 17, false, false), 1, ReplayPacketIsolation::Drop);

    context.dimensionTransitionPending = false;
    context.transitionChunkAllowed     = replayTransitionChunkTarget(transition, 17, true, false).allows(1);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::FullChunkData), ReplayPacketIsolation::Forward);
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::MovePlayer), ReplayPacketIsolation::Drop);

    // Windows can bind a new session at the destination before the acknowledgment clears.
    context.dimensionTransitionPending = true;
    transition.progress                = game::NativeProgress::Ready;
    checkTerrain(replayTransitionChunkTarget(transition, 18, false, true, 18), 1, ReplayPacketIsolation::Forward);
    transition.progress = game::NativeProgress::Failed;
    checkTerrain(replayTransitionChunkTarget(transition, 17, true, true), 1, ReplayPacketIsolation::Drop);
}

TEST(ReplayPacketIsolationTest, OnlySuppressesServedSubChunkRequestsInTheJoinedReplayWorld) {
    ReplayOutboundContext context{.replayActive = true, .worldJoined = true, .matchesReplayWorld = true};
    auto dropsRequest = [&] {
        return shouldDropClientToServerPacketDuringReplay(PacketIds::SubChunkRequestPacket, context);
    };
    EXPECT_FALSE(dropsRequest());
    context.delivery = ReplayRequestDelivery::ServedByReplay;
    EXPECT_TRUE(dropsRequest());
    EXPECT_FALSE(shouldDropClientToServerPacketDuringReplay(PacketIds::CommandRequest, context));

    context.dimensionTransitionPending = true;
    EXPECT_FALSE(dropsRequest());
    context.dimensionTransitionPending = false;
    context.waitingForDimensionAck     = true;
    EXPECT_FALSE(dropsRequest());
    context.waitingForDimensionAck = false;
    context.matchesReplayWorld     = false;
    EXPECT_FALSE(dropsRequest());
    context.matchesReplayWorld = true;
    context.worldJoined        = false;
    EXPECT_FALSE(dropsRequest());
    context.worldJoined  = true;
    context.replayActive = false;
    EXPECT_FALSE(dropsRequest());
}

TEST(ReplayPacketIsolationTest, ItemRegistryReplacesWithRecordedWhenAvailable) {
    // Dev-P1-03: recordedItemRegistryAvailable replaces ItemRegistryPacket with the recorded payload.
    auto context                          = joinedReplay();
    context.recordedItemRegistryAvailable = true;
    EXPECT_EQ(
        decideReplayPacketIsolation(context, PacketIds::ItemRegistryPacket),
        ReplayPacketIsolation::ReplaceWithRecorded
    );
    context.recordedItemRegistryAvailable = false;
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::ItemRegistryPacket), ReplayPacketIsolation::Forward);
}

TEST(ReplayPacketIsolationTest, CustomRuntimeAllowsRegistrationAndDropsBusinessPostJoin) {
    // Par-P1-15: post-join CustomRuntimePacket forwards registration handshakes and drops business packets.
    auto context                      = joinedReplay();
    context.customRuntimeRegistration = true;
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::CustomRuntimePacket), ReplayPacketIsolation::Forward);
    context.customRuntimeRegistration = false;
    EXPECT_EQ(decideReplayPacketIsolation(context, PacketIds::CustomRuntimePacket), ReplayPacketIsolation::Drop);
}

} // namespace
} // namespace playback::core::protocol

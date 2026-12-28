#include "playback/core/replay/ReplayPacketPolicy.h"

#include "playback/core/format/ByteBuffer.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/PlayerSkinService.h"
#include "playback/core/replay/ReplayCommandDispatcher.h"

#include "testing/test_framework.h"

#include <array>
#include <cstdint>
#include <limits>
#include <string>
#include <unordered_map>
#include <vector>

namespace playback::core::replay {
namespace {

std::string encodeVarInt32Payload(int32_t value) {
    format::ByteBuffer buf;
    buf.writeVarInt(value);
    return std::string(buf.view());
}

// LevelEvent is eventId + position + data. LevelEventGeneric still peeks only the event id.
std::string encodeLevelEventPayload(int32_t eventId) {
    format::ByteBuffer buf;
    buf.writeVarInt(eventId);
    buf.writeFloat(0.0f);
    buf.writeFloat(0.0f);
    buf.writeFloat(0.0f);
    buf.writeVarInt(0);
    return std::string(buf.view());
}

TEST(ReplayPacketPolicyTest, VerifiesAddedPacketIdNumericValues) {
    EXPECT_EQ(protocol::PacketIds::Text, 9u);
    EXPECT_EQ(protocol::PacketIds::LevelSoundEventV1Deprecated, 24u);
    EXPECT_EQ(protocol::PacketIds::TileEvent, 26u);
    EXPECT_EQ(protocol::PacketIds::UpdateAttributes, 29u);
    EXPECT_EQ(protocol::PacketIds::HurtArmor, 38u);
    EXPECT_EQ(protocol::PacketIds::SetActorLink, 41u);
    EXPECT_EQ(protocol::PacketIds::Respawn, 45u);
    EXPECT_EQ(protocol::PacketIds::ContainerOpen, 46u);
    EXPECT_EQ(protocol::PacketIds::ContainerClose, 47u);
    EXPECT_EQ(protocol::PacketIds::BlockActorData, 56u);
    EXPECT_EQ(protocol::PacketIds::MapData, 67u);
    EXPECT_EQ(protocol::PacketIds::CommandRequest, 77u);
    EXPECT_EQ(protocol::PacketIds::UpdateTrade, 80u);
    EXPECT_EQ(protocol::PacketIds::UpdateEquip, 81u);
    EXPECT_EQ(protocol::PacketIds::PlaySound, 86u);
    EXPECT_EQ(protocol::PacketIds::StopSound, 87u);
    EXPECT_EQ(protocol::PacketIds::ShowModalForm, 100u);
    EXPECT_EQ(protocol::PacketIds::RemoveObjective, 106u);
    EXPECT_EQ(protocol::PacketIds::SetDisplayObjective, 107u);
    EXPECT_EQ(protocol::PacketIds::SpawnParticleEffect, 118u);
    EXPECT_EQ(protocol::PacketIds::LevelSoundEventV2Deprecated, 120u);
    EXPECT_EQ(protocol::PacketIds::LevelEventGeneric, 124u);
    EXPECT_EQ(protocol::PacketIds::OnScreenTextureAnimation, 130u);
    EXPECT_EQ(protocol::PacketIds::PlayerArmorDamage, 149u);
    EXPECT_EQ(protocol::PacketIds::UpdatePlayerGameType, 151u);
    EXPECT_EQ(protocol::PacketIds::MotionPredictionHints, 157u);
    EXPECT_EQ(protocol::PacketIds::CameraShake, 159u);
    EXPECT_EQ(protocol::PacketIds::ToastRequest, 186u);
    EXPECT_EQ(protocol::PacketIds::ClientboundCloseScreen, 310u);
}

TEST(ReplayPacketPolicyTest, ClassifiesReplayPacketRoutes) {
    constexpr uint16_t playerHotbar     = 48;
    constexpr uint16_t inventoryContent = 49;
    constexpr uint16_t inventorySlot    = 50;

    EXPECT_EQ(classifyReplayPacketRoute(0), ReplayPacketRoute::RejectInvalid);
    EXPECT_EQ(classifyReplayPacketRoute(protocol::PacketIds::FullChunkData), ReplayPacketRoute::RejectInvalid);
    EXPECT_EQ(classifyReplayPacketRoute(protocol::PacketIds::SubChunkPacket), ReplayPacketRoute::RejectInvalid);
    EXPECT_EQ(classifyReplayPacketRoute(protocol::PacketIds::PlayerEquipment), ReplayPacketRoute::EquipmentAndMap);
    EXPECT_EQ(classifyReplayPacketRoute(playerHotbar), ReplayPacketRoute::EquipmentAndMap);
    EXPECT_EQ(classifyReplayPacketRoute(inventoryContent), ReplayPacketRoute::EquipmentAndMap);
    EXPECT_EQ(classifyReplayPacketRoute(inventorySlot), ReplayPacketRoute::EquipmentAndMap);
    EXPECT_EQ(classifyReplayPacketRoute(protocol::PacketIds::MobArmorEquipment), ReplayPacketRoute::Standard);
    EXPECT_EQ(classifyReplayPacketRoute(protocol::PacketIds::AddPlayer), ReplayPacketRoute::AddPlayer);
    EXPECT_EQ(classifyReplayPacketRoute(protocol::PacketIds::SetActorData), ReplayPacketRoute::SetActorData);
    EXPECT_EQ(classifyReplayPacketRoute(protocol::PacketIds::PlayerList), ReplayPacketRoute::PlayerList);
    EXPECT_EQ(classifyReplayPacketRoute(protocol::PacketIds::PlayerSkin), ReplayPacketRoute::PlayerSkin);
    EXPECT_EQ(classifyReplayPacketRoute(protocol::PacketIds::MapData), ReplayPacketRoute::MapData);
}

TEST(ReplayPacketPolicyTest, HeldMapLimitAllowsUpdatesToTrackedActorsAtCapacity) {
    EXPECT_TRUE(shouldTrackHeldMapActor(255, false, true));
    EXPECT_FALSE(shouldTrackHeldMapActor(256, false, true));
    EXPECT_TRUE(shouldTrackHeldMapActor(256, true, true));
    EXPECT_FALSE(shouldTrackHeldMapActor(255, false, false));
    EXPECT_FALSE(shouldTrackHeldMapActor(256, true, false));
}

TEST(ReplayPacketPolicyTest, EvictsHeldMapsOnPlayerSpawnAndActorRemoval) {
    EXPECT_TRUE(shouldEvictHeldMapOnPacket(protocol::PacketIds::AddPlayer));
    EXPECT_TRUE(shouldEvictHeldMapOnPacket(protocol::PacketIds::RemoveActor));
    EXPECT_FALSE(shouldEvictHeldMapOnPacket(protocol::PacketIds::AddActor));
    EXPECT_FALSE(shouldEvictHeldMapOnPacket(protocol::PacketIds::PlayerEquipment));
    EXPECT_FALSE(shouldEvictHeldMapOnPacket(protocol::PacketIds::MapData));
}

TEST(ReplayPacketPolicyTest, ObservesOnlyMainInventoryEquipmentWithValidHotbarSlots) {
    EXPECT_FALSE(shouldObserveReplayHotbarSlot(protocol::PacketIds::PlayerEquipment, 0, -1));
    EXPECT_TRUE(shouldObserveReplayHotbarSlot(protocol::PacketIds::PlayerEquipment, 0, 0));
    EXPECT_TRUE(shouldObserveReplayHotbarSlot(protocol::PacketIds::PlayerEquipment, 0, 8));
    EXPECT_FALSE(shouldObserveReplayHotbarSlot(protocol::PacketIds::PlayerEquipment, 0, 9));
    EXPECT_FALSE(shouldObserveReplayHotbarSlot(protocol::PacketIds::PlayerEquipment, 119, 0));
    EXPECT_FALSE(shouldObserveReplayHotbarSlot(protocol::PacketIds::MobArmorEquipment, 0, 0));
}

TEST(ReplayPacketPolicyTest, BlockSlotShadowsFullAndFallsBackToHeld) {
    using Source = ReplayBlockSource;
    EXPECT_EQ(planReplayBlockSource(false, true, true, true), Source::Skip);
    EXPECT_EQ(planReplayBlockSource(true, false, true, true), Source::Skip);
    EXPECT_EQ(planReplayBlockSource(true, true, true, true), Source::Slot);
    EXPECT_EQ(planReplayBlockSource(true, true, true, false), Source::Slot);
    EXPECT_EQ(planReplayBlockSource(true, true, false, true), Source::FullInventory);
    EXPECT_EQ(planReplayBlockSource(true, true, false, false), Source::HeldEquipment);

    EXPECT_TRUE(shouldProbeReplayHeldBlock(false, true, true, true));
    EXPECT_FALSE(shouldProbeReplayHeldBlock(true, true, true, true));
    EXPECT_FALSE(shouldProbeReplayHeldBlock(false, false, true, true));
    EXPECT_FALSE(shouldProbeReplayHeldBlock(false, true, false, true));
    EXPECT_FALSE(shouldProbeReplayHeldBlock(false, true, true, false));
}

TEST(ReplayPacketPolicyTest, BlockMatchIgnoresCountButRejectsZeroAndChangedExtra) {
    EXPECT_TRUE(matchesReplayBlockItem(7, 7, 1, 3, 3, "abc", "abc"));
    EXPECT_TRUE(matchesReplayBlockItem(7, 7, 64, 3, 3, "abc", "abc"));
    EXPECT_FALSE(matchesReplayBlockItem(7, 7, 0, 3, 3, "abc", "abc"));
    EXPECT_FALSE(matchesReplayBlockItem(0, 0, 1, 3, 3, "abc", "abc"));
    EXPECT_FALSE(matchesReplayBlockItem(7, 8, 1, 3, 3, "abc", "abc"));
    EXPECT_FALSE(matchesReplayBlockItem(7, 7, 1, 3, 4, "abc", "abc"));
    EXPECT_FALSE(matchesReplayBlockItem(7, 7, 1, 3, 3, "abc", "abd"));
}

TEST(ReplayPacketPolicyTest, SpawnEncodingAndRemoteInventoryFallback) {
    EXPECT_TRUE(shouldSynthesizeReplayPlayer(true, false));
    EXPECT_FALSE(shouldSynthesizeReplayPlayer(true, true));
    EXPECT_FALSE(shouldSynthesizeReplayPlayer(false, false));
    EXPECT_FALSE(shouldSynthesizeReplayPlayer(false, true));

    EXPECT_EQ(planReplaySpawnEncoding(false, false), ReplaySpawnEncoding::Native);
    EXPECT_EQ(planReplaySpawnEncoding(false, true), ReplaySpawnEncoding::Native);
    EXPECT_EQ(planReplaySpawnEncoding(true, false), ReplaySpawnEncoding::Core);
    EXPECT_EQ(planReplaySpawnEncoding(true, true), ReplaySpawnEncoding::Failed);

    EXPECT_EQ(planReplaySpawnHeld(false, true), ReplayHeldSource::LiveLocal);
    EXPECT_EQ(planReplaySpawnHeld(true, true), ReplayHeldSource::LiveRemote);
    EXPECT_EQ(planReplaySpawnHeld(true, false), ReplayHeldSource::Air);
    EXPECT_EQ(planReplaySpawnHeld(false, false), ReplayHeldSource::Failed);
}

TEST(ReplayPacketPolicyTest, ExplicitInventoryBeatsEquipment) {
    EXPECT_TRUE(shouldFillReplayHudSlot(true, true, false, false));
    EXPECT_TRUE(shouldFillReplayHudSlot(true, false, true, false));
    EXPECT_FALSE(shouldFillReplayHudSlot(true, true, false, true));
    EXPECT_FALSE(shouldFillReplayHudSlot(true, false, true, true));
    EXPECT_FALSE(shouldFillReplayHudSlot(true, false, false, false));
    EXPECT_FALSE(shouldFillReplayHudSlot(false, true, false, false));
    EXPECT_FALSE(shouldFillReplayHudSlot(false, false, true, false));
}

TEST(ReplayPacketPolicyTest, ArmorCoverageValidityAndMissingBody) {
    for (bool const hasPacket : {false, true}) {
        for (std::uint8_t covered = 0; covered < 16; ++covered) {
            for (std::uint8_t valid = 0; valid < 32; ++valid) {
                SCOPED_TRACE(
                    "hasPacket=" + std::to_string(hasPacket) + " covered=" + std::to_string(covered)
                    + " valid=" + std::to_string(valid)
                );
                auto const plan = planReplayArmor(hasPacket, covered, valid);
                EXPECT_EQ(plan.readLive, !hasPacket || covered != 15);
                EXPECT_EQ(plan.fillMask, valid & (15u ^ covered));
                EXPECT_EQ(plan.emitEquipment, !hasPacket && (valid == 15 || valid == 31));
                EXPECT_EQ(plan.airBody, !hasPacket && valid == 15);
            }
        }
    }
}

TEST(ReplayPacketPolicyTest, HudOrdersAndOptionalArmorFailure) {
    using Stage = ReplayHudStage;
    constexpr std::array observed{
        Stage::ObservedInventory,
        Stage::ObservedEquipment,
        Stage::EquipmentSlots,
        Stage::LiveArmor,
        Stage::Inventory,
        Stage::Hotbar,
        Stage::MainHand,
        Stage::Metadata,
    };
    constexpr std::array live{
        Stage::Inventory,
        Stage::Armor,
        Stage::Offhand,
        Stage::Hotbar,
        Stage::Attributes,
        Stage::MainHand,
        Stage::OffhandEquipment,
        Stage::ArmorEquipment,
        Stage::OtherEquipment,
    };
    auto const checkOrder = [](ReplayHudPath path, auto const& expected) {
        auto const order = replayHudOrder(path);
        ASSERT_EQ(order.size(), expected.size());
        for (std::size_t i = 0; i < expected.size(); ++i) {
            EXPECT_EQ(order[i], expected[i]);
            EXPECT_EQ(canSkipReplayHudFailure(order[i]), expected[i] == Stage::LiveArmor);
        }
    };
    checkOrder(ReplayHudPath::ObservedAndLive, observed);
    checkOrder(ReplayHudPath::LiveOnly, live);
}

TEST(ReplayPacketPolicyTest, OtherEquipmentRequiresAliveSpawnableMobOrPlayer) {
    EXPECT_TRUE(includeReplayOtherEquipment(true, false, true, true, false, false));
    EXPECT_TRUE(includeReplayOtherEquipment(true, false, true, false, true, true));
    EXPECT_FALSE(includeReplayOtherEquipment(true, false, true, false, true, false));
    EXPECT_FALSE(includeReplayOtherEquipment(true, false, true, false, false, true));
    EXPECT_FALSE(includeReplayOtherEquipment(true, false, false, true, false, false));
    EXPECT_FALSE(includeReplayOtherEquipment(true, false, false, false, true, true));
    EXPECT_FALSE(includeReplayOtherEquipment(true, true, true, true, false, false));
    EXPECT_FALSE(includeReplayOtherEquipment(false, false, true, true, false, false));
}

TEST(ReplayPacketPolicyTest, TrustsOnlyValidReplaySkinsWithoutLivePersona) {
    EXPECT_TRUE(shouldTrustReplaySkin(true, false));
    EXPECT_FALSE(shouldTrustReplaySkin(true, true));
    EXPECT_FALSE(shouldTrustReplaySkin(false, false));
    EXPECT_FALSE(shouldTrustReplaySkin(false, true));
}

TEST(ReplayPacketPolicyTest, AppliesReplaySkinOnlyWhenValidRemoteAndNotLivePersona) {
    EXPECT_TRUE(shouldApplyReplaySkin(true, false, false));
    EXPECT_FALSE(shouldApplyReplaySkin(true, false, true));
    EXPECT_FALSE(shouldApplyReplaySkin(true, true, false));
    EXPECT_FALSE(shouldApplyReplaySkin(true, true, true));
    EXPECT_FALSE(shouldApplyReplaySkin(false, false, false));
    EXPECT_FALSE(shouldApplyReplaySkin(false, false, true));
    EXPECT_FALSE(shouldApplyReplaySkin(false, true, false));
    EXPECT_FALSE(shouldApplyReplaySkin(false, true, true));
}

TEST(ReplayPacketPolicyTest, SnapshotsEffectiveStagedAddKeysBeforeAndAfterCommit) {
    using Cache = protocol::ReplaySkinCache<int>;
    using Uuid  = protocol::PlayerUuid;
    Uuid const zero{};
    Uuid const a{1};
    Uuid const b{2};
    Uuid const c{3};

    Cache        cache(2);
    Cache::Batch batch;
    EXPECT_FALSE(cache.stageAdd(batch, zero, 99));
    EXPECT_TRUE(cache.stageAdd(batch, a, 10));
    EXPECT_TRUE(cache.stageAdd(batch, b, 20));
    EXPECT_TRUE(cache.stageAdd(batch, a, 11));
    EXPECT_TRUE(cache.stageAdd(batch, c, 30));
    cache.stageRemove(batch, c);

    auto const snapshot = batch.stagedAddKeys();
    EXPECT_EQ(snapshot, (std::vector<Uuid>{b, a}));
    EXPECT_TRUE(batch.stagedRemovals().contains(c));

    cache.commitBatch(std::move(batch));
    EXPECT_TRUE(batch.stagedAddKeys().empty());
    EXPECT_EQ(snapshot, (std::vector<Uuid>{b, a}));
    ASSERT_NE(cache.find(a), nullptr);
    ASSERT_NE(cache.find(b), nullptr);
    EXPECT_EQ(*cache.find(a), 11);
    EXPECT_EQ(*cache.find(b), 20);
    EXPECT_EQ(cache.find(c), nullptr);
    EXPECT_EQ(cache.size(), 2u);

    Cache::Batch secondBatch;
    cache.stageRemove(secondBatch, b);
    EXPECT_TRUE(cache.stageAdd(secondBatch, b, 21));
    EXPECT_TRUE(cache.stageAdd(secondBatch, c, 31));
    EXPECT_EQ(secondBatch.stagedAddKeys(), (std::vector<Uuid>{b, c}));
    EXPECT_FALSE(secondBatch.stagedRemovals().contains(b));

    cache.commitBatch(std::move(secondBatch));
    EXPECT_TRUE(secondBatch.stagedAddKeys().empty());
    EXPECT_EQ(cache.size(), 2u);
    EXPECT_EQ(cache.find(a), nullptr);
    ASSERT_NE(cache.find(b), nullptr);
    ASSERT_NE(cache.find(c), nullptr);
    EXPECT_EQ(*cache.find(b), 21);
    EXPECT_EQ(*cache.find(c), 31);
}

TEST(ReplayPacketPolicyTest, RepairsOnlyMissingPlaceholderOrExactActorFallbackNametags) {
    using Action = ReplayNametagRepairAction;
    EXPECT_EQ(planReplayNametagRepair("Captain", "Alex", 42), Action::KeepLive);
    EXPECT_EQ(planReplayNametagRepair("Player 43", "Alex", 42), Action::KeepLive);
    EXPECT_EQ(planReplayNametagRepair("Player 42", "", 42), Action::KeepLive);
    EXPECT_EQ(planReplayNametagRepair("Player 42", "Player 42", 42), Action::KeepLive);
    EXPECT_EQ(planReplayNametagRepair("Player 42", "Alex", 42), Action::ReplaceFallbackWithValidName);
    EXPECT_EQ(planReplayNametagRepair("", "Alex", 42), Action::ApplyResolvedName);
    EXPECT_EQ(
        planReplayNametagRepair("__playback_00000000-0000-0000-0000-000000000042", "Alex", 42),
        Action::ApplyResolvedName
    );
}

TEST(ReplayPacketPolicyTest, ClassifiesTransientLevelEventIdBoundaries) {
    // Transient sound/particle/FX ranges.
    EXPECT_FALSE(isTransientLevelEventId(std::numeric_limits<int32_t>::min()));
    EXPECT_FALSE(isTransientLevelEventId(-1));
    EXPECT_FALSE(isTransientLevelEventId(0));

    EXPECT_FALSE(isTransientLevelEventId(999));
    EXPECT_TRUE(isTransientLevelEventId(1000));
    EXPECT_TRUE(isTransientLevelEventId(1067));
    EXPECT_FALSE(isTransientLevelEventId(1068));

    // Music (1900-1903) preserved.
    EXPECT_FALSE(isTransientLevelEventId(1900));
    EXPECT_FALSE(isTransientLevelEventId(1903));

    EXPECT_FALSE(isTransientLevelEventId(1999));
    EXPECT_TRUE(isTransientLevelEventId(2000));
    EXPECT_TRUE(isTransientLevelEventId(2040));
    EXPECT_FALSE(isTransientLevelEventId(2041));

    // Weather (3001-3004) and pause/sim-time (3005-3007) preserved.
    EXPECT_FALSE(isTransientLevelEventId(3001));
    EXPECT_FALSE(isTransientLevelEventId(3002));
    EXPECT_FALSE(isTransientLevelEventId(3003));
    EXPECT_FALSE(isTransientLevelEventId(3004));
    EXPECT_FALSE(isTransientLevelEventId(3005));
    EXPECT_FALSE(isTransientLevelEventId(3007));

    EXPECT_FALSE(isTransientLevelEventId(3499));
    EXPECT_TRUE(isTransientLevelEventId(3500));
    EXPECT_TRUE(isTransientLevelEventId(3515));
    EXPECT_FALSE(isTransientLevelEventId(3516));

    // Block cracking (3600-3602) preserved; 3603-3616 transient.
    EXPECT_FALSE(isTransientLevelEventId(3600));
    EXPECT_FALSE(isTransientLevelEventId(3602));
    EXPECT_TRUE(isTransientLevelEventId(3603));
    EXPECT_TRUE(isTransientLevelEventId(3616));
    EXPECT_FALSE(isTransientLevelEventId(3617));

    // Sleeping (9800-9801) preserved; 9810-9816 transient.
    EXPECT_FALSE(isTransientLevelEventId(9800));
    EXPECT_FALSE(isTransientLevelEventId(9801));
    EXPECT_FALSE(isTransientLevelEventId(9809));
    EXPECT_TRUE(isTransientLevelEventId(9810));
    EXPECT_TRUE(isTransientLevelEventId(9816));
    EXPECT_FALSE(isTransientLevelEventId(9817));

    // Legacy particle bit (>= 16384) transient.
    EXPECT_FALSE(isTransientLevelEventId(16383));
    EXPECT_TRUE(isTransientLevelEventId(16384));
    EXPECT_TRUE(isTransientLevelEventId(std::numeric_limits<int32_t>::max()));
}

TEST(ReplayPacketPolicyTest, DropsUnconditionalTransientPacketsDuringSeekCatchUp) {
    EXPECT_TRUE(shouldDropPacketDuringSeekCatchUp(protocol::PacketIds::LevelSoundEvent, {}));
    EXPECT_TRUE(shouldDropPacketDuringSeekCatchUp(protocol::PacketIds::LevelSoundEventV2Deprecated, {}));
    EXPECT_TRUE(shouldDropPacketDuringSeekCatchUp(protocol::PacketIds::LevelSoundEventV1Deprecated, {}));
    EXPECT_TRUE(shouldDropPacketDuringSeekCatchUp(protocol::PacketIds::PlaySound, {}));
    EXPECT_TRUE(shouldDropPacketDuringSeekCatchUp(protocol::PacketIds::SpawnParticleEffect, {}));
    EXPECT_TRUE(shouldDropPacketDuringSeekCatchUp(protocol::PacketIds::HurtArmor, {}));
    EXPECT_TRUE(shouldDropPacketDuringSeekCatchUp(protocol::PacketIds::PlayerArmorDamage, {}));
    EXPECT_TRUE(shouldDropPacketDuringSeekCatchUp(protocol::PacketIds::CameraShake, {}));
    EXPECT_TRUE(shouldDropPacketDuringSeekCatchUp(protocol::PacketIds::OnScreenTextureAnimation, {}));
    EXPECT_TRUE(shouldDropPacketDuringSeekCatchUp(protocol::PacketIds::ToastRequest, {}));
    EXPECT_TRUE(shouldDropPacketDuringSeekCatchUp(protocol::PacketIds::MotionPredictionHints, {}));
    EXPECT_TRUE(shouldDropPacketDuringSeekCatchUp(protocol::PacketIds::SetActorMotion, {}));

    // State-bearing packets remain kept during seek catch-up.
    EXPECT_FALSE(shouldDropPacketDuringSeekCatchUp(protocol::PacketIds::StopSound, {}));
    EXPECT_FALSE(shouldDropPacketDuringSeekCatchUp(protocol::PacketIds::SetTime, {}));
    EXPECT_FALSE(shouldDropPacketDuringSeekCatchUp(protocol::PacketIds::MovePlayer, {}));
    EXPECT_FALSE(shouldDropPacketDuringSeekCatchUp(protocol::PacketIds::UpdateBlock, {}));
    EXPECT_FALSE(shouldDropPacketDuringSeekCatchUp(protocol::PacketIds::SetActorData, {}));
}

TEST(ReplayPacketPolicyTest, FiltersLevelEventAndGenericByZigZagEventIdDuringSeekCatchUp) {
    auto const        transientSoundPayload    = encodeLevelEventPayload(1000);
    auto const        transientParticlePayload = encodeLevelEventPayload(16384);
    auto const        weatherRainPayload       = encodeLevelEventPayload(3001);
    auto const        negativeEventPayload     = encodeLevelEventPayload(-1000);
    auto const        truncatedEventId         = encodeVarInt32Payload(1000);
    std::string const truncatedVarInt          = "\x80";
    std::string const overlongVarInt           = "\x80\x80\x80\x80\x80\x01";

    EXPECT_TRUE(shouldDropPacketDuringSeekCatchUp(protocol::PacketIds::LevelEvent, transientSoundPayload));
    EXPECT_TRUE(shouldDropPacketDuringSeekCatchUp(protocol::PacketIds::LevelEvent, transientParticlePayload));
    EXPECT_FALSE(shouldDropPacketDuringSeekCatchUp(protocol::PacketIds::LevelEvent, weatherRainPayload));
    EXPECT_FALSE(shouldDropPacketDuringSeekCatchUp(protocol::PacketIds::LevelEvent, negativeEventPayload));
    EXPECT_FALSE(shouldDropPacketDuringSeekCatchUp(protocol::PacketIds::LevelEvent, {}));
    EXPECT_FALSE(shouldDropPacketDuringSeekCatchUp(protocol::PacketIds::LevelEvent, truncatedEventId));
    EXPECT_FALSE(shouldDropPacketDuringSeekCatchUp(protocol::PacketIds::LevelEvent, truncatedVarInt));
    EXPECT_FALSE(shouldDropPacketDuringSeekCatchUp(protocol::PacketIds::LevelEvent, overlongVarInt));

    // LevelEventGeneric still filters from the event id alone.
    auto const genericSound    = encodeVarInt32Payload(1000);
    auto const genericParticle = encodeVarInt32Payload(16384);
    auto const genericWeather  = encodeVarInt32Payload(3001);
    auto const genericNegative = encodeVarInt32Payload(-1000);
    EXPECT_TRUE(shouldDropPacketDuringSeekCatchUp(protocol::PacketIds::LevelEventGeneric, genericSound));
    EXPECT_TRUE(shouldDropPacketDuringSeekCatchUp(protocol::PacketIds::LevelEventGeneric, genericParticle));
    EXPECT_FALSE(shouldDropPacketDuringSeekCatchUp(protocol::PacketIds::LevelEventGeneric, genericWeather));
    EXPECT_FALSE(shouldDropPacketDuringSeekCatchUp(protocol::PacketIds::LevelEventGeneric, genericNegative));
    EXPECT_FALSE(shouldDropPacketDuringSeekCatchUp(protocol::PacketIds::LevelEventGeneric, {}));
    EXPECT_FALSE(shouldDropPacketDuringSeekCatchUp(protocol::PacketIds::LevelEventGeneric, truncatedVarInt));
    EXPECT_FALSE(shouldDropPacketDuringSeekCatchUp(protocol::PacketIds::LevelEventGeneric, overlongVarInt));
}

TEST(ReplayPacketPolicyTest, DropsBlockEditsOnlyInCrossVersionWithNonZeroStorageVersion) {
    for (uint16_t const packetId : {
             protocol::PacketIds::UpdateBlock,
             protocol::PacketIds::UpdateBlockSynced,
             protocol::PacketIds::UpdateSubChunkBlocks,
         }) {
        EXPECT_TRUE(shouldDropCrossVersionBlockEdit(packetId, true, 1));
        EXPECT_TRUE(shouldDropCrossVersionBlockEdit(packetId, true, 40));
        EXPECT_FALSE(shouldDropCrossVersionBlockEdit(packetId, true, 0));
        EXPECT_FALSE(shouldDropCrossVersionBlockEdit(packetId, false, 1));
        EXPECT_FALSE(shouldDropCrossVersionBlockEdit(packetId, false, 0));
    }

    EXPECT_FALSE(shouldDropCrossVersionBlockEdit(protocol::PacketIds::FullChunkData, true, 1));
    EXPECT_FALSE(shouldDropCrossVersionBlockEdit(protocol::PacketIds::BlockActorData, true, 1));
    EXPECT_FALSE(shouldDropCrossVersionBlockEdit(protocol::PacketIds::TileEvent, true, 1));
}

TEST(ReplayPacketPolicyTest, IdentifiesSnapshotImmediateGamePackets) {
    EXPECT_TRUE(isSnapshotImmediateGamePacket(protocol::PacketIds::DimensionDataPacket, {}));
    EXPECT_TRUE(isSnapshotImmediateGamePacket(protocol::PacketIds::SetTime, {}));
    EXPECT_TRUE(isSnapshotImmediateGamePacket(protocol::PacketIds::GameRulesChanged, {}));

    // Weather LevelEvent packets apply immediately during snapshots.
    EXPECT_TRUE(isSnapshotImmediateGamePacket(protocol::PacketIds::LevelEvent, encodeLevelEventPayload(3001)));
    EXPECT_TRUE(isSnapshotImmediateGamePacket(protocol::PacketIds::LevelEvent, encodeLevelEventPayload(3002)));
    EXPECT_TRUE(isSnapshotImmediateGamePacket(protocol::PacketIds::LevelEvent, encodeLevelEventPayload(3003)));
    EXPECT_TRUE(isSnapshotImmediateGamePacket(protocol::PacketIds::LevelEvent, encodeLevelEventPayload(3004)));

    // Non-weather, truncated, or malformed LevelEvent packets are deferred.
    EXPECT_FALSE(isSnapshotImmediateGamePacket(protocol::PacketIds::LevelEvent, encodeLevelEventPayload(3000)));
    EXPECT_FALSE(isSnapshotImmediateGamePacket(protocol::PacketIds::LevelEvent, encodeLevelEventPayload(3005)));
    EXPECT_FALSE(isSnapshotImmediateGamePacket(protocol::PacketIds::LevelEvent, encodeLevelEventPayload(1000)));
    EXPECT_FALSE(isSnapshotImmediateGamePacket(protocol::PacketIds::LevelEvent, encodeLevelEventPayload(-3001)));
    EXPECT_FALSE(isSnapshotImmediateGamePacket(protocol::PacketIds::LevelEvent, {}));
    EXPECT_FALSE(isSnapshotImmediateGamePacket(protocol::PacketIds::LevelEvent, encodeVarInt32Payload(3001)));
    EXPECT_FALSE(isSnapshotImmediateGamePacket(protocol::PacketIds::LevelEvent, "\x80"));
    EXPECT_FALSE(isSnapshotImmediateGamePacket(protocol::PacketIds::LevelEvent, "\x80\x80\x80\x80\x80\x01"));

    // LevelEventGeneric and other game packets are not snapshot-immediate.
    EXPECT_FALSE(isSnapshotImmediateGamePacket(protocol::PacketIds::LevelEventGeneric, encodeVarInt32Payload(3001)));
    EXPECT_FALSE(isSnapshotImmediateGamePacket(protocol::PacketIds::AddActor, {}));
    EXPECT_FALSE(isSnapshotImmediateGamePacket(protocol::PacketIds::UpdateBlock, {}));
}

TEST(ReplayCommandDispatcherTest, IgnoresNonReplayCommands) {
    std::vector<ReplayCommandTarget> const targets{
        {.key = "uuid-steve", .name = "Steve", .typeId = "minecraft:player", .isPlayer = true},
    };
    EXPECT_FALSE(dispatchReplayCommand("/help", targets).handled);
    EXPECT_FALSE(dispatchReplayCommand("/playback version", targets).handled);
    EXPECT_FALSE(dispatchReplayCommand("/playback", targets).handled);
    EXPECT_FALSE(dispatchReplayCommand("   ", targets).handled);
    EXPECT_FALSE(dispatchReplayCommand("/hideall", targets).handled);
}

TEST(ReplayCommandDispatcherTest, HandlesUsageErrorsAndNoMatches) {
    std::vector<ReplayCommandTarget> const targets{
        {.key = "uuid-steve", .name = "Steve", .typeId = "minecraft:player", .isPlayer = true},
    };

    auto const emptyHide = dispatchReplayCommand("/hide", targets);
    EXPECT_TRUE(emptyHide.handled);
    EXPECT_FALSE(emptyHide.ok);
    EXPECT_TRUE(emptyHide.setHidden);
    EXPECT_EQ(emptyHide.message, "Usage: /hide <selector>");

    auto const emptyPlaybackShow = dispatchReplayCommand("  /PLAYBACK SHOW  ", targets);
    EXPECT_TRUE(emptyPlaybackShow.handled);
    EXPECT_FALSE(emptyPlaybackShow.ok);
    EXPECT_FALSE(emptyPlaybackShow.setHidden);
    EXPECT_EQ(emptyPlaybackShow.message, "Usage: /playback show <selector>");

    auto const noMatch = dispatchReplayCommand("/hide Herobrine", targets);
    EXPECT_TRUE(noMatch.handled);
    EXPECT_FALSE(noMatch.ok);
    EXPECT_TRUE(noMatch.targetKeys.empty());
    EXPECT_EQ(noMatch.message, "No matching entities found.");

    auto const invalidSelector = dispatchReplayCommand("/hide @e[type=]", targets);
    EXPECT_TRUE(invalidSelector.handled);
    EXPECT_FALSE(invalidSelector.ok);
}

TEST(ReplayCommandDispatcherTest, MatchesEntityAndPlayerSelectors) {
    std::vector<ReplayCommandTarget> const targets{
        {.key = "entity:20", .name = "Bonehead", .typeId = "minecraft:skeleton", .isPlayer = false},
        {.key = "uuid-steve", .name = "Steve", .typeId = "minecraft:player", .isPlayer = true},
        {.key = "entity:10", .name = "Zed", .typeId = "minecraft:zombie", .isPlayer = false},
        {.key = "uuid-alex", .name = "Alex", .typeId = "minecraft:player", .isPlayer = true},
        {.key = "entity:10", .name = "Zed", .typeId = "zombie", .isPlayer = false},
    };

    auto const allEntities = dispatchReplayCommand("/hide @e", targets);
    EXPECT_TRUE(allEntities.handled);
    EXPECT_TRUE(allEntities.ok);
    EXPECT_TRUE(allEntities.setHidden);
    EXPECT_FALSE(allEntities.showAll);
    EXPECT_EQ(allEntities.targetKeys, (std::vector<std::string>{"entity:10", "entity:20", "uuid-alex", "uuid-steve"}));
    EXPECT_EQ(allEntities.message, "Hidden 4 entities.");

    auto const players = dispatchReplayCommand("hide @a", targets);
    EXPECT_TRUE(players.ok);
    EXPECT_EQ(players.targetKeys, (std::vector<std::string>{"uuid-alex", "uuid-steve"}));

    auto const firstPlayer = dispatchReplayCommand("/playback hide @p", targets);
    EXPECT_TRUE(firstPlayer.ok);
    EXPECT_EQ(firstPlayer.targetKeys, (std::vector<std::string>{"uuid-steve"}));
    EXPECT_EQ(firstPlayer.message, "Hidden 1 entity.");

    std::vector<ReplayCommandTarget> const onlyMobs{
        {.key = "entity:99", .name = "Pig", .typeId = "minecraft:pig", .isPlayer = false},
    };
    auto const fallbackFirst = dispatchReplayCommand("/hide @p", onlyMobs);
    EXPECT_TRUE(fallbackFirst.ok);
    EXPECT_EQ(fallbackFirst.targetKeys, (std::vector<std::string>{"entity:99"}));

    auto const zombie = dispatchReplayCommand("/hide @e[type=minecraft:zombie]", targets);
    EXPECT_TRUE(zombie.ok);
    EXPECT_EQ(zombie.targetKeys, (std::vector<std::string>{"entity:10"}));

    auto const skeleton = dispatchReplayCommand("/show @e[type=skeleton]", targets);
    EXPECT_TRUE(skeleton.ok);
    EXPECT_FALSE(skeleton.setHidden);
    EXPECT_EQ(skeleton.targetKeys, (std::vector<std::string>{"entity:20"}));
    EXPECT_EQ(skeleton.message, "Shown 1 entity.");

    auto const quotedName = dispatchReplayCommand(R"(/playback show @e[name="Steve"])", targets);
    EXPECT_TRUE(quotedName.ok);
    EXPECT_EQ(quotedName.targetKeys, (std::vector<std::string>{"uuid-steve"}));

    auto const exactPlayer = dispatchReplayCommand("/hide alex", targets);
    EXPECT_TRUE(exactPlayer.ok);
    EXPECT_EQ(exactPlayer.targetKeys, (std::vector<std::string>{"uuid-alex"}));

    auto const exactKey = dispatchReplayCommand("/hide entity:20", targets);
    EXPECT_TRUE(exactKey.ok);
    EXPECT_EQ(exactKey.targetKeys, (std::vector<std::string>{"entity:20"}));

    auto const showAll = dispatchReplayCommand("/show all", targets);
    EXPECT_TRUE(showAll.handled);
    EXPECT_TRUE(showAll.ok);
    EXPECT_TRUE(showAll.showAll);
    EXPECT_FALSE(showAll.setHidden);
    EXPECT_EQ(showAll.message, "Shown all entities.");

    auto const showStar = dispatchReplayCommand("/playback show *", targets);
    EXPECT_TRUE(showStar.ok);
    EXPECT_TRUE(showStar.showAll);

    auto const hideAll = dispatchReplayCommand("/hide all", targets);
    EXPECT_TRUE(hideAll.ok);
    EXPECT_FALSE(hideAll.showAll);
    EXPECT_TRUE(hideAll.setHidden);
    EXPECT_EQ(hideAll.targetKeys.size(), 4u);
}

TEST(ReplayPacketPolicyTest, ConvertsBlockGeometryIdentifiersToPaths) {
    EXPECT_EQ(
        replayBlockGeometryPath("geometry.custom.block.chair"),
        std::optional<std::string>("models/blocks/custom/chair.geometry.json")
    );
    EXPECT_EQ(
        replayBlockGeometryPath("geometry.my.pack.block.fancy.table"),
        std::optional<std::string>("models/blocks/my_pack/fancy_table.geometry.json")
    );
    EXPECT_EQ(
        replayBlockGeometryPath("geometry.ns.block."),
        std::optional<std::string>("models/blocks/ns/.geometry.json")
    );
    EXPECT_FALSE(replayBlockGeometryPath("").has_value());
    EXPECT_FALSE(replayBlockGeometryPath("custom.block.chair").has_value());
    EXPECT_FALSE(replayBlockGeometryPath("geometry.custom.chair").has_value());
    EXPECT_FALSE(replayBlockGeometryPath("geometry.block.chair").has_value());
    EXPECT_FALSE(replayBlockGeometryPath("geometry..block.chair").has_value());
}

TEST(ReplayPacketPolicyTest, SelectsFirstValidBlockTextureFaceInPriorityOrder) {
    std::vector<std::string> visited;
    auto const selected = selectReplayBlockTexture([&](std::string_view face) -> std::optional<std::string> {
        visited.emplace_back(face);
        if (face == "north") return std::string{};
        if (face == "south") return std::string("side_tex");
        if (face == "east") return std::string("late_tex");
        return std::nullopt;
    });
    EXPECT_EQ(selected, std::optional<std::string>("side_tex"));
    EXPECT_EQ(visited, (std::vector<std::string>{"north", "up", "south"}));

    auto const none = selectReplayBlockTexture([](std::string_view) -> std::optional<std::string> {
        return std::nullopt;
    });
    EXPECT_FALSE(none.has_value());

    std::vector<std::string> allVisited;
    auto const downOnly = selectReplayBlockTexture([&](std::string_view face) -> std::optional<std::string> {
        allVisited.emplace_back(face);
        return face == "down" ? std::optional<std::string>("bottom") : std::optional<std::string>{};
    });
    EXPECT_EQ(downOnly, std::optional<std::string>("bottom"));
    EXPECT_EQ(allVisited, (std::vector<std::string>{"north", "up", "south", "east", "west", "down"}));
}

TEST(ReplayPacketPolicyTest, TransitionsBlockRegistrationStateMachineSafely) {
    ReplayBlockRegistration state;
    ReplayBlockLaunch const launch1{.context = 10, .generation = 1, .active = true, .hasStart = true, .applied = false};

    EXPECT_FALSE(beginReplayBlockRegistration(state, {.context = 10, .generation = 1, .active = false, .hasStart = true}, "lvl"));
    EXPECT_FALSE(beginReplayBlockRegistration(state, {.context = 10, .generation = 1, .active = true, .hasStart = false}, "lvl"));
    EXPECT_FALSE(beginReplayBlockRegistration(state, {.context = 10, .generation = 1, .active = true, .hasStart = true, .applied = true}, "lvl"));

    EXPECT_TRUE(beginReplayBlockRegistration(state, launch1, "worldA"));
    EXPECT_EQ(state.phase, ReplayBlockPhase::Pending);
    EXPECT_EQ(state.levelId, "worldA");

    EXPECT_FALSE(tryApplyReplayBlocks(state, launch1, "worldB"));
    EXPECT_EQ(state.phase, ReplayBlockPhase::Pending);

    EXPECT_TRUE(tryApplyReplayBlocks(state, launch1, "worldA"));
    EXPECT_EQ(state.phase, ReplayBlockPhase::Applying);

    // Same generation must never reset an active or finished registration.
    EXPECT_FALSE(beginReplayBlockRegistration(state, launch1, "worldB"));
    EXPECT_EQ(state.phase, ReplayBlockPhase::Applying);
    EXPECT_EQ(state.levelId, "worldA");

    // Failure before mutation returns to Pending and allows retry.
    EXPECT_TRUE(finishReplayBlockRegistration(state, 10, 1, false, false));
    EXPECT_EQ(state.phase, ReplayBlockPhase::Pending);
    EXPECT_TRUE(tryApplyReplayBlocks(state, launch1, "worldA"));
    EXPECT_EQ(state.phase, ReplayBlockPhase::Applying);

    // Stale completion must not touch current generation.
    EXPECT_FALSE(finishReplayBlockRegistration(state, 10, 0, true, false));
    EXPECT_FALSE(finishReplayBlockRegistration(state, 9, 1, true, false));
    EXPECT_EQ(state.phase, ReplayBlockPhase::Applying);

    // Failure after mutation locks the generation in Failed.
    EXPECT_TRUE(finishReplayBlockRegistration(state, 10, 1, false, true));
    EXPECT_EQ(state.phase, ReplayBlockPhase::Failed);
    EXPECT_FALSE(beginReplayBlockRegistration(state, launch1, "worldA"));
    EXPECT_FALSE(tryApplyReplayBlocks(state, launch1, "worldA"));

    // Newer generation supersedes Failed and succeeds into Applied.
    ReplayBlockLaunch const launch2{.context = 10, .generation = 2, .active = true, .hasStart = true, .applied = false};
    EXPECT_TRUE(beginReplayBlockRegistration(state, launch2, "worldB"));
    EXPECT_EQ(state.phase, ReplayBlockPhase::Pending);
    EXPECT_TRUE(tryApplyReplayBlocks(state, launch2, "worldB"));
    EXPECT_FALSE(finishReplayBlockRegistration(state, 10, 1, false, true));
    EXPECT_TRUE(finishReplayBlockRegistration(state, 10, 2, true, true));
    EXPECT_EQ(state.phase, ReplayBlockPhase::Applied);
    EXPECT_FALSE(beginReplayBlockRegistration(state, launch2, "worldB"));
    EXPECT_FALSE(finishReplayBlockRegistration(state, 10, 2, false, true));
    EXPECT_EQ(state.phase, ReplayBlockPhase::Applied);
}

TEST(ReplayPacketPolicyTest, ResolvesAbilityGameTypeByPriority) {
    EXPECT_EQ(resolveReplayAbilityGameType({true, true, true, true, true}, 2), 6);
    EXPECT_EQ(resolveReplayAbilityGameType({false, true, true, true, true}, 2), 1);
    EXPECT_EQ(resolveReplayAbilityGameType({false, false, true, false, true}, 2), 0);
    EXPECT_EQ(resolveReplayAbilityGameType({false, false, false, true, true}, 2), 0);
    EXPECT_EQ(resolveReplayAbilityGameType({false, false, false, false, true}, 1), 2);
    EXPECT_EQ(resolveReplayAbilityGameType({}, 1), 1);
    EXPECT_EQ(resolveReplayAbilityGameType({}, 2), 2);
    EXPECT_EQ(resolveReplayAbilityGameType({}, 6), 6);
    EXPECT_EQ(resolveReplayAbilityGameType({}, 5), 0);
}

TEST(ReplayPacketPolicyTest, SelectsReplaySkinSourceAndProtectsLivePersona) {
    EXPECT_EQ(selectReplaySkinSource(true, true, true, true), ReplaySkinSource::Skip);
    EXPECT_EQ(selectReplaySkinSource(false, true, true, true), ReplaySkinSource::Skip);
    EXPECT_EQ(selectReplaySkinSource(true, true, true, false), ReplaySkinSource::Listed);
    EXPECT_EQ(selectReplaySkinSource(false, true, true, false), ReplaySkinSource::Cached);
    EXPECT_EQ(selectReplaySkinSource(false, true, false, false), ReplaySkinSource::Cached);
    EXPECT_EQ(selectReplaySkinSource(false, false, true, false), ReplaySkinSource::TrustedDefault);
    EXPECT_EQ(selectReplaySkinSource(false, false, false, false), ReplaySkinSource::Skip);
}

TEST(ReplayPacketPolicyTest, ReturnsExpectedDispatchStepOrdersForAllRoutes) {
    auto toVec = [](std::span<ReplayDispatchStep const> s) {
        return std::vector<ReplayDispatchStep>(s.begin(), s.end());
    };
    using S = ReplayDispatchStep;
    using R = ReplayPacketRoute;

    EXPECT_TRUE(replayDispatchOrder(R::RejectInvalid, false).empty());
    EXPECT_EQ(toVec(replayDispatchOrder(R::Standard, false)), (std::vector<S>{S::Dispatch}));
    EXPECT_EQ(
        toVec(replayDispatchOrder(R::Standard, true)),
        (std::vector<S>{S::ResolveRemoval, S::Dispatch, S::Revalidate, S::EvictHeldMap})
    );
    EXPECT_EQ(
        toVec(replayDispatchOrder(R::EquipmentAndMap, false)),
        (std::vector<S>{S::ObserveHotbar, S::Dispatch, S::Revalidate, S::BackfillMaps})
    );
    EXPECT_EQ(
        toVec(replayDispatchOrder(R::AddPlayer, false)),
        (std::vector<S>{
            S::PreparePlayer,
            S::Dispatch,
            S::Revalidate,
            S::EvictHeldMap,
            S::CommitNames,
            S::RepairNametag,
            S::ApplySkin,
            S::BackfillMaps,
        })
    );
    EXPECT_EQ(
        toVec(replayDispatchOrder(R::SetActorData, false)),
        (std::vector<S>{S::Dispatch, S::Revalidate, S::RepairNametag})
    );
    EXPECT_EQ(
        toVec(replayDispatchOrder(R::PlayerList, false)),
        (std::vector<S>{
            S::StageList,
            S::Dispatch,
            S::Revalidate,
            S::CommitSkins,
            S::CommitNames,
            S::RepairNametag,
            S::ApplySkin,
        })
    );
    EXPECT_EQ(
        toVec(replayDispatchOrder(R::PlayerSkin, false)),
        (std::vector<S>{S::StageSkin, S::Dispatch, S::Revalidate, S::CommitSkins, S::ApplySkin})
    );
    EXPECT_EQ(
        toVec(replayDispatchOrder(R::MapData, false)),
        (std::vector<S>{S::RestoreMapBefore, S::Dispatch, S::RestoreMapAfter})
    );
}

TEST(ReplayPacketPolicyTest, PlansHeldMapHandlingAndUpdatesCacheWithCap) {
    using Target = ReplayHeldMapTarget;
    auto const notInjected = planReplayHeldMap(protocol::PacketIds::PlayerEquipment, false, true, true);
    EXPECT_EQ(notInjected.target, Target::None);
    EXPECT_FALSE(notInjected.observe);
    EXPECT_FALSE(notInjected.clearSession);

    auto const notCurrent = planReplayHeldMap(protocol::PacketIds::AddPlayer, true, false, true);
    EXPECT_EQ(notCurrent.target, Target::None);
    EXPECT_FALSE(notCurrent.evict);
    EXPECT_FALSE(notCurrent.clearSession);

    auto const staleSession = planReplayHeldMap(protocol::PacketIds::PlayerEquipment, true, true, false);
    EXPECT_TRUE(staleSession.clearSession);
    EXPECT_FALSE(staleSession.observe);
    EXPECT_EQ(staleSession.target, Target::None);

    auto const equipment = planReplayHeldMap(protocol::PacketIds::PlayerEquipment, true, true, true);
    EXPECT_EQ(equipment.target, Target::EquipmentActor);
    EXPECT_TRUE(equipment.observe);
    EXPECT_FALSE(equipment.evict);
    EXPECT_FALSE(equipment.reset);
    EXPECT_FALSE(equipment.clearSession);

    auto const addPlayer = planReplayHeldMap(protocol::PacketIds::AddPlayer, true, true, true);
    EXPECT_EQ(addPlayer.target, Target::AddedPlayer);
    EXPECT_TRUE(addPlayer.observe);
    EXPECT_TRUE(addPlayer.evict);
    EXPECT_TRUE(addPlayer.reset);

    auto const removeActor = planReplayHeldMap(protocol::PacketIds::RemoveActor, true, true, true);
    EXPECT_EQ(removeActor.target, Target::None);
    EXPECT_TRUE(removeActor.observe);
    EXPECT_TRUE(removeActor.evict);
    EXPECT_FALSE(removeActor.reset);

    auto const localHotbar = planReplayHeldMap(48, true, true, true);
    EXPECT_EQ(localHotbar.target, Target::Local);
    EXPECT_FALSE(localHotbar.observe);
    EXPECT_FALSE(planReplayHeldMap(48, true, true, false).clearSession);
    EXPECT_EQ(planReplayHeldMap(49, true, true, true).target, Target::Local);
    EXPECT_EQ(planReplayHeldMap(50, true, true, true).target, Target::Local);
    EXPECT_EQ(planReplayHeldMap(protocol::PacketIds::Text, true, true, true).target, Target::None);

    std::unordered_map<std::uint64_t, HeldMapBackfillTracker> cache;
    using Hands = HeldMapBackfillTracker::Hands;

    EXPECT_EQ(updateReplayHeldMaps(cache, 1, 7, 7, false), (Hands{7, 7}));
    EXPECT_EQ(updateReplayHeldMaps(cache, 1, 7, 7, false), Hands{});
    EXPECT_EQ(updateReplayHeldMaps(cache, 1, 7, 7, true), (Hands{7, 7}));
    EXPECT_EQ(updateReplayHeldMaps(cache, 1, std::nullopt, std::nullopt, false), Hands{});
    EXPECT_FALSE(cache.contains(1));

    for (std::uint64_t key = 1; key <= kMaxHeldMapTrackedActors; ++key) {
        SCOPED_TRACE(std::string("actor=") + std::to_string(key));
        EXPECT_EQ(updateReplayHeldMaps(cache, key, static_cast<std::int64_t>(key), std::nullopt, false), (Hands{static_cast<std::int64_t>(key), std::nullopt}));
    }
    EXPECT_EQ(cache.size(), kMaxHeldMapTrackedActors);
    EXPECT_EQ(updateReplayHeldMaps(cache, kMaxHeldMapTrackedActors + 1, 999, std::nullopt, false), Hands{});
    EXPECT_FALSE(cache.contains(kMaxHeldMapTrackedActors + 1));
    EXPECT_EQ(updateReplayHeldMaps(cache, 1, 1, 5, false), (Hands{std::nullopt, 5}));
}

} // namespace
} // namespace playback::core::replay

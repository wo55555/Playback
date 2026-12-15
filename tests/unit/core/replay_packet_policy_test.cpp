#include "playback/core/replay/ReplayPacketPolicy.h"

#include "playback/core/format/ByteBuffer.h"
#include "playback/core/protocol/PacketIds.h"

#include "testing/test_framework.h"

#include <cstdint>
#include <limits>
#include <string>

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

} // namespace
} // namespace playback::core::replay

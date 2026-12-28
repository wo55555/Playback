#include "playback/core/format/ChunkCacheCodec.h"
#include "playback/core/format/ModDataCodec.h"
#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/format/PlaybackArchiveReader.h"
#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/format/PlaybackMeta.h"
#include "playback/core/format/ReplayCompatibility.h"
#include "testing/playback_archive_writer.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "nlohmann/json.hpp"
#include "playback/CompatApi.h"
#include "playback/core/format/ActionRegistry.h"
#include "playback/core/format/ByteBuffer.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/replay/ReplayChunkSchedule.h"
#include "playback/core/replay/ReplayMemorySoundCache.h"
#include "playback/integration/CompatClock.h"
#include "playback/integration/ModDataRegistry.h"
#include "playback/core/protocol/CustomPacketFilter.h"
#include "playback/core/protocol/PacketCodec.h"
#include "playback/profiles/TargetProfile.h"
#include "testing/builders/test_data_builders.h"
#include "fakes/FakeGame.h"
#include "playback/core/format/PlaybackArchiveLimits.h"
#include "playback/io/ZipArchive.h"
#include "playback/utils/PathUtf8.h"
#include "testing/scoped_temp_dir.h"
#include <fstream>
#include <iterator>
#include <memory>
#include <zip.h>
#include "testing/test_framework.h"

namespace playback::core::format {
namespace detail {
uint32_t checkedChunkPayloadLength(uint64_t begin, uint64_t end);
} // namespace detail

namespace {

using playback::core::replay::computeMemorySoundVolume;
namespace ActionNames = playback::core::action::ActionNames;
using protocol::MinimalAddPlayerSpec;
namespace PacketIds = playback::core::protocol::PacketIds;
using playback::core::protocol::kRecordedPlayerUniqueId;
using playback::integration::CompatCameraResolveInput;
using playback::integration::CompatTrackCameraMode;
using playback::integration::CompatTrackCameraShot;
using playback::integration::ModDataRegistry;
using playback::integration::resolveCompatCamera;
using playback::packet::extractRuntimePacketId;
using playback::packet::hashCustomPacketId;
using playback::packet::parseCustomPacketRuntimeId;
using playback::testing::builders::makeSampleMeta;
namespace archive = playback::io;

[[nodiscard]] std::span<uint8_t const> asBytes(std::string_view sv) noexcept {
    return {reinterpret_cast<uint8_t const*>(sv.data()), sv.size()};
}

[[nodiscard]] std::string makePseudoRandomBytes(std::size_t count, uint32_t seed) {
    std::string out;
    out.resize(count);
    uint32_t state = seed;
    for (std::size_t i = 0; i < count; ++i) {
        state  = state * 1664525u + 1013904223u;
        out[i] = static_cast<char>((state >> 24) & 0xFFu);
    }
    return out;
}

struct RecordedChunkEvents {
    int                                  snapshotBegins = 0;
    int                                  snapshotEnds   = 0;
    std::vector<PlaybackSnapshotContext> contexts;
    std::vector<std::string>             localPlayers;
    std::vector<SerializedPacket>        configPackets;
    std::vector<int32_t>                 levelChunks;
    std::vector<int32_t>                 subChunks;
    std::vector<SerializedPacket>        gamePackets;
    struct CameraOffsetSample {
        float x{};
        float y{};
        float z{};
        float fov{};
    };
    std::vector<CameraOffsetSample> cameraOffsets;
    int                             nextTicks      = 0;
    int                             unknownActions = 0;
};

class RecordingActionSink final : public IPlaybackActionSink {
public:
    explicit RecordingActionSink(RecordedChunkEvents& out) : mOut(out) {}

    void onSnapshotBegin() override { ++mOut.snapshotBegins; }
    void onSnapshotEnd() override { ++mOut.snapshotEnds; }
    void onSnapshotContext(PlaybackSnapshotContext const& context) override { mOut.contexts.push_back(context); }
    void onCreateLocalPlayer(std::string_view rawAddPlayerPayload) override {
        mOut.localPlayers.emplace_back(rawAddPlayerPayload);
    }
    void onLevelChunkCached(int32_t cacheIndex) override { mOut.levelChunks.push_back(cacheIndex); }
    void onSubChunkCached(int32_t cacheIndex) override { mOut.subChunks.push_back(cacheIndex); }
    void onConfigurationPacket(uint16_t packetId, std::string_view payload) override {
        mOut.configPackets.push_back(SerializedPacket{packetId, std::string(payload)});
    }
    void onGamePacket(uint16_t packetId, std::string_view payload) override {
        mOut.gamePackets.push_back(SerializedPacket{packetId, std::string(payload)});
    }
    void onLocalCameraPose(
        float offsetX,
        float offsetY,
        float offsetZ,
        float fov,
        bool /*hasView*/,
        float /*viewX*/,
        float /*viewY*/,
        float /*viewZ*/,
        float /*viewYaw*/,
        float /*viewPitch*/
    ) override {
        mOut.cameraOffsets.push_back({offsetX, offsetY, offsetZ, fov});
    }
    void onNextTick() override { ++mOut.nextTicks; }
    void onUnknownAction(std::string_view /*actionName*/, std::string_view /*payload*/) override {
        ++mOut.unknownActions;
    }

private:
    RecordedChunkEvents& mOut;
};

struct MoveEntitiesTestSink final : public IPlaybackActionSink {
    std::vector<EntityMoveSample> entityMoves;
    int                           nextTicks = 0;

    void onMoveEntities(std::span<EntityMoveSample const> samples) override {
        entityMoves.insert(entityMoves.end(), samples.begin(), samples.end());
    }
    void onNextTick() override { ++nextTicks; }
};

struct CapturedModRecord {
    uint32_t             flags{};
    int64_t              tick{};
    int64_t              actorRuntimeId{};
    uint32_t             channelVersion{};
    bool                 dataWasNull{};
    std::vector<uint8_t> bytes;
};

struct ChannelSink {
    std::vector<CapturedModRecord> records;
    int                            resetCount{0};
    ModDataRegistry const*         registry{nullptr};
    std::vector<bool>              catchingUpDuringCallback;

    static void onRecord(void* userData, PlaybackRecord const* record) {
        auto* sink = static_cast<ChannelSink*>(userData);
        if (!sink || !record) {
            return;
        }
        EXPECT_EQ(record->structSize, sizeof(PlaybackRecord));
        if (sink->registry != nullptr) {
            sink->catchingUpDuringCallback.push_back(sink->registry->isDeliveringLateJoinCatchUp());
        }
        CapturedModRecord captured;
        captured.flags          = record->flags;
        captured.tick           = record->tick;
        captured.actorRuntimeId = record->actorRuntimeId;
        captured.channelVersion = record->channelVersion;
        captured.dataWasNull    = (record->data == nullptr);
        if (record->size > 0 && record->data != nullptr) {
            captured.bytes.assign(record->data, record->data + record->size);
        }
        sink->records.push_back(std::move(captured));
    }

    static void onReset(void* userData) {
        auto* sink = static_cast<ChannelSink*>(userData);
        if (sink) {
            ++sink->resetCount;
        }
    }
};

[[nodiscard]] PlaybackSnapshotContext makeSampleChunkContext() {
    PlaybackSnapshotContext ctx{};
    ctx.dimensionId        = 1;
    ctx.dimensionMinHeight = 0;
    ctx.dimensionMaxHeight = 256;
    ctx.x                  = -42.5f;
    ctx.y                  = 71.25f;
    ctx.z                  = 128.75f;
    ctx.yaw                = -90.0f;
    ctx.pitch              = 15.5f;
    ctx.cameraOffsetX      = 0.0f;
    ctx.cameraOffsetY      = -0.25f;
    ctx.cameraOffsetZ      = 0.5f;
    ctx.fov                = 80.0f;
    ctx.hasView            = true;
    ctx.viewX              = 1.0f;
    ctx.viewY              = 2.0f;
    ctx.viewZ              = 3.0f;
    ctx.viewYaw            = 45.0f;
    ctx.viewPitch          = -5.0f;
    ctx.dimensionName      = "nether";
    return ctx;
}

[[nodiscard]] std::string buildSampleChunkBytes(PlaybackSnapshotContext const& ctx) {
    PlaybackChunkWriter writer;
    writer.writeHeader();
    writer.startSnapshot();
    writer.writeSnapshotContext(ctx);
    writer.writeCreateLocalPlayer(std::string_view("\x01\x02\x03\x04", 4));
    writer.writeConfigurationPacket(PacketIds::StartGame, "start_payload");
    writer.writeConfigurationPacket(PacketIds::ItemRegistryPacket, "items_payload");
    writer.writeLevelChunkCached(0);
    writer.writeLevelChunkCached(7);
    writer.writeSubChunkCached(42);
    writer.endSnapshot();

    writer.writeGamePacket(PacketIds::UpdateBlock, "block_delta");
    writer.writeGamePacket(PacketIds::LevelSoundEvent, "sound_delta");
    writer.writeLocalCameraOffset(0.1f, -0.2f, 0.3f, 82.5f);
    writer.writeNextTick();

    writer.writeGamePacket(PacketIds::SetActorData, "actor_data");
    writer.writeNextTick();
    return writer.popBuffer();
}

void writeMultiChunkTestArchive(std::filesystem::path const& archivePath) {
    PlaybackSnapshotContext initialCtx{};
    initialCtx.dimensionId        = 0;
    initialCtx.dimensionMinHeight = -64;
    initialCtx.dimensionMaxHeight = 320;
    initialCtx.x                  = 10.0f;
    initialCtx.y                  = 70.0f;
    initialCtx.z                  = -20.0f;
    initialCtx.yaw                = 45.0f;
    initialCtx.pitch              = 10.0f;
    initialCtx.cameraOffsetX      = 0.0f;
    initialCtx.cameraOffsetY      = 0.0f;
    initialCtx.cameraOffsetZ      = 0.0f;
    initialCtx.fov                = 75.0f;
    initialCtx.hasView            = false;
    initialCtx.dimensionName      = "overworld";

    PlaybackArchiveWriter writer;
    writer.begin(
        PlaybackArchiveWriteOptions{
            .displayName     = "Unit Test Archive",
            .gameVersion     = "1.26.60",
            .protocolVersion = 800,
            .ticksPerChunk   = 5,
        },
        initialCtx
    );
    EXPECT_TRUE(writer.isActive());

    writer.recordPacket(PacketIds::ItemRegistryPacket, "item_registry_v1");
    writer.recordPacket(PacketIds::ItemRegistryPacket, "item_registry_v2");
    writer.recordPacket(PacketIds::UpdateSoftEnum, "soft_enum_old");
    writer.recordPacket(PacketIds::AvailableCommands, "available_commands_new");
    writer.recordPacket(PacketIds::CraftingData, "crafting_seq_1");
    writer.recordPacket(PacketIds::CraftingData, "crafting_seq_2");

    writer.recordPacket(PacketIds::FullChunkData, "level_chunk_alpha");
    writer.recordPacket(PacketIds::FullChunkData, "level_chunk_alpha");
    writer.recordPacket(PacketIds::FullChunkData, "level_chunk_beta");
    writer.recordPacket(PacketIds::SubChunkPacket, "sub_chunk_one");
    writer.recordPacket(PacketIds::SubChunkPacket, "sub_chunk_one");
    writer.recordPacket(PacketIds::SubChunkPacket, "sub_chunk_two");
    EXPECT_EQ(writer.levelChunkCacheCount(), 2u);
    EXPECT_EQ(writer.subChunkCacheCount(), 2u);

    writer.recordCreateLocalPlayer("local_player_payload");

    for (int tick = 0; tick < 12; ++tick) {
        writer.recordPacket(PacketIds::UpdateBlock, "block_tick_" + std::to_string(tick));
        if (tick % 3 == 0) {
            writer.recordPacket(PacketIds::SetActorData, "actor_tick_" + std::to_string(tick));
        }
        writer.updatePlayerPose(
            10.0f + static_cast<float>(tick),
            70.0f,
            -20.0f,
            45.0f + static_cast<float>(tick),
            10.0f,
            75.0f + static_cast<float>(tick) * 0.5f,
            0.1f * static_cast<float>(tick),
            1.5f,
            -0.25f
        );
        writer.recordTick();
    }
    EXPECT_EQ(writer.totalTicks(), 12);

    std::string err;
    ASSERT_TRUE(writer.finishAndSave(archivePath, &err));
    EXPECT_FALSE(writer.isActive());
}

[[nodiscard]] PlaybackChannelDesc
makeChannelDesc(uint32_t kind, uint32_t version, char const* name, ChannelSink& sink) {
    PlaybackChannelDesc desc{};
    desc.structSize = sizeof(PlaybackChannelDesc);
    desc.kind       = kind;
    desc.version    = version;
    desc.name       = name;
    desc.userData   = &sink;
    desc.onRecord   = &ChannelSink::onRecord;
    desc.onReset    = &ChannelSink::onReset;
    return desc;
}

TEST(PersistentChunkCodecTest, PersistentSectionAdmission) {
    auto const bottom = planPersistentSection(2, -4, -1, 2, -1, -4, 20, true, false, false);
    ASSERT_TRUE(bottom);
    EXPECT_EQ(bottom->absoluteY, -4);
    EXPECT_EQ(bottom->offsetY, 0);
    EXPECT_FALSE(bottom->allAir);
    auto const top = planPersistentSection(2, 19, -1, 2, -1, -4, 20, false, true, false);
    ASSERT_TRUE(top);
    EXPECT_EQ(top->absoluteY, 19);
    EXPECT_EQ(top->offsetY, 23);
    EXPECT_TRUE(top->allAir);

    EXPECT_FALSE(planPersistentSection(3, 0, -1, 2, -1, -4, 20, true, false, false));
    EXPECT_FALSE(planPersistentSection(2, 0, -2, 2, -1, -4, 20, true, false, false));
    EXPECT_FALSE(planPersistentSection(2, -5, -1, 2, -1, -4, 20, true, false, false));
    EXPECT_FALSE(planPersistentSection(2, 20, -1, 2, -1, -4, 20, false, true, false));
    EXPECT_FALSE(planPersistentSection(2, 0, -1, 2, -1, -4, 20, true, false, true));
    EXPECT_FALSE(planPersistentSection(2, 0, -1, 2, -1, -4, 20, false, false, false));

    EXPECT_TRUE(planPersistentSection(0, 32767, 0, 0, 0, 32640, 32769, true, false, false));
    EXPECT_FALSE(planPersistentSection(0, 32768, 0, 0, 0, 32768, 32769, true, false, false));
    EXPECT_FALSE(planPersistentSection(0, -32769, 0, 0, 0, -32769, 0, true, false, false));
    EXPECT_FALSE(planPersistentSection(0, 124, 0, 0, 0, -4, 125, true, false, false));

    EXPECT_FALSE(persistentSectionBytesValid(false, {}));
    EXPECT_TRUE(persistentSectionBytesValid(false, "section"));
    EXPECT_TRUE(persistentSectionBytesValid(true, {}));
    EXPECT_TRUE(persistentSectionBytesValid(true, "entities"));
}

TEST(PersistentChunkCodecTest, PersistentArmorOrderAndCapture) {
    using Slot   = PersistentItemSlotKind;
    using Action = PersistentItemCaptureAction;
    constexpr std::array expected{Slot::ArmorHead, Slot::ArmorChest, Slot::ArmorLegs, Slot::ArmorFeet, Slot::ArmorBody};
    EXPECT_EQ(kPersistentArmorSlots, expected);
    EXPECT_EQ(planPersistentItemCapture(false, {}), Action::EmitEmpty);
    EXPECT_EQ(planPersistentItemCapture(false, "stale"), Action::EmitEmpty);
    EXPECT_EQ(planPersistentItemCapture(true, {}), Action::Invalid);
    EXPECT_EQ(planPersistentItemCapture(true, "nbt"), Action::EmitNonEmpty);
}

TEST(PersistentChunkCodecTest, PersistentBlockWireLimits) {
    EXPECT_FALSE(persistentUsesSignedBlockY(943));
    EXPECT_TRUE(persistentUsesSignedBlockY(944));
    EXPECT_TRUE(persistentUsesSignedBlockY(945));
    EXPECT_TRUE(persistentBlockBatchValid(0, 0));
    EXPECT_TRUE(persistentBlockBatchValid(4096, std::nullopt));
    EXPECT_FALSE(persistentBlockBatchValid(4097, std::nullopt));
    EXPECT_TRUE(persistentBlockBatchValid(4096, 4096 * 7));
    EXPECT_FALSE(persistentBlockBatchValid(4096, 4096 * 7 - 1));
    EXPECT_FALSE(persistentBlockBatchValid(4097, 4097 * 7));
    EXPECT_FALSE(persistentBlockRecordable(false, "nbt"));
    EXPECT_FALSE(persistentBlockRecordable(true, {}));
    EXPECT_TRUE(persistentBlockRecordable(true, "nbt"));
}

TEST(PersistentChunkCodecTest, PersistentRuntimeFallback) {
    using Lookup = PersistentRuntimeLookup;
    EXPECT_EQ(planPersistentRuntimeLookup(true, true, 1, 0, false, false, false), Lookup::PaletteHash);
    EXPECT_EQ(planPersistentRuntimeLookup(true, true, 1, 2, true, false, true), Lookup::ScanHash);
    EXPECT_EQ(planPersistentRuntimeLookup(true, true, 1, 2, true, false, false), Lookup::Skip);

    // Unknown mode tries the palette before treating an in-range ID as an index.
    EXPECT_EQ(planPersistentRuntimeLookup(false, false, 1, 2, false, false, true), Lookup::PaletteHash);
    EXPECT_EQ(planPersistentRuntimeLookup(false, false, 1, 2, true, false, true), Lookup::Sequential);
    EXPECT_EQ(planPersistentRuntimeLookup(false, false, 1, 2, true, true, true), Lookup::ScanHash);

    EXPECT_EQ(planPersistentRuntimeLookup(false, true, 1, 2, false, false, true), Lookup::Sequential);
    EXPECT_EQ(planPersistentRuntimeLookup(false, true, 1, 2, false, true, true), Lookup::ScanHash);
    EXPECT_EQ(planPersistentRuntimeLookup(false, true, 2, 2, false, false, true), Lookup::ScanHash);
    EXPECT_EQ(planPersistentRuntimeLookup(false, true, 2, 2, false, false, false), Lookup::Skip);
    EXPECT_EQ(planPersistentRuntimeLookup(false, true, 0, 0, false, false, true), Lookup::Skip);
}

// --- ChunkCacheCodec tests ---

TEST(ChunkCacheCodecTest, RoundTripsEmptyPayloadList) {
    std::string              compressed;
    std::vector<std::string> decoded = {"stale"};

    EXPECT_TRUE(encodeChunkCache({}, compressed));
    EXPECT_FALSE(compressed.empty());
    EXPECT_TRUE(decodeChunkCache(asBytes(compressed), decoded));
    EXPECT_TRUE(decoded.empty());
}

TEST(ChunkCacheCodecTest, RoundTripsSmallSinglePayloads) {
    for (std::string_view sample :
         {std::string_view{"a"}, std::string_view{"xyz"}, std::string_view{"hello snappy!"}}) {
        std::string              compressed;
        std::vector<std::string> decoded;

        EXPECT_TRUE(encodeChunkCache({std::string(sample)}, compressed));
        EXPECT_TRUE(decodeChunkCache(asBytes(compressed), decoded));
        ASSERT_EQ(decoded.size(), 1u);
        EXPECT_EQ(decoded[0], sample);
    }
}

TEST(ChunkCacheCodecTest, RoundTripsLargeRepetitiveAndRandomPayloads) {
    std::string const blockA = "MinecraftBedrockSubChunkPalette_RepeatedPattern_0123456789ABCDEF";
    std::string       large;
    large.reserve(140u * 1024u);
    for (int i = 0; i < 1400; ++i) {
        large.append(blockA);
    }
    large.append(std::string(32768, '\x5A'));
    large.append(makePseudoRandomBytes(20480, 0x0F0F0F0Fu));
    ASSERT_GE(large.size(), 128u * 1024u);

    std::vector<std::string> const inputs = {large, blockA, ""};
    std::string                    compressed;
    std::vector<std::string>       decoded;

    EXPECT_TRUE(encodeChunkCache(inputs, compressed));
    EXPECT_TRUE(decodeChunkCache(asBytes(compressed), decoded));
    EXPECT_TRUE(decoded == inputs);
}

TEST(ChunkCacheCodecTest, RejectsDecodeWhenUncompressedSizeExceedsCap) {
    std::string const blockA = "MinecraftBedrockSubChunkPalette_RepeatedPattern_0123456789ABCDEF";
    std::string       large;
    large.reserve(140u * 1024u);
    for (int i = 0; i < 1400; ++i) {
        large.append(blockA);
    }
    large.append(std::string(32768, '\x5A'));
    large.append(makePseudoRandomBytes(20480, 0x0F0F0F0Fu));

    std::vector<std::string> const inputs     = {large, blockA, ""};
    std::size_t const              packedSize = (4u + large.size()) + (4u + blockA.size()) + (4u + 0u);

    std::string compressed;
    ASSERT_TRUE(encodeChunkCache(inputs, compressed));

    std::vector<std::string> capped = {"stale"};
    EXPECT_FALSE(decodeChunkCache(asBytes(compressed), capped, packedSize - 1));
    EXPECT_TRUE(capped.empty());
}

TEST(ChunkCacheCodecTest, RejectsMalformedAndTruncatedStreams) {
    std::vector<std::string> decoded = {"stale"};
    EXPECT_FALSE(decodeChunkCache({}, decoded));
    EXPECT_TRUE(decoded.empty());

    uint8_t const badVarint[] = {0x80, 0x80, 0x80, 0x80, 0x80};
    EXPECT_FALSE(decodeChunkCache(badVarint, decoded));

    uint8_t const truncatedLit[] = {0x0A, 0x08, 'a', 'b'};
    EXPECT_FALSE(decodeChunkCache(truncatedLit, decoded));

    uint8_t const zeroOffsetCopy[] = {0x08, 0x00, 'a', 0x01, 0x00};
    EXPECT_FALSE(decodeChunkCache(zeroOffsetCopy, decoded));

    uint8_t const oobOffsetCopy[] = {0x08, 0x00, 'a', 0x01, 0x05};
    EXPECT_FALSE(decodeChunkCache(oobOffsetCopy, decoded));

    uint8_t const badSnappy[] = {0x10, 0x01, 0x01};
    EXPECT_FALSE(decodeChunkCache(badSnappy, decoded));

    uint8_t const shortPackedSnappy[] = {0x02, 0x04, 0x01, 0x00};
    EXPECT_FALSE(decodeChunkCache(shortPackedSnappy, decoded));

    uint8_t const truncatedEntrySnappy[] = {0x05, 0x10, 0x63, 0x00, 0x00, 0x00, 0xAA};
    EXPECT_FALSE(decodeChunkCache(truncatedEntrySnappy, decoded));
}

// --- PlaybackChunkCodec tests ---

TEST(PlaybackChunkCodecTest, ChecksPayloadLengthBoundaries) {
    constexpr uint64_t begin     = 17;
    constexpr uint64_t maxLength = std::numeric_limits<uint32_t>::max();
    EXPECT_EQ(detail::checkedChunkPayloadLength(begin, begin), 0u);
    EXPECT_EQ(detail::checkedChunkPayloadLength(begin, begin + maxLength), maxLength);
    EXPECT_THROW(detail::checkedChunkPayloadLength(begin, begin + maxLength + 1), std::overflow_error);
    EXPECT_THROW(detail::checkedChunkPayloadLength(begin, begin - 1), std::overflow_error);
}

TEST(PlaybackChunkCodecTest, PreservesWriterStateAfterTruncatedLengthFields) {
    PlaybackChunkWriter writer;
    writer.startSnapshot();
    writer.stream().clear();
    EXPECT_THROW(writer.endSnapshot(), std::overflow_error);
    EXPECT_TRUE(writer.stream().view().empty());
    writer.stream().writeUnsignedInt(0);
    writer.endSnapshot();

    writer.startAction(ActionNames::CreateLocalPlayer);
    auto const saved = writer.stream();
    writer.stream().clear();
    EXPECT_THROW(writer.finishAction(ActionNames::CreateLocalPlayer), std::overflow_error);
    EXPECT_TRUE(writer.stream().view().empty());
    writer.stream() = saved;
    writer.finishAction(ActionNames::CreateLocalPlayer);
}

TEST(PlaybackChunkCodecTest, RoundTripsBackfilledSnapshotAndActionLengths) {
    PlaybackChunkWriter writer;
    writer.startSnapshot();
    writer.writeCreateLocalPlayer("abc");
    writer.endSnapshot();

    ByteBuffer frames(writer.stream().view());
    EXPECT_EQ(frames.getUnsignedInt().value(), 8u);
    ASSERT_TRUE(frames.getUnsignedVarInt());
    EXPECT_EQ(frames.getUnsignedInt().value(), 3u);

    auto const          bytes = writer.popBuffer();
    PlaybackChunkReader reader;
    RecordedChunkEvents events;
    RecordingActionSink sink(events);
    ASSERT_TRUE(reader.open(bytes));
    EXPECT_EQ(reader.snapshotSize(), 8u);
    ASSERT_TRUE(reader.readSnapshot(sink));
    ASSERT_EQ(events.localPlayers.size(), 1u);
    EXPECT_EQ(events.localPlayers.front(), "abc");
}

TEST(PlaybackChunkCodecTest, DegradedDimensionRangeExtendsLegacyContextOnlyWhenTrue) {
    PlaybackSnapshotContext context{};
    context.dimensionId        = 7;
    context.dimensionMinHeight = -64;
    context.dimensionMaxHeight = 320;
    context.dimensionName      = "custom";

    // Version 1, dimension 7, bounds [-64, 320], 14 zero floats, hasView=false, then the name.
    std::string const legacy = std::string("\x02\x0e\x7f\x80\x05", 5) + std::string(57, '\0') + '\x06' + "custom";
    for (bool degraded : {false, true}) {
        context.degradedDimensionRange = degraded;
        ByteBuffer encoded;
        writeSnapshotContext(encoded, context);
        auto const expected = degraded ? legacy + '\x01' : legacy;
        EXPECT_EQ(encoded.view(), expected);

        ByteBuffer              input(encoded.view());
        PlaybackSnapshotContext decoded;
        decoded.degradedDimensionRange = !degraded;
        ASSERT_TRUE(readSnapshotContext(input, decoded));
        EXPECT_TRUE(decoded == context);

        auto const          bytes = buildSampleChunkBytes(context);
        PlaybackChunkReader reader;
        ASSERT_TRUE(reader.open(bytes));
        PlaybackSnapshotContext snapshot;
        ASSERT_TRUE(reader.readSnapshotContextOnly(snapshot));
        EXPECT_TRUE(snapshot == context);
        RecordedChunkEvents events;
        RecordingActionSink sink(events);
        ASSERT_TRUE(reader.readSnapshot(sink));
        ASSERT_EQ(events.contexts.size(), 1u);
        EXPECT_TRUE(events.contexts.front() == context);
    }
}

TEST(PlaybackChunkCodecTest, RoundTripsSnapshotContextAndPackets) {
    PlaybackSnapshotContext const expectedCtx = makeSampleChunkContext();
    std::string const             chunkBytes  = buildSampleChunkBytes(expectedCtx);

    ASSERT_GE(chunkBytes.size(), 5u);
    EXPECT_EQ(static_cast<uint8_t>(chunkBytes[0]), 0x84u);
    EXPECT_EQ(static_cast<uint8_t>(chunkBytes[1]), 0xC1u);
    EXPECT_EQ(static_cast<uint8_t>(chunkBytes[2]), 0xE2u);
    EXPECT_EQ(static_cast<uint8_t>(chunkBytes[3]), 0xC4u);
    EXPECT_EQ(static_cast<uint8_t>(chunkBytes[4]), 0x09u);

    PlaybackChunkReader reader;
    std::string         err;
    ASSERT_TRUE(reader.open(chunkBytes, &err));
    EXPECT_TRUE(reader.isOpen());
    EXPECT_GT(reader.snapshotSize(), 0u);

    PlaybackSnapshotContext contextOnly;
    EXPECT_TRUE(reader.readSnapshotContextOnly(contextOnly));
    EXPECT_TRUE(contextOnly == expectedCtx);

    RecordedChunkEvents snapEvents;
    RecordingActionSink snapSink(snapEvents);
    ASSERT_TRUE(reader.readSnapshot(snapSink, &err));
    EXPECT_EQ(snapEvents.snapshotBegins, 1);
    EXPECT_EQ(snapEvents.snapshotEnds, 1);
    ASSERT_EQ(snapEvents.contexts.size(), 1u);
    EXPECT_TRUE(snapEvents.contexts[0] == expectedCtx);
    ASSERT_EQ(snapEvents.localPlayers.size(), 1u);
    EXPECT_EQ(snapEvents.localPlayers[0], std::string("\x01\x02\x03\x04", 4));
    ASSERT_EQ(snapEvents.configPackets.size(), 2u);
    EXPECT_EQ(snapEvents.configPackets[0].packetId, PacketIds::StartGame);
    EXPECT_EQ(snapEvents.configPackets[0].payload, "start_payload");
    EXPECT_EQ(snapEvents.configPackets[1].packetId, PacketIds::ItemRegistryPacket);
    EXPECT_EQ(snapEvents.configPackets[1].payload, "items_payload");
    EXPECT_TRUE(snapEvents.levelChunks == (std::vector<int32_t>{0, 7}));
    EXPECT_TRUE(snapEvents.subChunks == (std::vector<int32_t>{42}));
    EXPECT_EQ(snapEvents.unknownActions, 0);
}

TEST(PlaybackChunkCodecTest, ReadsTicksAndRewindsTimeline) {
    std::string const   chunkBytes = buildSampleChunkBytes(makeSampleChunkContext());
    PlaybackChunkReader reader;
    std::string         err;
    ASSERT_TRUE(reader.open(chunkBytes, &err));

    RecordedChunkEvents snapEvents;
    RecordingActionSink snapSink(snapEvents);
    ASSERT_TRUE(reader.readSnapshot(snapSink, &err));

    RecordedChunkEvents tick1Events;
    RecordingActionSink tick1Sink(tick1Events);
    bool                reachedEnd = false;
    ASSERT_TRUE(reader.readUntilNextTick(tick1Sink, reachedEnd, &err));
    EXPECT_FALSE(reachedEnd);
    EXPECT_EQ(tick1Events.nextTicks, 1);
    ASSERT_EQ(tick1Events.gamePackets.size(), 2u);
    EXPECT_EQ(tick1Events.gamePackets[0].packetId, PacketIds::UpdateBlock);
    EXPECT_EQ(tick1Events.gamePackets[0].payload, "block_delta");
    EXPECT_EQ(tick1Events.gamePackets[1].packetId, PacketIds::LevelSoundEvent);
    EXPECT_EQ(tick1Events.gamePackets[1].payload, "sound_delta");
    ASSERT_EQ(tick1Events.cameraOffsets.size(), 1u);
    EXPECT_NEAR(tick1Events.cameraOffsets[0].x, 0.1f, 1e-6f);
    EXPECT_NEAR(tick1Events.cameraOffsets[0].y, -0.2f, 1e-6f);
    EXPECT_NEAR(tick1Events.cameraOffsets[0].z, 0.3f, 1e-6f);
    EXPECT_NEAR(tick1Events.cameraOffsets[0].fov, 82.5f, 1e-6f);

    RecordedChunkEvents tick2Events;
    RecordingActionSink tick2Sink(tick2Events);
    ASSERT_TRUE(reader.readUntilNextTick(tick2Sink, reachedEnd, &err));
    EXPECT_FALSE(reachedEnd);
    EXPECT_EQ(tick2Events.nextTicks, 1);
    ASSERT_EQ(tick2Events.gamePackets.size(), 1u);
    EXPECT_EQ(tick2Events.gamePackets[0].packetId, PacketIds::SetActorData);
    EXPECT_EQ(tick2Events.gamePackets[0].payload, "actor_data");

    RecordedChunkEvents eofEvents;
    RecordingActionSink eofSink(eofEvents);
    EXPECT_TRUE(reader.readUntilNextTick(eofSink, reachedEnd, &err));
    EXPECT_TRUE(reachedEnd);

    reader.rewindTimeline();
    RecordedChunkEvents rewoundEvents;
    RecordingActionSink rewoundSink(rewoundEvents);
    reachedEnd = false;
    ASSERT_TRUE(reader.readUntilNextTick(rewoundSink, reachedEnd, &err));
    EXPECT_FALSE(reachedEnd);
    EXPECT_EQ(rewoundEvents.nextTicks, 1);
    EXPECT_TRUE(rewoundEvents.gamePackets == tick1Events.gamePackets);
}

TEST(PlaybackChunkCodecTest, RejectsInvalidMagicAndTruncatedChunk) {
    std::string const   chunkBytes = buildSampleChunkBytes(makeSampleChunkContext());
    PlaybackChunkReader badReader;
    std::string         err;

    EXPECT_FALSE(badReader.open("BADMAGIC", &err));
    EXPECT_FALSE(badReader.open(chunkBytes.substr(0, 8), &err));
}

TEST(PlaybackChunkCodecTest, DecodesMoveEntitiesV2Batch) {
    PlaybackSnapshotContext ctx{};
    ctx.dimensionId   = 0;
    ctx.dimensionName = "overworld";

    PlaybackChunkWriter writer;
    writer.writeHeader();
    writer.startSnapshot();
    writer.writeSnapshotContext(ctx);
    writer.endSnapshot();

    writer.startAction(ActionNames::MoveEntities);
    writer.stream().writeVarInt(0);
    writer.stream().writeVarInt(2);

    writer.stream().writeVarInt64(1001);
    writer.stream().writeFloat(12.5f);
    writer.stream().writeFloat(64.25f);
    writer.stream().writeFloat(-8.75f);
    writer.stream().writeFloat(-15.0f);
    writer.stream().writeFloat(90.5f);
    writer.stream().writeFloat(92.0f);
    writer.stream().writeFloat(88.5f);
    writer.stream().writeBool(true);

    writer.stream().writeVarInt64(-2002);
    writer.stream().writeFloat(-1.0f);
    writer.stream().writeFloat(128.0f);
    writer.stream().writeFloat(256.5f);
    writer.stream().writeFloat(45.0f);
    writer.stream().writeFloat(-180.0f);
    writer.stream().writeFloat(-175.0f);
    writer.stream().writeFloat(-170.0f);
    writer.stream().writeBool(false);

    writer.finishAction(ActionNames::MoveEntities);
    writer.writeNextTick();

    PlaybackChunkReader reader;
    std::string         err;
    ASSERT_TRUE(reader.open(writer.popBuffer(), &err));

    MoveEntitiesTestSink snapSink;
    ASSERT_TRUE(reader.readSnapshot(snapSink, &err));

    MoveEntitiesTestSink tickSink;
    bool                 reachedEnd = false;
    ASSERT_TRUE(reader.readUntilNextTick(tickSink, reachedEnd, &err));
    EXPECT_FALSE(reachedEnd);
    EXPECT_EQ(tickSink.nextTicks, 1);
    ASSERT_EQ(tickSink.entityMoves.size(), 2u);

    auto const& m0 = tickSink.entityMoves[0];
    EXPECT_EQ(m0.actorUniqueId, 1001);
    EXPECT_NEAR(m0.x, 12.5f, 1e-6f);
    EXPECT_NEAR(m0.y, 64.25f, 1e-6f);
    EXPECT_NEAR(m0.z, -8.75f, 1e-6f);
    EXPECT_NEAR(m0.pitch, -15.0f, 1e-6f);
    EXPECT_NEAR(m0.yaw, 90.5f, 1e-6f);
    EXPECT_NEAR(m0.headYaw, 92.0f, 1e-6f);
    EXPECT_NEAR(m0.bodyYaw, 88.5f, 1e-6f);
    EXPECT_TRUE(m0.onGround);
    EXPECT_FALSE(m0.isPlayer);

    auto const& m1 = tickSink.entityMoves[1];
    EXPECT_EQ(m1.actorUniqueId, -2002);
    EXPECT_NEAR(m1.x, -1.0f, 1e-6f);
    EXPECT_NEAR(m1.y, 128.0f, 1e-6f);
    EXPECT_NEAR(m1.z, 256.5f, 1e-6f);
    EXPECT_NEAR(m1.pitch, 45.0f, 1e-6f);
    EXPECT_NEAR(m1.yaw, -180.0f, 1e-6f);
    EXPECT_NEAR(m1.headYaw, -175.0f, 1e-6f);
    EXPECT_NEAR(m1.bodyYaw, -170.0f, 1e-6f);
    EXPECT_FALSE(m1.onGround);
    EXPECT_FALSE(m1.isPlayer);
}

TEST(PlaybackChunkCodecTest, RejectsTruncatedMoveEntitiesV2Payload) {
    PlaybackSnapshotContext ctx{};
    ctx.dimensionId   = 0;
    ctx.dimensionName = "overworld";

    PlaybackChunkWriter badWriter;
    badWriter.writeHeader();
    badWriter.startSnapshot();
    badWriter.writeSnapshotContext(ctx);
    badWriter.endSnapshot();
    badWriter.startAction(ActionNames::MoveEntities);
    badWriter.stream().writeVarInt(0);
    badWriter.stream().writeVarInt(1);
    badWriter.stream().writeVarInt64(99);
    badWriter.stream().writeFloat(1.0f);
    badWriter.finishAction(ActionNames::MoveEntities);
    badWriter.writeNextTick();

    PlaybackChunkReader badReader;
    std::string         err;
    ASSERT_TRUE(badReader.open(badWriter.popBuffer(), &err));
    MoveEntitiesTestSink badSnapSink;
    ASSERT_TRUE(badReader.readSnapshot(badSnapSink, &err));
    MoveEntitiesTestSink badTickSink;
    bool                 reachedEnd = false;
    EXPECT_FALSE(badReader.readUntilNextTick(badTickSink, reachedEnd, &err));
}

TEST(PlaybackChunkCodecTest, DecodesLocalViewSamplesAndMemorySoundAndRejectsMalformed) {
    PlaybackSnapshotContext ctx{};
    ctx.dimensionId   = 0;
    ctx.dimensionName = "overworld";

    PlaybackChunkWriter writer;
    writer.writeHeader();
    writer.startSnapshot();
    writer.writeSnapshotContext(ctx);
    writer.endSnapshot();

    writer.startAction(ActionNames::LocalViewSamples);
    writer.stream().writeVarInt(2);
    writer.stream().writeFloat(0.25f);
    writer.stream().writeFloat(-12.5f);
    writer.stream().writeFloat(90.0f);
    writer.stream().writeFloat(0.75f);
    writer.stream().writeFloat(15.25f);
    writer.stream().writeFloat(-45.5f);
    writer.finishAction(ActionNames::LocalViewSamples);

    writer.startAction(ActionNames::MemorySound);
    writer.stream().writeUnsignedInt64(0xCAFEBABE12345678ULL);
    writer.stream().writeString("custom.sound.hit");
    writer.stream().writeBool(true);
    writer.stream().writeFloat(1.5f);
    writer.stream().writeFloat(24.0f);
    writer.stream().writeFloat(0.85f);
    writer.stream().writeFloat(1.1f);
    writer.stream().writeBool(false);
    writer.stream().writeBool(true);
    writer.finishAction(ActionNames::MemorySound);

    writer.writeNextTick();

    struct ViewAndSoundSink final : public IPlaybackActionSink {
        std::vector<LocalViewSample>   localViewSamples;
        std::vector<MemorySoundRecord> memorySounds;
        int                            nextTicks      = 0;
        int                            unknownActions = 0;

        void onLocalViewSamples(std::span<LocalViewSample const> samples) override {
            localViewSamples.insert(localViewSamples.end(), samples.begin(), samples.end());
        }
        void onMemorySound(MemorySoundRecord const& record) override { memorySounds.push_back(record); }
        void onNextTick() override { ++nextTicks; }
        void onUnknownAction(std::string_view, std::string_view) override { ++unknownActions; }
    };

    PlaybackChunkReader reader;
    std::string         err;
    ASSERT_TRUE(reader.open(writer.popBuffer(), &err)) << err;

    ViewAndSoundSink snapSink;
    ASSERT_TRUE(reader.readSnapshot(snapSink, &err)) << err;

    ViewAndSoundSink tickSink;
    bool             reachedEnd = false;
    ASSERT_TRUE(reader.readUntilNextTick(tickSink, reachedEnd, &err)) << err;
    EXPECT_FALSE(reachedEnd);
    EXPECT_EQ(tickSink.unknownActions, 0);
    EXPECT_EQ(tickSink.nextTicks, 1);

    ASSERT_EQ(tickSink.localViewSamples.size(), 2u);
    EXPECT_NEAR(tickSink.localViewSamples[0].fraction, 0.25f, 1e-6f);
    EXPECT_NEAR(tickSink.localViewSamples[0].pitch, -12.5f, 1e-6f);
    EXPECT_NEAR(tickSink.localViewSamples[0].yaw, 90.0f, 1e-6f);
    EXPECT_NEAR(tickSink.localViewSamples[1].fraction, 0.75f, 1e-6f);
    EXPECT_NEAR(tickSink.localViewSamples[1].pitch, 15.25f, 1e-6f);
    EXPECT_NEAR(tickSink.localViewSamples[1].yaw, -45.5f, 1e-6f);

    ASSERT_EQ(tickSink.memorySounds.size(), 1u);
    EXPECT_EQ(tickSink.memorySounds[0].contentHash, 0xCAFEBABE12345678ULL);
    EXPECT_EQ(tickSink.memorySounds[0].soundName, "custom.sound.hit");
    EXPECT_TRUE(tickSink.memorySounds[0].is3D);
    EXPECT_NEAR(tickSink.memorySounds[0].minDistance, 1.5f, 1e-6f);
    EXPECT_NEAR(tickSink.memorySounds[0].maxDistance, 24.0f, 1e-6f);
    EXPECT_NEAR(tickSink.memorySounds[0].volume, 0.85f, 1e-6f);
    EXPECT_NEAR(tickSink.memorySounds[0].pitch, 1.1f, 1e-6f);
    EXPECT_FALSE(tickSink.memorySounds[0].useLegacyMaxDistance);
    EXPECT_TRUE(tickSink.memorySounds[0].isTTS);

    // Reject truncated LocalViewSamples payload.
    PlaybackChunkWriter badViewWriter;
    badViewWriter.writeHeader();
    badViewWriter.startSnapshot();
    badViewWriter.writeSnapshotContext(ctx);
    badViewWriter.endSnapshot();
    badViewWriter.startAction(ActionNames::LocalViewSamples);
    badViewWriter.stream().writeVarInt(2);
    badViewWriter.stream().writeFloat(0.5f);
    badViewWriter.finishAction(ActionNames::LocalViewSamples);
    badViewWriter.writeNextTick();

    PlaybackChunkReader badViewReader;
    ASSERT_TRUE(badViewReader.open(badViewWriter.popBuffer(), &err)) << err;
    ViewAndSoundSink badSink;
    ASSERT_TRUE(badViewReader.readSnapshot(badSink, &err)) << err;
    EXPECT_FALSE(badViewReader.readUntilNextTick(badSink, reachedEnd, &err));

    // Reject truncated MemorySound payload.
    PlaybackChunkWriter badSoundWriter;
    badSoundWriter.writeHeader();
    badSoundWriter.startSnapshot();
    badSoundWriter.writeSnapshotContext(ctx);
    badSoundWriter.endSnapshot();
    badSoundWriter.startAction(ActionNames::MemorySound);
    badSoundWriter.stream().writeUnsignedInt64(42ULL);
    badSoundWriter.stream().writeString("truncated.sound");
    badSoundWriter.finishAction(ActionNames::MemorySound);
    badSoundWriter.writeNextTick();

    PlaybackChunkReader badSoundReader;
    ASSERT_TRUE(badSoundReader.open(badSoundWriter.popBuffer(), &err)) << err;
    ASSERT_TRUE(badSoundReader.readSnapshot(badSink, &err)) << err;
    EXPECT_FALSE(badSoundReader.readUntilNextTick(badSink, reachedEnd, &err));
}

TEST(PlaybackChunkCodecTest, DecodesModAndPersistentV1Actions) {
    PlaybackSnapshotContext ctx{};
    ctx.dimensionId   = 0;
    ctx.dimensionName = "overworld";

    std::vector<ModChannelDictEntry> const dictEntries = {
        ModChannelDictEntry{3u, 0u, 1u, "mod:channel_a"},
        ModChannelDictEntry{7u, 1u, 4u, "mod:channel_b"},
    };
    std::vector<ModDataEntry> const baselineEntries = {
        ModDataEntry{3u, true, 101, {0xAA, 0xBB}},
    };
    ModDataEntry const singleModEntry{
        7u,
        false,
        202,
        {0x10, 0x20, 0x30}
    };

    PersistentBlockUpdates blockUpdates;
    blockUpdates.dimensionId = 0;
    blockUpdates.entries.push_back(PersistentBlockUpdateEntry{-12, 72, 34, 1u, "block_state_nbt"});

    PersistentItemUpdates itemUpdates;
    itemUpdates.entries.push_back(
        PersistentItemUpdateEntry{5001, 6002ULL, PersistentItemSlotKind::ArmorHead, true, "helmet_nbt"}
    );

    PlaybackChunkWriter writer;
    writer.writeHeader();
    writer.startSnapshot();
    writer.writeSnapshotContext(ctx);

    writer.startAction(ActionNames::ModChannelDict);
    writeModChannelDict(writer.stream(), dictEntries);
    writer.finishAction(ActionNames::ModChannelDict);

    writer.startAction(ActionNames::ModStateBaseline);
    writeModStateBaseline(writer.stream(), baselineEntries);
    writer.finishAction(ActionNames::ModStateBaseline);

    writer.startAction(ActionNames::PersistentChunkCached);
    writer.stream().writeVarInt(5);
    writer.finishAction(ActionNames::PersistentChunkCached);
    writer.endSnapshot();

    writer.startAction(ActionNames::ModData);
    writeModData(writer.stream(), singleModEntry);
    writer.finishAction(ActionNames::ModData);

    writer.startAction(ActionNames::PersistentBlockUpdate);
    writePersistentBlockUpdates(writer.stream(), blockUpdates);
    writer.finishAction(ActionNames::PersistentBlockUpdate);

    writer.startAction(ActionNames::PersistentItemUpdate);
    writePersistentItemUpdates(writer.stream(), itemUpdates);
    writer.finishAction(ActionNames::PersistentItemUpdate);

    writer.writeNextTick();

    struct ModAndPersistentSink final : public IPlaybackActionSink {
        std::vector<ModChannelDictEntry>        modChannelDict;
        std::vector<ModDataEntry>               modStateBaselines;
        std::vector<ModDataEntry>               modDataEntries;
        std::vector<int32_t>                    persistentChunkIndices;
        std::vector<PersistentBlockUpdateEntry> persistentBlockUpdates;
        std::vector<PersistentItemUpdateEntry>  persistentItemUpdates;
        int                                     nextTicks      = 0;
        int                                     unknownActions = 0;

        void onModChannelDict(std::span<ModChannelDictEntry const> entries) override {
            modChannelDict.insert(modChannelDict.end(), entries.begin(), entries.end());
        }
        void onModStateBaseline(std::span<ModDataEntry const> entries) override {
            modStateBaselines.insert(modStateBaselines.end(), entries.begin(), entries.end());
        }
        void onModData(ModDataEntry const& entry) override { modDataEntries.push_back(entry); }
        void onPersistentChunkCached(int32_t cacheIndex) override { persistentChunkIndices.push_back(cacheIndex); }
        void onPersistentBlockUpdate(PersistentBlockUpdateEntry const& entry) override {
            persistentBlockUpdates.push_back(entry);
        }
        void onPersistentItemUpdate(PersistentItemUpdateEntry const& entry) override {
            persistentItemUpdates.push_back(entry);
        }
        void onNextTick() override { ++nextTicks; }
        void onUnknownAction(std::string_view, std::string_view) override { ++unknownActions; }
    };

    PlaybackChunkReader reader;
    std::string         err;
    ASSERT_TRUE(reader.open(writer.popBuffer(), &err)) << err;

    ModAndPersistentSink sink;
    ASSERT_TRUE(reader.readSnapshot(sink, &err)) << err;
    bool reachedEnd = false;
    ASSERT_TRUE(reader.readUntilNextTick(sink, reachedEnd, &err)) << err;
    EXPECT_FALSE(reachedEnd);
    EXPECT_EQ(sink.unknownActions, 0);
    EXPECT_EQ(sink.nextTicks, 1);

    EXPECT_EQ(sink.modChannelDict, dictEntries);
    EXPECT_EQ(sink.modStateBaselines, baselineEntries);
    ASSERT_EQ(sink.modDataEntries.size(), 1u);
    EXPECT_EQ(sink.modDataEntries[0], singleModEntry);
    EXPECT_EQ(sink.persistentChunkIndices, (std::vector<int32_t>{5}));
    EXPECT_EQ(sink.persistentBlockUpdates, blockUpdates.entries);
    EXPECT_EQ(sink.persistentItemUpdates, itemUpdates.entries);
}

// --- PlaybackArchive tests ---

TEST(PlaybackArchiveTest, DeduplicatesCachedChunksAndSplitsChunksOnSave) {
    testing::ScopedTempDir const temp;
    auto const archivePath = temp.child("roundtrip_test.playback");
    writeMultiChunkTestArchive(archivePath);

    std::string err;
    EXPECT_TRUE(playback::io::readEntry(archivePath, "chunk_0.bin", 1024u * 1024u, &err).has_value());
    EXPECT_TRUE(playback::io::readEntry(archivePath, "chunk_1.bin", 1024u * 1024u, &err).has_value());
    EXPECT_TRUE(playback::io::readEntry(archivePath, "chunk_2.bin", 1024u * 1024u, &err).has_value());
    EXPECT_FALSE(playback::io::readEntry(archivePath, "chunk_3.bin", 1024u * 1024u, nullptr).has_value());

    PlaybackArchiveReader reader;
    ASSERT_TRUE(reader.open(archivePath, &err));
    EXPECT_TRUE(reader.isOpen());
    EXPECT_EQ(reader.totalTicks(), 12);
    EXPECT_EQ(reader.meta().chunks.size(), 3u);
    EXPECT_EQ(reader.meta().chunks.at("chunk_0.bin").duration, 5);
    EXPECT_EQ(reader.meta().chunks.at("chunk_1.bin").duration, 5);
    EXPECT_EQ(reader.meta().chunks.at("chunk_2.bin").duration, 2);
}

TEST(PlaybackArchiveTest, LoadsSnapshotWithConfigPrecedenceAndCachedChunks) {
    testing::ScopedTempDir const temp;
    auto const archivePath = temp.child("roundtrip_test.playback");
    writeMultiChunkTestArchive(archivePath);

    PlaybackArchiveReader reader;
    std::string           err;
    ASSERT_TRUE(reader.open(archivePath, &err));

    std::vector<ReplayPacketEvent> snapPackets;
    PlaybackSnapshotContext        snapCtx{};
    ASSERT_TRUE(reader.loadChunkSnapshot(0, snapPackets, &snapCtx, &err));
    EXPECT_EQ(snapCtx.dimensionName, "overworld");

    bool                     hasItemRegV2   = false;
    bool                     hasItemRegV1   = false;
    bool                     hasSoftEnum    = false;
    bool                     hasAvailCmds   = false;
    bool                     hasLocalPlayer = false;
    std::vector<std::string> craftingPayloads;
    std::vector<std::string> levelChunkPayloads;
    std::vector<std::string> subChunkPayloads;

    for (auto const& pkt : snapPackets) {
        EXPECT_TRUE(pkt.isSnapshot);
        if (pkt.isLocalPlayer) {
            hasLocalPlayer = (pkt.payload == "local_player_payload");
        } else if (pkt.packetId == PacketIds::ItemRegistryPacket) {
            if (pkt.payload == "item_registry_v2") {
                hasItemRegV2 = true;
            }
            if (pkt.payload == "item_registry_v1") {
                hasItemRegV1 = true;
            }
        } else if (pkt.packetId == PacketIds::UpdateSoftEnum) {
            hasSoftEnum = true;
        } else if (pkt.packetId == PacketIds::AvailableCommands) {
            if (pkt.payload == "available_commands_new") {
                hasAvailCmds = true;
            }
        } else if (pkt.packetId == PacketIds::CraftingData) {
            craftingPayloads.push_back(pkt.payload);
        } else if (pkt.packetId == PacketIds::FullChunkData) {
            levelChunkPayloads.push_back(pkt.payload);
        } else if (pkt.packetId == PacketIds::SubChunkPacket) {
            subChunkPayloads.push_back(pkt.payload);
        }
    }

    EXPECT_TRUE(hasItemRegV2);
    EXPECT_FALSE(hasItemRegV1);
    EXPECT_FALSE(hasSoftEnum);
    EXPECT_TRUE(hasAvailCmds);
    EXPECT_TRUE(craftingPayloads == (std::vector<std::string>{"crafting_seq_1", "crafting_seq_2"}));
    EXPECT_TRUE(levelChunkPayloads == (std::vector<std::string>{"level_chunk_alpha", "level_chunk_beta"}));
    EXPECT_TRUE(subChunkPayloads == (std::vector<std::string>{"sub_chunk_one", "sub_chunk_two"}));
    EXPECT_TRUE(hasLocalPlayer);
}

TEST(PlaybackArchiveTest, StepsAcrossChunkBoundariesAndDetectsEof) {
    testing::ScopedTempDir const temp;
    auto const archivePath = temp.child("roundtrip_test.playback");
    writeMultiChunkTestArchive(archivePath);

    PlaybackArchiveReader reader;
    std::string           err;
    ASSERT_TRUE(reader.open(archivePath, &err));

    for (int expectedTick = 0; expectedTick < 12; ++expectedTick) {
        ReplayTickBatch batch;
        bool            reachedEnd = false;
        ASSERT_TRUE(reader.readNextTick(batch, reachedEnd, &err));
        EXPECT_FALSE(reachedEnd);
        EXPECT_EQ(batch.tickIndex, expectedTick);
        ASSERT_FALSE(batch.packets.empty());
        EXPECT_EQ(batch.packets[0].packetId, PacketIds::UpdateBlock);
        EXPECT_EQ(batch.packets[0].payload, "block_tick_" + std::to_string(expectedTick));
        if (expectedTick % 3 == 0) {
            ASSERT_EQ(batch.packets.size(), 2u);
            EXPECT_EQ(batch.packets[1].packetId, PacketIds::SetActorData);
            EXPECT_EQ(batch.packets[1].payload, "actor_tick_" + std::to_string(expectedTick));
        }
        ASSERT_TRUE(batch.localCamera.has_value());
        EXPECT_NEAR(batch.localCamera->viewX, 10.0f + static_cast<float>(expectedTick), 1e-5f);
        EXPECT_NEAR(batch.localCamera->fov, 75.0f + static_cast<float>(expectedTick) * 0.5f, 1e-5f);
    }

    ReplayTickBatch eofBatch;
    bool            reachedEnd = false;
    EXPECT_TRUE(reader.readNextTick(eofBatch, reachedEnd, &err));
    EXPECT_TRUE(reachedEnd);
}

TEST(PlaybackArchiveTest, SeeksForwardAndBackwardWithCatchUpPackets) {
    testing::ScopedTempDir const temp;
    auto const archivePath = temp.child("roundtrip_test.playback");
    writeMultiChunkTestArchive(archivePath);

    PlaybackArchiveReader reader;
    std::string           err;
    ASSERT_TRUE(reader.open(archivePath, &err));

    std::vector<ReplayPacketEvent> seekPackets;
    ASSERT_TRUE(reader.seekToTick(7, seekPackets, nullptr, &err));
    EXPECT_EQ(reader.currentTick(), 7);
    bool sawCatchup5 = false;
    bool sawCatchup6 = false;
    bool sawTick7    = false;
    for (auto const& pkt : seekPackets) {
        if (!pkt.isSnapshot && pkt.packetId == PacketIds::UpdateBlock) {
            if (pkt.payload == "block_tick_5") {
                sawCatchup5 = true;
            }
            if (pkt.payload == "block_tick_6") {
                sawCatchup6 = true;
            }
            if (pkt.payload == "block_tick_7") {
                sawTick7 = true;
            }
        }
    }
    EXPECT_TRUE(sawCatchup5);
    EXPECT_TRUE(sawCatchup6);
    EXPECT_FALSE(sawTick7);

    ReplayTickBatch tick7Batch;
    bool            reachedEnd = false;
    ASSERT_TRUE(reader.readNextTick(tick7Batch, reachedEnd, &err));
    EXPECT_FALSE(reachedEnd);
    EXPECT_EQ(tick7Batch.tickIndex, 7);
    ASSERT_FALSE(tick7Batch.packets.empty());
    EXPECT_EQ(tick7Batch.packets[0].payload, "block_tick_7");

    std::vector<ReplayPacketEvent> backSeekPackets;
    PlaybackSnapshotContext        backSeekCtx{};
    ASSERT_TRUE(reader.seekToTick(2, backSeekPackets, &backSeekCtx, &err));
    EXPECT_EQ(reader.currentTick(), 2);
    bool sawTick0Catchup = false;
    bool sawTick1Catchup = false;
    for (auto const& pkt : backSeekPackets) {
        if (!pkt.isSnapshot && pkt.packetId == PacketIds::UpdateBlock) {
            if (pkt.payload == "block_tick_0") {
                sawTick0Catchup = true;
            }
            if (pkt.payload == "block_tick_1") {
                sawTick1Catchup = true;
            }
        }
    }
    EXPECT_TRUE(sawTick0Catchup);
    EXPECT_TRUE(sawTick1Catchup);

    ReplayTickBatch tick2Batch;
    bool            backEnd = false;
    ASSERT_TRUE(reader.readNextTick(tick2Batch, backEnd, &err));
    EXPECT_FALSE(backEnd);
    EXPECT_EQ(tick2Batch.tickIndex, 2);
    ASSERT_FALSE(tick2Batch.packets.empty());
    EXPECT_EQ(tick2Batch.packets[0].payload, "block_tick_2");

    reader.close();
    EXPECT_FALSE(reader.isOpen());
}

TEST(PlaybackArchiveTest, OrdersPlayerListBeforeCreateLocalPlayerOnRollover) {
    testing::ScopedTempDir const temp;
    auto const archivePath = temp.child("rollover_order.playback");

    std::array<uint8_t, 16> const localUuid{
        0x41,
        0x42,
        0x43,
        0x44,
        0x45,
        0x46,
        0x47,
        0x48,
        0x89,
        0x4a,
        0x4b,
        0x4c,
        0x4d,
        0x4e,
        0x4f,
        0x50,
    };

    ByteBuffer plBuf;
    plBuf.writeUnsignedVarInt(1u);
    plBuf.writeByte(1u);
    plBuf.writeByte(0u);
    plBuf.write(localUuid.data(), localUuid.size());
    plBuf.writeVarInt64(kRecordedPlayerUniqueId);
    plBuf.writeString("LocalHero");
    plBuf.write("\xaa\xbb\xcc\xdd", 4);

    PlaybackArchiveWriteOptions opts;
    opts.displayName   = "RolloverOrder";
    opts.ticksPerChunk = 2;
    PlaybackSnapshotContext ctx{};
    PlaybackArchiveWriter   writer;
    writer.begin(opts, ctx);

    writer.recordPacket(PacketIds::PlayerList, std::move(plBuf.mBuffer));
    MinimalAddPlayerSpec spec;
    spec.uuid = localUuid;
    spec.name = "LocalHero";
    writer.recordCreateLocalPlayer(protocol::encodeMinimalAddPlayer(spec));

    writer.recordTick();
    writer.recordTick();
    writer.recordTick();

    std::string err;
    ASSERT_TRUE(writer.finishAndSave(archivePath, &err));

    PlaybackArchiveReader          reader;
    std::vector<ReplayPacketEvent> chunk1Pkts;
    ASSERT_TRUE(reader.open(archivePath, &err));
    ASSERT_TRUE(reader.loadChunkSnapshot(1, chunk1Pkts, nullptr, &err));

    int plIdx = -1;
    int apIdx = -1;
    for (int i = 0; i < static_cast<int>(chunk1Pkts.size()); ++i) {
        auto const pid = chunk1Pkts[static_cast<std::size_t>(i)].packetId;
        if (pid == PacketIds::PlayerList && plIdx < 0) {
            plIdx = i;
        }
        if (pid == PacketIds::AddPlayer && apIdx < 0) {
            apIdx = i;
        }
    }
    EXPECT_GE(plIdx, 0);
    EXPECT_GE(apIdx, 0);
    EXPECT_LT(plIdx, apIdx);
}

// --- PlaybackMeta & ReplayCompatibility tests ---

TEST(PlaybackMetaTest, RejectsInvalidChunkDurationsAndCumulativeOverflow) {
    constexpr int limit = (std::numeric_limits<int>::max)();
    PlaybackMeta  meta;
    meta.chunks.insert("chunk_0.bin", PlaybackChunkMeta{limit, false});
    auto json = nlohmann::ordered_json::parse(meta.toJson());
    EXPECT_NO_THROW(PlaybackMeta::fromJson(json.dump()));
    for (auto const& value : nlohmann::ordered_json::array({1.5, "1", -1, std::int64_t{limit} + 1})) {
        json["chunks"]["chunk_0.bin"]["duration"] = value;
        EXPECT_THROW(PlaybackMeta::fromJson(json.dump()), std::invalid_argument);
    }
    meta.chunks.insert("chunk_1.bin", PlaybackChunkMeta{1, false});
    EXPECT_THROW(PlaybackMeta::fromJson(meta.toJson()), std::invalid_argument);
}

TEST(ReplayChunkScheduleTest, ClearsPartialScheduleOnTimelineOverflow) {
    constexpr int               limit = (std::numeric_limits<int>::max)();
    replay::ReplayChunkSchedule schedule;
    schedule.load(
        {
            {limit - 1, false},
            {1,         true }
    },
        limit,
        {1}
    );
    ASSERT_EQ(schedule.chunkCount(), 2u);
    schedule.load(
        {
            {limit, false},
            {1,     true }
    },
        limit,
        {1}
    );
    EXPECT_TRUE(schedule.empty());
    EXPECT_EQ(schedule.totalTicks(), 0);
    EXPECT_TRUE(schedule.dimensionTransitionTicks().empty());
    EXPECT_FALSE(schedule.locateTick(0).valid);
}

TEST(PlaybackArchiveTest, RejectsTimelineOverflowAndClosesReader) {
    testing::ScopedTempDir const temp;
    auto const path = temp.child("overflow.playback");
    writeMultiChunkTestArchive(path);
    PlaybackArchiveReader reader;
    std::string           error;
    ASSERT_TRUE(reader.open(path, &error)) << error;
    PlaybackMeta meta;
    meta.chunks.insert("chunk_0.bin", PlaybackChunkMeta{(std::numeric_limits<int>::max)(), false});
    meta.chunks.insert("chunk_1.bin", PlaybackChunkMeta{1, false});
    ASSERT_TRUE(playback::io::replaceEntry(path, "metadata.json", meta.toJson(), error));
    error.clear();
    EXPECT_FALSE(reader.open(path, &error));
    EXPECT_FALSE(error.empty());
    EXPECT_FALSE(reader.isOpen());
    EXPECT_EQ(reader.chunkCount(), 0);
    EXPECT_EQ(reader.totalTicks(), 0);
}

TEST(PlaybackArchiveTest, FallsBackToLevelCacheOnlyForMissingSubCache) {
    using Status = playback::io::ZipEntryReadStatus;
    PlaybackChunkWriter writer;
    writer.writeHeader();
    writer.startSnapshot();
    writer.writeSubChunkCached(0);
    writer.endSnapshot();
    writer.writeLevelChunkCached(0);
    writer.writeNextTick();
    PlaybackMeta meta;
    meta.chunks.insert("chunk_0.bin", PlaybackChunkMeta{1, false});
    std::string cache, error;
    ASSERT_TRUE(encodeChunkCache({"level-only"}, cache));
    auto const chunk = writer.popBuffer();
    constexpr auto sub = "sub_chunk_caches/0.bin";

    for (auto status : {Status::NotFound, Status::Error, Status::TooLarge}) {
        testing::ScopedTempDir const temp;
        auto const path = temp.child("cache.playback");
        ASSERT_TRUE(archive::replaceEntry(path, "metadata.json", meta.toJson(), error));
        ASSERT_TRUE(archive::replaceEntry(path, "chunk_0.bin", chunk, error));
        ASSERT_TRUE(archive::replaceEntry(path, "level_chunk_caches/0.bin", cache, error));
        if (status != Status::NotFound) {
            ASSERT_TRUE(archive::replaceEntry(path, sub, cache, error));
            // Change only the last central directory record: an unsupported compression method
            // fails on open, and an oversized declared length fails before allocating the buffer.
            std::fstream file(path, std::ios::binary | std::ios::in | std::ios::out);
            std::string const bytes{std::istreambuf_iterator<char>(file), {}};
            auto const record = bytes.rfind("PK\x01\x02");
            ASSERT_NE(record, std::string::npos);
            ASSERT_EQ(bytes.substr(record + 46, std::strlen(sub)), sub);
            if (status == Status::Error) {
                file.seekp(static_cast<std::streamoff>(record + 10));
                file.write("\xfe\x7f", 2);
            } else {
                file.seekp(static_cast<std::streamoff>(record + 24));
                file.write("\x01\x00\x00\x10", 4); // 256 MiB + 1
            }
            ASSERT_TRUE(file.good());
        }
        auto const result = archive::readEntryDetailed(path, sub, kMaxArchiveChunkOrCacheBytes);
        ASSERT_EQ(result.status, status);
        PlaybackArchiveReader reader;
        ASSERT_TRUE(reader.open(path, &error)) << error;
        ReplaySnapshotBatch snapshot;
        error.clear();
        bool const loaded = reader.loadChunkSnapshot(0, snapshot, &error);
        if (status == Status::NotFound) {
            ASSERT_TRUE(loaded) << error;
            ASSERT_EQ(snapshot.packets.size(), 1u);
            EXPECT_EQ(snapshot.packets.front().payload, "level-only");
        } else {
            EXPECT_FALSE(loaded);
            EXPECT_FALSE(error.empty());
            EXPECT_TRUE(snapshot.packets.empty());
            EXPECT_EQ(error, result.error);
        }
        // The timeline can reuse the original level slice only if the snapshot read it.
        ASSERT_TRUE(std::filesystem::remove(path));
        std::string updated;
        ASSERT_TRUE(encodeChunkCache({"updated"}, updated));
        ASSERT_TRUE(archive::replaceEntry(path, "level_chunk_caches/0.bin", updated, error));
        ReplayTickBatch tick;
        bool end = false;
        ASSERT_TRUE(reader.readNextTick(tick, end, &error)) << error;
        ASSERT_EQ(tick.packets.size(), 1u);
        EXPECT_EQ(tick.packets.front().payload, status == Status::NotFound ? "level-only" : "updated");
    }
}

TEST(PlaybackMetaTest, RoundTripsJsonAndReadsHostVersions) {
    auto& ctx = game::activeContext();
    struct RestoreVersions {
        game::Context& ctx;
        std::string version = game::system::gameVersion(ctx);
        game::fake::RecordingInputs inputs = game::fake::recordingInputs(ctx);
        ~RestoreVersions() {
            game::fake::setGameVersion(ctx, std::move(version));
            game::fake::setRecordingInputs(ctx, std::move(inputs));
        }
    } restore{ctx};
    game::fake::setGameVersion(ctx, "1.26.60");
    game::fake::setRecordingInputs(ctx, {.protocolVersion = 944});

    auto meta = makeSampleMeta("Showcase", "1.26.60", 944);
    meta.chunks.insert("chunk_0.bin", PlaybackChunkMeta{120, false});
    meta.chunks.insert("chunk_1.bin", PlaybackChunkMeta{80, true});

    PlaybackMeta const parsed = PlaybackMeta::fromJson(meta.toJson());
    EXPECT_EQ(parsed.schemaVersion, PlaybackMeta::SchemaVersion);
    EXPECT_EQ(parsed.replayUuid, meta.replayUuid);
    EXPECT_EQ(parsed.name, "Showcase");
    EXPECT_EQ(parsed.worldName, "TestWorld");
    EXPECT_EQ(parsed.totalTicks, 200);
    EXPECT_EQ(parsed.gameVersion, "1.26.60");
    EXPECT_EQ(parsed.protocolVersion, 944);
    EXPECT_EQ(parsed.storageVersion, 10);
    ASSERT_EQ(parsed.chunks.size(), 2u);
    EXPECT_EQ(parsed.chunks.at("chunk_0.bin").duration, 120);
    EXPECT_FALSE(parsed.chunks.at("chunk_0.bin").forcePlaySnapshot);
    EXPECT_EQ(parsed.chunks.at("chunk_1.bin").duration, 80);
    EXPECT_TRUE(parsed.chunks.at("chunk_1.bin").forcePlaySnapshot);

    EXPECT_EQ(PlaybackMeta::currentGameVersion(), "1.26.60");
    EXPECT_EQ(PlaybackMeta::currentProtocolVersion(), 944);
}

TEST(ReplayCompatibilityTest, ClassifiesModesPoliciesNamesAndDropCounts) {
    EXPECT_EQ(classifyReplayCompatibility(1, 1, 944, 944), ReplayCompatibilityMode::SameProtocol);
    EXPECT_EQ(classifyReplayCompatibility(1, 1, 920, 944), ReplayCompatibilityMode::Upgrade);
    EXPECT_EQ(classifyReplayCompatibility(1, 1, 960, 944), ReplayCompatibilityMode::Downgrade);
    EXPECT_EQ(classifyReplayCompatibility(2, 1, 944, 944), ReplayCompatibilityMode::Incompatible);
    EXPECT_EQ(classifyReplayCompatibility(1, 1, 0, 944), ReplayCompatibilityMode::Incompatible);

    EXPECT_EQ(unknownFramePolicyFor(ReplayCompatibilityMode::SameProtocol), UnknownFramePolicy::StrictError);
    EXPECT_EQ(unknownFramePolicyFor(ReplayCompatibilityMode::Upgrade), UnknownFramePolicy::DropAndCount);
    EXPECT_EQ(unknownFramePolicyFor(ReplayCompatibilityMode::Downgrade), UnknownFramePolicy::DropAndCount);
    EXPECT_EQ(unknownFramePolicyFor(ReplayCompatibilityMode::Incompatible), UnknownFramePolicy::StrictError);

    EXPECT_EQ(compatibilityModeName(ReplayCompatibilityMode::SameProtocol), "same_protocol");
    EXPECT_EQ(compatibilityModeName(ReplayCompatibilityMode::Upgrade), "upgrade");
    EXPECT_EQ(compatibilityModeName(ReplayCompatibilityMode::Downgrade), "downgrade");
    EXPECT_EQ(compatibilityModeName(ReplayCompatibilityMode::Incompatible), "incompatible");

    ReplayCompatibilityReport report;
    report.droppedPackets = 2;
    report.droppedBlocks  = 3;
    EXPECT_EQ(report.totalDropped(), 5u);
    EXPECT_TRUE(report.hasDrops());
}

// --- CompatApi & ModDataCodec tests ---

TEST(CompatApiTest, VerifiesAbiStructLayoutsAndVersion) {
    static_assert(PLAYBACK_API_VERSION == 1u);
    static_assert(PLAYBACK_MOD_DATA_MAX_NAME_LENGTH == 64u);
    static_assert(PLAYBACK_MOD_DATA_MAX_RECORD_SIZE == 16384u);

    static_assert(std::is_standard_layout_v<PlaybackState>);
    static_assert(std::is_trivially_copyable_v<PlaybackState>);
    static_assert(sizeof(PlaybackState) == 72);
    static_assert(offsetof(PlaybackState, structSize) == 0);
    static_assert(offsetof(PlaybackState, apiVersion) == 4);
    static_assert(offsetof(PlaybackState, flags) == 8);
    static_assert(offsetof(PlaybackState, cameraMode) == 12);
    static_assert(offsetof(PlaybackState, playheadTick) == 16);
    static_assert(offsetof(PlaybackState, totalTicks) == 20);
    static_assert(offsetof(PlaybackState, replaySpeed) == 24);
    static_assert(offsetof(PlaybackState, tickAlpha) == 28);
    static_assert(offsetof(PlaybackState, replayTimeSeconds) == 32);
    static_assert(offsetof(PlaybackState, currentTick) == 40);
    static_assert(offsetof(PlaybackState, followedActorRuntimeId) == 48);
    static_assert(offsetof(PlaybackState, recordedPlayerRuntimeId) == 56);
    static_assert(offsetof(PlaybackState, seekGeneration) == 64);

    static_assert(std::is_standard_layout_v<PlaybackRecord>);
    static_assert(std::is_trivially_copyable_v<PlaybackRecord>);
    static_assert(offsetof(PlaybackRecord, structSize) == 0);
    static_assert(offsetof(PlaybackRecord, flags) == 4);
    static_assert(offsetof(PlaybackRecord, tick) == 8);
    static_assert(offsetof(PlaybackRecord, actorRuntimeId) == 16);
    static_assert(offsetof(PlaybackRecord, channelVersion) == 24);
    static_assert(offsetof(PlaybackRecord, size) == 28);
    static_assert(offsetof(PlaybackRecord, data) == 32);
    static_assert(sizeof(PlaybackRecord) == (sizeof(void*) == 8 ? 40 : 36));

    static_assert(std::is_standard_layout_v<PlaybackChannelDesc>);
    static_assert(std::is_trivially_copyable_v<PlaybackChannelDesc>);
    static_assert(offsetof(PlaybackChannelDesc, structSize) == 0);
    static_assert(offsetof(PlaybackChannelDesc, kind) == 4);
    static_assert(offsetof(PlaybackChannelDesc, version) == 8);
    static_assert(offsetof(PlaybackChannelDesc, reserved0) == 12);
    static_assert(offsetof(PlaybackChannelDesc, name) == 16);
    static_assert(offsetof(PlaybackChannelDesc, userData) == 16 + sizeof(void*));
    static_assert(offsetof(PlaybackChannelDesc, onRecord) == 16 + 2 * sizeof(void*));
    static_assert(offsetof(PlaybackChannelDesc, onReset) == 16 + 3 * sizeof(void*));
    static_assert(sizeof(PlaybackChannelDesc) == 16 + 4 * sizeof(void*));

    static_assert(std::is_standard_layout_v<PlaybackApiV1>);
    static_assert(std::is_trivially_copyable_v<PlaybackApiV1>);
    static_assert(offsetof(PlaybackApiV1, structSize) == 0);
    static_assert(offsetof(PlaybackApiV1, apiVersion) == 4);
    static_assert(offsetof(PlaybackApiV1, getState) == 8);
    static_assert(offsetof(PlaybackApiV1, registerChannel) == 8 + sizeof(void*));
    static_assert(offsetof(PlaybackApiV1, unregisterChannel) == 8 + 2 * sizeof(void*));
    static_assert(offsetof(PlaybackApiV1, writeRecord) == 8 + 3 * sizeof(void*));
    static_assert(sizeof(PlaybackApiV1) == 8 + 4 * sizeof(void*));

    EXPECT_EQ(PLAYBACK_API_VERSION, 1u);
}

TEST(ModDataCodecTest, RoundTripsChannelDictBaselineAndSingleEntry) {
    {
        std::vector<ModChannelDictEntry> const expected{
            {1u, static_cast<uint8_t>(PLAYBACK_CHANNEL_STATE), 1u,  "example:pose"   },
            {2u, static_cast<uint8_t>(PLAYBACK_CHANNEL_EVENT), 42u, "example:trigger"},
        };
        ByteBuffer buf;
        writeModChannelDict(buf, expected);

        ByteBuffer reader(buf.view());
        auto const decoded = readModChannelDict(reader);
        ASSERT_TRUE(decoded.has_value());
        EXPECT_TRUE(*decoded == expected);
        EXPECT_EQ(reader.mReadPointer, reader.getWritePointer());
    }

    {
        std::vector<ModDataEntry> const expected{
            {1u, true,  0,     {0x01, 0x02, 0x03}},
            {1u, false, 12345, {}                },
            {2u, false, -77,   {0xAA, 0xBB}      },
        };
        ByteBuffer buf;
        writeModStateBaseline(buf, expected);

        ByteBuffer reader(buf.view());
        auto const decoded = readModStateBaseline(reader);
        ASSERT_TRUE(decoded.has_value());
        EXPECT_TRUE(*decoded == expected);
        EXPECT_EQ(reader.mReadPointer, reader.getWritePointer());
    }

    {
        ModDataEntry const expected{
            7u,
            false,
            987654321LL,
            {0x10, 0x20, 0x30, 0x40}
        };
        ByteBuffer buf;
        writeModData(buf, expected);

        ByteBuffer reader(buf.view());
        auto const decoded = readModData(reader);
        ASSERT_TRUE(decoded.has_value());
        EXPECT_TRUE(*decoded == expected);
        EXPECT_EQ(reader.mReadPointer, reader.getWritePointer());
    }
}

TEST(ModDataCodecTest, RejectsInvalidChannelDictAndTruncatedOrOversizedPayloads) {
    for (ModChannelDictEntry const& badEntry : {
             ModChannelDictEntry{1u, 0u, 1u, std::string(MaxModChannelNameLength + 1, 'a')},
             ModChannelDictEntry{1u, 0u, 1u, ""},
             ModChannelDictEntry{1u, 2u, 1u, "mod:bad_kind"},
             ModChannelDictEntry{0u, 0u, 1u, "mod:zero_id"},
    }) {
        std::vector<ModChannelDictEntry> const entries{badEntry};
        ByteBuffer                             buf;
        writeModChannelDict(buf, entries);
        ByteBuffer reader(buf.view());
        EXPECT_FALSE(readModChannelDict(reader).has_value());
    }

    {
        ModDataEntry const bad{
            1u,
            false,
            10,
            std::vector<uint8_t>(MaxModDataPayloadSize + 1, 0x5Au),
        };
        ByteBuffer buf;
        writeModData(buf, bad);
        ByteBuffer reader(buf.view());
        EXPECT_FALSE(readModData(reader).has_value());
    }

    {
        ByteBuffer buf;
        buf.writeUnsignedVarInt(1u);
        buf.writeBool(false);
        buf.writeVarInt64(5);
        buf.writeUnsignedVarInt(16u);
        uint8_t const partial[4] = {1, 2, 3, 4};
        buf.write(partial, sizeof(partial));

        ByteBuffer reader(buf.view());
        EXPECT_FALSE(readModData(reader).has_value());
    }
}

// --- ModDataRegistry tests ---

TEST(ModDataRegistryTest, RejectsInvalidChannelDescriptors) {
    ModDataRegistry     registry;
    PlaybackChannelDesc bad{};
    EXPECT_EQ(registry.registerChannel(bad), 0u);

    bad.structSize = sizeof(PlaybackChannelDesc) - 1;
    bad.kind       = PLAYBACK_CHANNEL_STATE;
    bad.name       = "mod:small";
    EXPECT_EQ(registry.registerChannel(bad), 0u);

    bad.structSize = sizeof(PlaybackChannelDesc);
    bad.reserved0  = 1u;
    EXPECT_EQ(registry.registerChannel(bad), 0u);

    bad.reserved0 = 0u;
    bad.kind      = 99u;
    EXPECT_EQ(registry.registerChannel(bad), 0u);

    bad.kind = PLAYBACK_CHANNEL_STATE;
    bad.name = nullptr;
    EXPECT_EQ(registry.registerChannel(bad), 0u);

    bad.name = "";
    EXPECT_EQ(registry.registerChannel(bad), 0u);

    std::string const tooLong(PLAYBACK_MOD_DATA_MAX_NAME_LENGTH + 1, 'x');
    bad.name = tooLong.c_str();
    EXPECT_EQ(registry.registerChannel(bad), 0u);

    bad.name = "\xFF\xFE";
    EXPECT_EQ(registry.registerChannel(bad), 0u);
}

TEST(ModDataRegistryTest, RegistersLooksUpAndDeliversStateAndEventRecords) {
    ModDataRegistry registry;
    ChannelSink     stateSink;
    ChannelSink     eventSink;

    PlaybackChannelDesc const stateDesc = makeChannelDesc(PLAYBACK_CHANNEL_STATE, 3u, "mod:state", stateSink);
    PlaybackChannelDesc const eventDesc = makeChannelDesc(PLAYBACK_CHANNEL_EVENT, 1u, "mod:event", eventSink);

    uint32_t const stateHandle = registry.registerChannel(stateDesc);
    uint32_t const eventHandle = registry.registerChannel(eventDesc);
    EXPECT_NE(stateHandle, 0u);
    EXPECT_NE(eventHandle, 0u);
    EXPECT_NE(stateHandle, eventHandle);
    EXPECT_EQ(registry.registerChannel(stateDesc), 0u);

    auto const stateInfo = registry.lookupChannel(stateHandle);
    ASSERT_TRUE(stateInfo.has_value());
    EXPECT_EQ(stateInfo->name, "mod:state");
    EXPECT_EQ(stateInfo->kind, PLAYBACK_CHANNEL_STATE);
    EXPECT_EQ(stateInfo->version, 3u);

    registry.beginReplaySession();
    EXPECT_EQ(stateSink.resetCount, 1);
    EXPECT_EQ(eventSink.resetCount, 1);

    std::vector<uint8_t> const p1{1, 2, 3};
    std::vector<uint8_t> const p2{9, 8};
    registry.deliverModRecord("mod:state", PLAYBACK_CHANNEL_STATE, 3u, 10, 100, PLAYBACK_RECORD_BASELINE, p1);
    registry.deliverModRecord("mod:event", PLAYBACK_CHANNEL_EVENT, 1u, 11, 200, PLAYBACK_RECORD_NONE, p2);

    ASSERT_EQ(stateSink.records.size(), 1u);
    EXPECT_EQ(stateSink.records[0].flags, PLAYBACK_RECORD_BASELINE);
    EXPECT_EQ(stateSink.records[0].tick, 10);
    EXPECT_EQ(stateSink.records[0].actorRuntimeId, 100);
    EXPECT_EQ(stateSink.records[0].channelVersion, 3u);
    EXPECT_TRUE(stateSink.records[0].bytes == p1);

    ASSERT_EQ(eventSink.records.size(), 1u);
    EXPECT_EQ(eventSink.records[0].flags, PLAYBACK_RECORD_NONE);
    EXPECT_EQ(eventSink.records[0].tick, 11);
    EXPECT_EQ(eventSink.records[0].actorRuntimeId, 200);
    EXPECT_TRUE(eventSink.records[0].bytes == p2);
}

TEST(ModDataRegistryTest, DeliversLateJoinCatchUpOnlyForStateChannels) {
    ModDataRegistry registry;
    registry.beginReplaySession();

    std::vector<uint8_t> const p1{1, 2, 3};
    std::vector<uint8_t> const p2{9, 8};
    std::vector<uint8_t> const p3{42};
    registry.deliverModRecord("mod:late", PLAYBACK_CHANNEL_STATE, 5u, 20, 300, PLAYBACK_RECORD_NONE, p1);
    registry.deliverModRecord("mod:late", PLAYBACK_CHANNEL_STATE, 5u, 21, 150, PLAYBACK_RECORD_NONE, p3);
    registry.deliverModRecord("mod:late", PLAYBACK_CHANNEL_STATE, 6u, 25, 300, PLAYBACK_RECORD_NONE, {});
    registry.deliverModRecord("mod:late_event", PLAYBACK_CHANNEL_EVENT, 2u, 22, 150, PLAYBACK_RECORD_NONE, p2);

    ChannelSink lateStateSink;
    lateStateSink.registry                  = &registry;
    PlaybackChannelDesc const lateStateDesc = makeChannelDesc(PLAYBACK_CHANNEL_STATE, 6u, "mod:late", lateStateSink);
    EXPECT_FALSE(registry.isDeliveringLateJoinCatchUp());
    uint32_t const lateStateHandle = registry.registerChannel(lateStateDesc);
    EXPECT_FALSE(registry.isDeliveringLateJoinCatchUp());
    EXPECT_NE(lateStateHandle, 0u);
    ASSERT_EQ(lateStateSink.catchingUpDuringCallback.size(), 2u);
    for (bool const catchingUp : lateStateSink.catchingUpDuringCallback) {
        EXPECT_TRUE(catchingUp);
    }
    ASSERT_EQ(lateStateSink.records.size(), 2u);
    EXPECT_EQ(lateStateSink.records[0].actorRuntimeId, 150);
    EXPECT_EQ(lateStateSink.records[0].tick, 21);
    EXPECT_EQ(lateStateSink.records[0].channelVersion, 5u);
    EXPECT_EQ(lateStateSink.records[0].flags, (PLAYBACK_RECORD_BASELINE | PLAYBACK_RECORD_CATCH_UP));
    EXPECT_TRUE(lateStateSink.records[0].bytes == p3);

    EXPECT_EQ(lateStateSink.records[1].actorRuntimeId, 300);
    EXPECT_EQ(lateStateSink.records[1].tick, 25);
    EXPECT_EQ(lateStateSink.records[1].channelVersion, 6u);
    EXPECT_EQ(lateStateSink.records[1].flags, (PLAYBACK_RECORD_BASELINE | PLAYBACK_RECORD_CATCH_UP));
    EXPECT_TRUE(lateStateSink.records[1].bytes.empty());
    EXPECT_TRUE(lateStateSink.records[1].dataWasNull);

    ChannelSink               lateEventSink;
    PlaybackChannelDesc const lateEventDesc =
        makeChannelDesc(PLAYBACK_CHANNEL_EVENT, 2u, "mod:late_event", lateEventSink);
    uint32_t const lateEventHandle = registry.registerChannel(lateEventDesc);
    EXPECT_NE(lateEventHandle, 0u);
    EXPECT_TRUE(lateEventSink.records.empty());

    registry.unregisterChannel(lateStateHandle);
    registry.unregisterChannel(lateEventHandle);
}

TEST(ModDataRegistryTest, ResetsUnregistersAndEndsSessionCleanly) {
    ModDataRegistry registry;
    ChannelSink     stateSink;
    ChannelSink     eventSink;
    ChannelSink     lateStateSink;
    ChannelSink     lateEventSink;

    uint32_t const stateHandle =
        registry.registerChannel(makeChannelDesc(PLAYBACK_CHANNEL_STATE, 3u, "mod:state", stateSink));
    uint32_t const eventHandle =
        registry.registerChannel(makeChannelDesc(PLAYBACK_CHANNEL_EVENT, 1u, "mod:event", eventSink));
    uint32_t const lateStateHandle =
        registry.registerChannel(makeChannelDesc(PLAYBACK_CHANNEL_STATE, 6u, "mod:late", lateStateSink));
    uint32_t const lateEventHandle =
        registry.registerChannel(makeChannelDesc(PLAYBACK_CHANNEL_EVENT, 2u, "mod:late_event", lateEventSink));

    registry.beginReplaySession();
    std::vector<uint8_t> const p2{9, 8};
    registry.deliverModRecord("mod:late", PLAYBACK_CHANNEL_STATE, 6u, 25, 300, PLAYBACK_RECORD_NONE, p2);

    registry.resetReplayChannels();
    EXPECT_EQ(stateSink.resetCount, 2);
    EXPECT_EQ(eventSink.resetCount, 2);
    EXPECT_EQ(lateStateSink.resetCount, 2);
    EXPECT_EQ(lateEventSink.resetCount, 2);

    registry.unregisterChannel(lateStateHandle);
    EXPECT_FALSE(registry.lookupChannel(lateStateHandle).has_value());
    lateStateSink.records.clear();
    uint32_t const reRegisteredHandle =
        registry.registerChannel(makeChannelDesc(PLAYBACK_CHANNEL_STATE, 6u, "mod:late", lateStateSink));
    EXPECT_NE(reRegisteredHandle, 0u);
    EXPECT_TRUE(lateStateSink.records.empty());

    registry.unregisterChannel(stateHandle);
    EXPECT_FALSE(registry.lookupChannel(stateHandle).has_value());
    std::size_t const prevCount = stateSink.records.size();
    registry.deliverModRecord("mod:state", PLAYBACK_CHANNEL_STATE, 3u, 30, 100, PLAYBACK_RECORD_NONE, p2);
    EXPECT_EQ(stateSink.records.size(), prevCount);

    registry.endReplaySession();
    EXPECT_EQ(eventSink.resetCount, 3);
    EXPECT_EQ(lateStateSink.resetCount, 3);
    EXPECT_EQ(lateEventSink.resetCount, 3);
    EXPECT_EQ(stateSink.resetCount, 2);

    registry.unregisterChannel(eventHandle);
    registry.unregisterChannel(reRegisteredHandle);
    registry.unregisterChannel(lateEventHandle);
}

// --- MemorySoundAttenuation & CustomPacketFilter tests ---

TEST(MemorySoundAttenuationTest, AttenuatesOnlyFreecamBeyondNearDistance) {
    EXPECT_NEAR(computeMemorySoundVolume(0.8f, true, false, 0.0f, 16.0f, 100.0f), 0.8f, 1e-4f);
    EXPECT_NEAR(computeMemorySoundVolume(0.8f, false, true, 0.0f, 16.0f, 100.0f), 0.8f, 1e-4f);

    EXPECT_NEAR(computeMemorySoundVolume(1.0f, false, false, 0.0f, 16.0f, 0.0f), 1.0f, 1e-4f);
    EXPECT_NEAR(computeMemorySoundVolume(1.0f, false, false, 0.0f, 16.0f, 2.0f), 1.0f, 1e-4f);
    EXPECT_NEAR(computeMemorySoundVolume(1.0f, false, false, 0.0f, 16.0f, 17.0f), 0.25f, 1e-4f);
    EXPECT_NEAR(computeMemorySoundVolume(1.0f, false, false, 0.0f, 16.0f, 32.0f), 0.0f, 1e-4f);
    EXPECT_NEAR(computeMemorySoundVolume(1.0f, false, false, 0.0f, 16.0f, 100.0f), 0.0f, 1e-4f);

    float const expected31 = 1.0f * (1.0f - (31.0f - 2.0f) / 58.0f) * (1.0f - (31.0f - 2.0f) / 58.0f);
    EXPECT_NEAR(computeMemorySoundVolume(1.0f, false, false, 0.0f, 30.0f, 31.0f), expected31, 1e-4f);
    EXPECT_NEAR(expected31, 0.25f, 1e-4f);
    EXPECT_NEAR(computeMemorySoundVolume(1.0f, false, false, 0.0f, 30.0f, 60.0f), 0.0f, 1e-4f);

    float const nan = std::numeric_limits<float>::quiet_NaN();
    EXPECT_NEAR(computeMemorySoundVolume(0.0f, false, false, 0.0f, 16.0f, 5.0f), 0.0f, 1e-4f);
    EXPECT_NEAR(computeMemorySoundVolume(-0.5f, false, false, 0.0f, 16.0f, 5.0f), 0.0f, 1e-4f);
    EXPECT_NEAR(computeMemorySoundVolume(nan, false, false, 0.0f, 16.0f, 5.0f), 0.0f, 1e-4f);
    EXPECT_NEAR(computeMemorySoundVolume(0.75f, false, false, 0.0f, 16.0f, -1.0f), 0.75f, 1e-4f);
    EXPECT_NEAR(computeMemorySoundVolume(0.75f, false, false, 0.0f, 16.0f, nan), 0.75f, 1e-4f);
    EXPECT_NEAR(computeMemorySoundVolume(0.75f, false, false, nan, nan, 17.0f), 0.75f * 0.25f, 1e-4f);
}

TEST(CustomPacketFilterTest, ParsesAndExtractsCustomPacketRuntimeIds) {
    constexpr uint64_t registerId = hashCustomPacketId("levilamina:register", 0);
    EXPECT_EQ(registerId, 0xbf7bd08f9f419cdaULL);

    EXPECT_EQ(parseCustomPacketRuntimeId("levilamina:register"), registerId);
    EXPECT_EQ(parseCustomPacketRuntimeId("  levilamina:register \t\n"), registerId);
    EXPECT_EQ(parseCustomPacketRuntimeId("levilamina:register@0"), registerId);
    EXPECT_EQ(parseCustomPacketRuntimeId("0xbf7bd08f9f419cda"), registerId);
    EXPECT_EQ(parseCustomPacketRuntimeId("0XBF7BD08F9F419CDA"), registerId);
    EXPECT_EQ(parseCustomPacketRuntimeId("mymod:custom@3"), hashCustomPacketId("mymod:custom", 3));

    EXPECT_FALSE(parseCustomPacketRuntimeId("").has_value());
    EXPECT_FALSE(parseCustomPacketRuntimeId("   \r\n").has_value());
    EXPECT_FALSE(parseCustomPacketRuntimeId("0x").has_value());
    EXPECT_FALSE(parseCustomPacketRuntimeId("0xnot_hex").has_value());
    EXPECT_FALSE(parseCustomPacketRuntimeId("@1").has_value());

    EXPECT_FALSE(extractRuntimePacketId("").has_value());
    EXPECT_FALSE(extractRuntimePacketId("1234567").has_value());

    std::string    payload(12, '\0');
    uint64_t const sampleId = 0x1122334455667788ULL;
    std::memcpy(payload.data(), &sampleId, sizeof(sampleId));
    EXPECT_EQ(extractRuntimePacketId(payload), sampleId);
}

// --- CompatCamera tests ---

TEST(CompatCameraTest, ExportRenderShotOverridesAllInteractiveAndPreviewFlags) {
    {
        CompatCameraResolveInput input;
        input.exporting         = true;
        input.exportRenderShot  = CompatTrackCameraShot{CompatTrackCameraMode::FirstPerson, std::string{""}};
        input.interactiveFollow = false;

        auto const res = resolveCompatCamera(input);
        EXPECT_TRUE(res.firstPersonFollow);
        EXPECT_FALSE(res.thirdPersonFollow);
        ASSERT_TRUE(res.followedSubject.has_value());
        EXPECT_EQ(*res.followedSubject, "");
    }

    for (bool const staleFlags : {false, true}) {
        CompatCameraResolveInput input;
        input.exporting        = true;
        input.exportRenderShot = CompatTrackCameraShot{CompatTrackCameraMode::FirstPerson, std::string{"player-2"}};
        input.exportTimelineShot =
            CompatTrackCameraShot{CompatTrackCameraMode::ThirdPerson, std::string{"stale-timeline"}};
        input.interactiveFollow               = staleFlags;
        input.interactiveThirdPerson          = staleFlags;
        input.interactiveSubject              = staleFlags ? "stale-interactive" : "";
        input.previewPersonShot               = staleFlags;
        input.previewPersonThirdPerson        = staleFlags;
        input.previewPersonSubject            = staleFlags ? "stale-preview" : "";
        input.previewCustomThirdPerson        = staleFlags;
        input.previewCustomThirdPersonSubject = staleFlags ? "stale-custom" : "";

        auto const res = resolveCompatCamera(input);
        EXPECT_TRUE(res.firstPersonFollow);
        EXPECT_FALSE(res.thirdPersonFollow);
        EXPECT_TRUE(res.followedSubject == std::optional<std::string>{"player-2"});
    }

    {
        CompatCameraResolveInput input;
        input.exporting                = true;
        input.exportRenderShot         = CompatTrackCameraShot{CompatTrackCameraMode::FirstPerson, std::string{""}};
        input.interactiveFollow        = true;
        input.interactiveThirdPerson   = true;
        input.interactiveSubject       = "stale-interactive";
        input.previewPersonShot        = true;
        input.previewPersonThirdPerson = true;
        input.previewPersonSubject     = "stale-preview";
        input.previewCustomThirdPerson = true;
        input.previewCustomThirdPersonSubject = "stale-custom";

        auto const res = resolveCompatCamera(input);
        EXPECT_TRUE(res.firstPersonFollow);
        EXPECT_FALSE(res.thirdPersonFollow);
        EXPECT_TRUE(res.followedSubject == std::optional<std::string>{""});
    }

    {
        CompatCameraResolveInput input;
        input.exporting          = true;
        input.exportRenderShot   = CompatTrackCameraShot{CompatTrackCameraMode::ThirdPerson, std::string{"entity:99"}};
        input.interactiveFollow  = true;
        input.interactiveSubject = "stale-interactive";

        auto const res = resolveCompatCamera(input);
        EXPECT_FALSE(res.firstPersonFollow);
        EXPECT_TRUE(res.thirdPersonFollow);
        EXPECT_TRUE(res.followedSubject == std::optional<std::string>{"entity:99"});
    }

    {
        CompatCameraResolveInput input;
        input.exporting                = true;
        input.exportRenderShot         = CompatTrackCameraShot{CompatTrackCameraMode::Interpolated, std::nullopt};
        input.exportTimelineShot       = CompatTrackCameraShot{CompatTrackCameraMode::FirstPerson, std::string{""}};
        input.interactiveFollow        = true;
        input.interactiveThirdPerson   = false;
        input.interactiveSubject       = "stale-interactive";
        input.previewPersonShot        = true;
        input.previewPersonThirdPerson = true;
        input.previewPersonSubject     = "stale-preview";
        input.previewCustomThirdPerson = true;
        input.previewCustomThirdPersonSubject = "stale-custom";

        auto const res = resolveCompatCamera(input);
        EXPECT_FALSE(res.firstPersonFollow);
        EXPECT_FALSE(res.thirdPersonFollow);
        EXPECT_FALSE(res.followedSubject.has_value());
    }
}

TEST(CompatCameraTest, ExportFallsBackToTimelineShotWhenRenderShotMissing) {
    {
        CompatCameraResolveInput input;
        input.exporting          = true;
        input.exportRenderShot   = std::nullopt;
        input.exportTimelineShot = CompatTrackCameraShot{CompatTrackCameraMode::FirstPerson, std::string{""}};
        input.interactiveFollow  = false;

        auto const res = resolveCompatCamera(input);
        EXPECT_TRUE(res.firstPersonFollow);
        EXPECT_FALSE(res.thirdPersonFollow);
        EXPECT_TRUE(res.followedSubject == std::optional<std::string>{""});
    }
    {
        CompatCameraResolveInput input;
        input.exporting          = true;
        input.exportRenderShot   = std::nullopt;
        input.exportTimelineShot = CompatTrackCameraShot{CompatTrackCameraMode::ThirdPerson, std::string{"player-4"}};
        input.interactiveFollow  = true;
        input.interactiveSubject = "stale-interactive";

        auto const res = resolveCompatCamera(input);
        EXPECT_FALSE(res.firstPersonFollow);
        EXPECT_TRUE(res.thirdPersonFollow);
        EXPECT_TRUE(res.followedSubject == std::optional<std::string>{"player-4"});
    }
}

TEST(CompatCameraTest, ResolvesPreviewShotsAndDefaultUnfollowedState) {
    {
        CompatCameraResolveInput input;
        input.previewPersonShot    = true;
        input.previewPersonSubject = "";

        auto const res = resolveCompatCamera(input);
        EXPECT_TRUE(res.firstPersonFollow);
        EXPECT_FALSE(res.thirdPersonFollow);
        EXPECT_TRUE(res.followedSubject == std::optional<std::string>{""});
    }
    {
        CompatCameraResolveInput input;
        input.previewPersonShot        = true;
        input.previewPersonThirdPerson = true;
        input.previewPersonSubject     = "player-2";

        auto const res = resolveCompatCamera(input);
        EXPECT_FALSE(res.firstPersonFollow);
        EXPECT_TRUE(res.thirdPersonFollow);
        EXPECT_TRUE(res.followedSubject == std::optional<std::string>{"player-2"});
    }
    {
        CompatCameraResolveInput input;
        input.previewCustomThirdPerson        = true;
        input.previewCustomThirdPersonSubject = "player-3";

        auto const res = resolveCompatCamera(input);
        EXPECT_FALSE(res.firstPersonFollow);
        EXPECT_TRUE(res.thirdPersonFollow);
        EXPECT_TRUE(res.followedSubject == std::optional<std::string>{"player-3"});
    }
    {
        CompatCameraResolveInput input;
        auto const               res = resolveCompatCamera(input);
        EXPECT_FALSE(res.firstPersonFollow);
        EXPECT_FALSE(res.thirdPersonFollow);
        EXPECT_FALSE(res.followedSubject.has_value());
    }
}

TEST(CompatCameraTest, InteractiveFollowOverridesPreviewShots) {
    {
        CompatCameraResolveInput input;
        input.interactiveFollow  = true;
        input.interactiveSubject = "";

        auto const res = resolveCompatCamera(input);
        EXPECT_TRUE(res.firstPersonFollow);
        EXPECT_FALSE(res.thirdPersonFollow);
        EXPECT_TRUE(res.followedSubject == std::optional<std::string>{""});
    }
    {
        CompatCameraResolveInput input;
        input.interactiveFollow      = true;
        input.interactiveThirdPerson = true;
        input.interactiveSubject     = "entity:7";

        auto const res = resolveCompatCamera(input);
        EXPECT_FALSE(res.firstPersonFollow);
        EXPECT_TRUE(res.thirdPersonFollow);
        EXPECT_TRUE(res.followedSubject == std::optional<std::string>{"entity:7"});
    }
    {
        CompatCameraResolveInput input;
        input.interactiveFollow               = true;
        input.interactiveThirdPerson          = false;
        input.interactiveSubject              = "player-active";
        input.previewPersonShot               = true;
        input.previewPersonThirdPerson        = true;
        input.previewPersonSubject            = "player-stale";
        input.previewCustomThirdPerson        = true;
        input.previewCustomThirdPersonSubject = "entity:stale";

        auto const res = resolveCompatCamera(input);
        EXPECT_TRUE(res.firstPersonFollow);
        EXPECT_FALSE(res.thirdPersonFollow);
        EXPECT_TRUE(res.followedSubject == std::optional<std::string>{"player-active"});
    }
}

// --- TargetProfile and PlaybackArchiveWriter unified cache tests ---

TEST(TargetProfileTest, ResolvesNetworkProtocolVersionForGameVersion) {
    using playback::profiles::resolveNetworkProtocolVersionForGameVersion;

    EXPECT_EQ(resolveNetworkProtocolVersionForGameVersion("1.26.10"), 944);
    EXPECT_EQ(resolveNetworkProtocolVersionForGameVersion("v1.26.10"), 944);
    EXPECT_EQ(resolveNetworkProtocolVersionForGameVersion("26.1x"), 944);

    EXPECT_EQ(resolveNetworkProtocolVersionForGameVersion("1.26.20"), 975);
    EXPECT_EQ(resolveNetworkProtocolVersionForGameVersion("26.2x"), 975);

    EXPECT_EQ(resolveNetworkProtocolVersionForGameVersion("1.26.40"), 2168);
    EXPECT_EQ(resolveNetworkProtocolVersionForGameVersion("26.4x"), 2168);

    EXPECT_EQ(resolveNetworkProtocolVersionForGameVersion("1.26.51"), 2193);
    EXPECT_EQ(resolveNetworkProtocolVersionForGameVersion("26.5x"), 2193);

    EXPECT_EQ(resolveNetworkProtocolVersionForGameVersion("1.26.60"), 2225);
    EXPECT_EQ(resolveNetworkProtocolVersionForGameVersion("1.26.66"), 2225);
    EXPECT_EQ(resolveNetworkProtocolVersionForGameVersion("26.6x"), 2225);

    EXPECT_EQ(resolveNetworkProtocolVersionForGameVersion("1.26.30", 777), 1001);
    EXPECT_EQ(resolveNetworkProtocolVersionForGameVersion("26.7x", 777), 777);
    EXPECT_EQ(resolveNetworkProtocolVersionForGameVersion("", 777), 777);
    EXPECT_EQ(resolveNetworkProtocolVersionForGameVersion("unknown", 777), 777);
    EXPECT_EQ(resolveNetworkProtocolVersionForGameVersion("unknown"), 0);
}

TEST(PlaybackArchiveWriterTest, WritesUnifiedChunkCacheAndPersistsStorageVersion) {
    testing::ScopedTempDir const temp;
    auto const archivePath = temp.child("unified_writer_test.playback");

    PlaybackArchiveWriter writer;
    writer.begin(
        PlaybackArchiveWriteOptions{
            .displayName     = "Unified Cache Replay",
            .gameVersion     = "1.26.60",
            .protocolVersion = 2225u,
            .storageVersion  = 3,
            .ticksPerChunk   = 10,
        },
        PlaybackSnapshotContext{}
    );
    ASSERT_TRUE(writer.isActive());

    writer.recordPacket(PacketIds::FullChunkData, "full_chunk_a");
    writer.recordPacket(PacketIds::FullChunkData, "full_chunk_a");
    writer.recordPacket(PacketIds::FullChunkData, "full_chunk_b");
    writer.recordPacket(PacketIds::SubChunkPacket, "sub_chunk_x");
    writer.recordPacket(PacketIds::SubChunkPacket, "sub_chunk_x");
    writer.recordPacket(PacketIds::SubChunkPacket, "sub_chunk_y");
    writer.recordTick();

    EXPECT_EQ(writer.levelChunkCacheCount(), 2u);
    EXPECT_EQ(writer.subChunkCacheCount(), 2u);

    std::string err;
    ASSERT_TRUE(writer.finishAndSave(archivePath, &err)) << err;
    EXPECT_FALSE(writer.isActive());

    EXPECT_TRUE(archive::hasEntry(archivePath, "level_chunk_caches/0.bin"));
    EXPECT_FALSE(archive::hasEntry(archivePath, "sub_chunk_caches/0.bin"));
    std::unique_ptr<zip_t, decltype(&zip_discard)> zip(
        zip_open(util::pathToUtf8(archivePath).c_str(), ZIP_RDONLY, nullptr), &zip_discard
    );
    ASSERT_NE(zip.get(), nullptr);
    auto const count = zip_get_num_entries(zip.get(), 0);
    ASSERT_GT(count, 0);
    for (zip_int64_t i = 0; i < count; ++i) {
        auto const* name = zip_get_name(zip.get(), static_cast<zip_uint64_t>(i), 0);
        ASSERT_NE(name, nullptr);
        EXPECT_FALSE(std::string_view(name).starts_with("sub_chunk_caches/"));
    }

    auto const metadata = archive::readEntry(archivePath, "metadata.json", kMaxArchiveMetaBytes, &err);
    ASSERT_TRUE(metadata.has_value()) << err;
    PlaybackMeta const parsedMeta = PlaybackMeta::fromJson(*metadata);
    EXPECT_EQ(parsedMeta.protocolVersion, 2225);
    EXPECT_EQ(parsedMeta.storageVersion, 3);
}

TEST(PlaybackChunkCodecTest, ScansConfigPacketsModChannelDictAndDimensionTransitionsWithoutMutatingCursor) {
    PlaybackChunkWriter writer;
    writer.writeHeader();
    writer.startSnapshot();
    writer.writeSnapshotContext(makeSampleChunkContext());
    writer.writeConfigurationPacket(uint16_t{11}, "cfg_eleven");
    writer.writeConfigurationPacket(uint16_t{12}, "cfg_twelve");
    writer.writeConfigurationPacket(uint16_t{11}, "cfg_eleven_b");

    std::vector<ModChannelDictEntry> const expectedDict{
        {1u, static_cast<uint8_t>(PLAYBACK_CHANNEL_STATE), 1u, "mod:state_a"},
        {2u, static_cast<uint8_t>(PLAYBACK_CHANNEL_EVENT), 3u, "mod:event_b"},
    };
    writer.startAction(ActionNames::ModChannelDict);
    writeModChannelDict(writer.stream(), expectedDict);
    writer.finishAction(ActionNames::ModChannelDict);
    writer.endSnapshot();

    writer.writeGamePacket(PacketIds::ChangeDimension, "dim_tick_0");
    writer.writeNextTick();
    writer.writeGamePacket(PacketIds::UpdateBlock, "block_tick_1");
    writer.writeNextTick();
    writer.writeGamePacket(PacketIds::ChangeDimension, "dim_tick_2");
    writer.writeNextTick();

    std::string const   chunkBytes = writer.popBuffer();
    PlaybackChunkReader reader;
    std::string         err;
    ASSERT_TRUE(reader.open(chunkBytes, &err)) << err;
    ASSERT_TRUE(reader.hasRemainingActions());

    auto const allConfigs = reader.readConfigurationPackets();
    ASSERT_EQ(allConfigs.size(), 3u);
    EXPECT_EQ(allConfigs[0].packetId, 11u);
    EXPECT_EQ(allConfigs[0].payload, "cfg_eleven");
    EXPECT_EQ(allConfigs[1].packetId, 12u);
    EXPECT_EQ(allConfigs[1].payload, "cfg_twelve");
    EXPECT_EQ(allConfigs[2].packetId, 11u);
    EXPECT_EQ(allConfigs[2].payload, "cfg_eleven_b");

    auto const filteredConfigs = reader.readConfigurationPackets(uint16_t{11});
    ASSERT_EQ(filteredConfigs.size(), 2u);
    EXPECT_EQ(filteredConfigs[0].payload, "cfg_eleven");
    EXPECT_EQ(filteredConfigs[1].payload, "cfg_eleven_b");

    auto const dict = reader.readSnapshotModChannelDict();
    EXPECT_TRUE(dict == expectedDict);

    auto const dimTicks = reader.readDimensionTransitionTickOffsets();
    ASSERT_EQ(dimTicks.size(), 2u);
    EXPECT_EQ(dimTicks[0], 0);
    EXPECT_EQ(dimTicks[1], 2);

    // Non-mutating scans must leave timeline cursor at the first timeline action.
    RecordedChunkEvents events;
    RecordingActionSink sink(events);
    bool                reachedEnd = false;
    ASSERT_TRUE(reader.readNextAction(sink, reachedEnd, &err)) << err;
    EXPECT_FALSE(reachedEnd);
    ASSERT_EQ(events.gamePackets.size(), 1u);
    EXPECT_EQ(events.gamePackets[0].packetId, PacketIds::ChangeDimension);
    EXPECT_EQ(events.gamePackets[0].payload, "dim_tick_0");
    EXPECT_EQ(events.nextTicks, 0);
}

TEST(PlaybackChunkCodecTest, StepsSingleActionsAndAppliesUnknownFramePolicy) {
    PlaybackChunkWriter writer;
    writer.writeHeader();
    writer.startSnapshot();
    writer.writeSnapshotContext(makeSampleChunkContext());
    writer.endSnapshot();

    writer.startAction("CustomUnknownAction");
    writer.stream().writeString("opaque_payload");
    writer.finishAction("CustomUnknownAction");
    writer.writeGamePacket(PacketIds::UpdateBlock, "block_1");
    writer.writeNextTick();

    std::string const   chunkBytes = writer.popBuffer();
    PlaybackChunkReader reader;
    std::string         err;
    ASSERT_TRUE(reader.open(chunkBytes, &err)) << err;
    EXPECT_EQ(reader.unknownFramePolicy(), UnknownFramePolicy::DropAndCount);
    EXPECT_EQ(reader.droppedUnknownFrames(), 0u);
    EXPECT_TRUE(reader.hasRemainingActions());

    RecordedChunkEvents events;
    RecordingActionSink sink(events);
    bool                reachedEnd = false;

    // 1. Unknown action in DropAndCount mode: counted, forwarded to onUnknownAction, no error.
    ASSERT_TRUE(reader.readNextAction(sink, reachedEnd, &err)) << err;
    EXPECT_FALSE(reachedEnd);
    EXPECT_EQ(events.unknownActions, 1);
    EXPECT_EQ(reader.droppedUnknownFrames(), 1u);
    EXPECT_EQ(reader.takeDroppedUnknownFrames(), 1u);
    EXPECT_EQ(reader.droppedUnknownFrames(), 0u);
    EXPECT_TRUE(reader.hasRemainingActions());

    // 2. Known GamePacket action.
    ASSERT_TRUE(reader.readNextAction(sink, reachedEnd, &err)) << err;
    EXPECT_FALSE(reachedEnd);
    ASSERT_EQ(events.gamePackets.size(), 1u);
    EXPECT_EQ(events.gamePackets[0].packetId, PacketIds::UpdateBlock);
    EXPECT_EQ(events.gamePackets[0].payload, "block_1");
    EXPECT_TRUE(reader.hasRemainingActions());

    // 3. NextTick action.
    ASSERT_TRUE(reader.readNextAction(sink, reachedEnd, &err)) << err;
    EXPECT_FALSE(reachedEnd);
    EXPECT_EQ(events.nextTicks, 1);
    EXPECT_FALSE(reader.hasRemainingActions());

    // 4. EOF after all timeline actions are consumed.
    ASSERT_TRUE(reader.readNextAction(sink, reachedEnd, &err)) << err;
    EXPECT_TRUE(reachedEnd);

    // 5. Rewind and verify StrictError fails on the unknown action without incrementing dropped count.
    reader.rewindTimeline();
    reader.setUnknownFramePolicy(UnknownFramePolicy::StrictError);
    EXPECT_EQ(reader.unknownFramePolicy(), UnknownFramePolicy::StrictError);
    err.clear();
    EXPECT_FALSE(reader.readNextAction(sink, reachedEnd, &err));
    EXPECT_FALSE(err.empty());
    EXPECT_EQ(reader.droppedUnknownFrames(), 0u);
}

} // namespace
} // namespace playback::core::format

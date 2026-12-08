#include "playback/core/format/ByteBuffer.h"
#include "playback/core/format/ChunkCacheCodec.h"
#include "playback/core/format/PlaybackArchiveReader.h"
#include "playback/core/format/PlaybackArchiveWriter.h"
#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/protocol/BedrockWireCodec.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/packet/PacketLifecycle.h"
#include "playback/platform/common/LibzipArchive.h"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <vector>

namespace {

int gProtocolCodecFailureCount = 0;

void pcCheck(bool condition, char const* expr, int line) {
    if (condition) return;
    std::cerr << "FAIL PlaybackProtocolCodecTests line " << line << ": " << expr << '\n';
    ++gProtocolCodecFailureCount;
}

#define PC_CHECK(expr) pcCheck((expr), #expr, __LINE__)

std::span<uint8_t const> asBytes(std::string_view sv) noexcept {
    return {reinterpret_cast<uint8_t const*>(sv.data()), sv.size()};
}

std::string makePseudoRandomBytes(size_t count, uint32_t seed) {
    std::string out;
    out.resize(count);
    uint32_t state = seed;
    for (size_t i = 0; i < count; ++i) {
        state  = state * 1664525u + 1013904223u;
        out[i] = static_cast<char>((state >> 24) & 0xFFu);
    }
    return out;
}

void testChunkCacheCodecRoundTripAndErrors() {
    using namespace playback::core::format;

    // Empty payload list.
    {
        std::string              compressed;
        std::vector<std::string> decoded = {"stale"};
        PC_CHECK(encodeChunkCache({}, compressed));
        PC_CHECK(!compressed.empty());
        PC_CHECK(decodeChunkCache(asBytes(compressed), decoded));
        PC_CHECK(decoded.empty());
    }

    // Small single payloads (< 4 bytes and short literal).
    for (std::string_view sample :
         {std::string_view{"a"}, std::string_view{"xyz"}, std::string_view{"hello snappy!"}}) {
        std::string              compressed;
        std::vector<std::string> decoded;
        PC_CHECK(encodeChunkCache({std::string(sample)}, compressed));
        PC_CHECK(decodeChunkCache(asBytes(compressed), decoded));
        PC_CHECK(decoded.size() == 1 && decoded[0] == sample);
    }

    // Repetitive RLE patterns exercising overlapping copy1 / copy2.
    {
        std::string rle1(4096, 'R');
        std::string rle3;
        for (int i = 0; i < 400; ++i) {
            rle3.append("ABC");
        }
        std::vector<std::string> const inputs = {rle1, rle3};
        size_t const                   rawSum = rle1.size() + rle3.size();

        std::string              compressed;
        std::vector<std::string> decoded;
        PC_CHECK(encodeChunkCache(inputs, compressed));
        PC_CHECK(compressed.size() < rawSum / 4);
        PC_CHECK(decodeChunkCache(asBytes(compressed), decoded));
        PC_CHECK(decoded == inputs);
    }

    // Multiple binary payloads including empty entry and full 0..255 byte range.
    {
        std::string allBytes(256, '\0');
        for (int i = 0; i < 256; ++i) {
            allBytes[static_cast<size_t>(i)] = static_cast<char>(i);
        }
        std::vector<std::string> const inputs = {
            "",
            allBytes,
            std::string(4096, '\x7E'),
            makePseudoRandomBytes(1024, 0xCAFEBABEu),
        };

        std::string              compressed;
        std::vector<std::string> decoded;
        PC_CHECK(encodeChunkCache(inputs, compressed));
        PC_CHECK(decodeChunkCache(asBytes(compressed), decoded));
        PC_CHECK(decoded == inputs);

        // Reject when uncompressed payload exceeds maxUncompressedBytes.
        std::vector<std::string> capped;
        PC_CHECK(!decodeChunkCache(asBytes(compressed), capped, 16));
    }

    // Large 128KB+ mixed literal + distant repetitive blocks (>64KB offset copy4 + copy2).
    {
        std::string const blockA = makePseudoRandomBytes(4096, 0x12345678u);
        std::string const blockB = makePseudoRandomBytes(70000, 0x9ABCDEF0u);
        std::string       large;
        large.reserve(131072);
        large.append(blockA);
        large.append(blockB);
        large.append(blockA);
        large.append(std::string(32768, '\x5A'));
        large.append(makePseudoRandomBytes(20480, 0x0F0F0F0Fu));
        PC_CHECK(large.size() >= 128u * 1024u);

        std::vector<std::string> const inputs     = {large, blockA, ""};
        size_t const                   packedSize = (4u + large.size()) + (4u + blockA.size()) + (4u + 0u);

        std::string              compressed;
        std::vector<std::string> decoded;
        PC_CHECK(encodeChunkCache(inputs, compressed));
        PC_CHECK(decodeChunkCache(asBytes(compressed), decoded));
        PC_CHECK(decoded == inputs);

        // Reject when uncompressed size exceeds maxUncompressedBytes by 1 byte.
        std::vector<std::string> capped = {"stale"};
        PC_CHECK(!decodeChunkCache(asBytes(compressed), capped, packedSize - 1));
        PC_CHECK(capped.empty());
    }

    // Malformed / truncated snappy streams & corrupted packed entry headers must be rejected cleanly.
    {
        std::vector<std::string> decoded = {"stale"};
        // Empty compressed buffer.
        PC_CHECK(!decodeChunkCache({}, decoded));
        PC_CHECK(decoded.empty());
        // Overlong varint (> 32-bit).
        uint8_t const badVarint[] = {0x80, 0x80, 0x80, 0x80, 0x80};
        PC_CHECK(!decodeChunkCache(badVarint, decoded));
        // Claims 10 uncompressed bytes, truncated after literal tag.
        uint8_t const truncatedLit[] = {0x0A, 0x08, 'a', 'b'};
        PC_CHECK(!decodeChunkCache(truncatedLit, decoded));
        // Copy1 with offset == 0.
        uint8_t const zeroOffsetCopy[] = {0x08, 0x00, 'a', 0x01, 0x00};
        PC_CHECK(!decodeChunkCache(zeroOffsetCopy, decoded));
        // Copy1 with offset larger than emitted bytes.
        uint8_t const oobOffsetCopy[] = {0x08, 0x00, 'a', 0x01, 0x05};
        PC_CHECK(!decodeChunkCache(oobOffsetCopy, decoded));
        // Corrupted snappy stream.
        uint8_t const badSnappy[] = {0x10, 0x01, 0x01};
        PC_CHECK(!decodeChunkCache(badSnappy, decoded));

        // Valid snappy encoding of 2 raw bytes (too short for a 4-byte length prefix).
        uint8_t const shortPackedSnappy[] = {0x02, 0x04, 0x01, 0x00};
        PC_CHECK(!decodeChunkCache(shortPackedSnappy, decoded));

        // Valid snappy encoding of a length prefix claiming 99 bytes with only 1 byte following.
        uint8_t const truncatedEntrySnappy[] = {0x05, 0x10, 0x63, 0x00, 0x00, 0x00, 0xAA};
        PC_CHECK(!decodeChunkCache(truncatedEntrySnappy, decoded));
    }
}

struct RecordedChunkEvents {
    int                                                          snapshotBegins = 0;
    int                                                          snapshotEnds   = 0;
    std::vector<playback::core::format::PlaybackSnapshotContext> contexts;
    std::vector<std::string>                                     localPlayers;
    std::vector<std::pair<uint16_t, std::string>>                configPackets;
    std::vector<int32_t>                                         levelChunks;
    std::vector<int32_t>                                         subChunks;
    std::vector<std::pair<uint16_t, std::string>>                gamePackets;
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

class RecordingActionSink final : public playback::core::format::IPlaybackActionSink {
public:
    explicit RecordingActionSink(RecordedChunkEvents& out) : mOut(out) {}

    void onSnapshotBegin() override { ++mOut.snapshotBegins; }
    void onSnapshotEnd() override { ++mOut.snapshotEnds; }
    void onSnapshotContext(playback::core::format::PlaybackSnapshotContext const& context) override {
        mOut.contexts.push_back(context);
    }
    void onCreateLocalPlayer(std::string_view rawAddPlayerPayload) override {
        mOut.localPlayers.emplace_back(rawAddPlayerPayload);
    }
    void onLevelChunkCached(int32_t cacheIndex) override { mOut.levelChunks.push_back(cacheIndex); }
    void onSubChunkCached(int32_t cacheIndex) override { mOut.subChunks.push_back(cacheIndex); }
    void onConfigurationPacket(uint16_t packetId, std::string_view payload) override {
        mOut.configPackets.emplace_back(packetId, std::string(payload));
    }
    void onGamePacket(uint16_t packetId, std::string_view payload) override {
        mOut.gamePackets.emplace_back(packetId, std::string(payload));
    }
    void onLocalCameraPose(
        float x,
        float y,
        float z,
        float fov,
        bool /*hasView*/,
        float /*viewX*/,
        float /*viewY*/,
        float /*viewZ*/,
        float /*viewYaw*/,
        float /*viewPitch*/
    ) override {
        mOut.cameraOffsets.push_back({x, y, z, fov});
    }
    void onNextTick() override { ++mOut.nextTicks; }
    void onUnknownAction(std::string_view /*actionName*/, std::string_view /*payload*/) override {
        ++mOut.unknownActions;
    }

private:
    RecordedChunkEvents& mOut;
};

void testPlaybackChunkCodecRoundTripAndErrors() {
    using namespace playback::core::format;
    using namespace playback::core::protocol;

    PlaybackSnapshotContext expectedCtx;
    expectedCtx.dimensionId        = 1;
    expectedCtx.dimensionMinHeight = 0;
    expectedCtx.dimensionMaxHeight = 256;
    expectedCtx.x                  = 128.5f;
    expectedCtx.y                  = 64.25f;
    expectedCtx.z                  = -320.75f;
    expectedCtx.yaw                = 45.0f;
    expectedCtx.pitch              = -12.5f;
    expectedCtx.cameraOffsetX      = 0.125f;
    expectedCtx.cameraOffsetY      = -0.375f;
    expectedCtx.cameraOffsetZ      = 0.25f;
    expectedCtx.fov                = 70.0f;
    expectedCtx.hasView            = true;
    expectedCtx.viewX              = 130.0f;
    expectedCtx.viewY              = 66.0f;
    expectedCtx.viewZ              = -318.0f;
    expectedCtx.viewYaw            = 90.0f;
    expectedCtx.viewPitch          = 15.0f;
    expectedCtx.dimensionName      = "minecraft:nether";

    PlaybackChunkWriter writer;
    writer.writeHeader();
    writer.startSnapshot();
    writer.writeSnapshotContext(expectedCtx);
    writer.writeCreateLocalPlayer(std::string_view{"\x01\x02\x03\x04", 4});
    writer.writeConfigurationPacket(PacketIds::StartGame, "start_payload");
    writer.writeConfigurationPacket(SerializedPacket{PacketIds::ItemRegistryPacket, "items_payload"});
    writer.writeLevelChunkCached(0);
    writer.writeLevelChunkCached(7);
    writer.writeSubChunkCached(42);
    writer.endSnapshot();

    writer.writeGamePacket(PacketIds::UpdateBlock, "block_delta");
    writer.writeGamePacket(SerializedPacket{PacketIds::LevelSoundEvent, "sound_delta"});
    writer.writeLocalCameraOffset(0.1f, -0.2f, 0.3f, 82.5f, true, 1.0f, 2.0f, 3.0f, 10.0f, -5.0f);
    writer.writeNextTick();

    writer.writeGamePacket(PacketIds::SetActorData, "actor_data");
    writer.writeNextTick();

    std::string const chunkBytes = writer.popBuffer();

    // Verify magic header bytes (ZigZag VarInt of 0x4C4C5042 "LLPB").
    PC_CHECK(chunkBytes.size() >= 5);
    PC_CHECK(static_cast<uint8_t>(chunkBytes[0]) == 0x84u);
    PC_CHECK(static_cast<uint8_t>(chunkBytes[1]) == 0xC1u);
    PC_CHECK(static_cast<uint8_t>(chunkBytes[2]) == 0xE2u);
    PC_CHECK(static_cast<uint8_t>(chunkBytes[3]) == 0xC4u);
    PC_CHECK(static_cast<uint8_t>(chunkBytes[4]) == 0x09u);

    PlaybackChunkReader reader;
    std::string         err;
    PC_CHECK(reader.open(chunkBytes, &err));
    PC_CHECK(reader.isOpen());
    PC_CHECK(reader.snapshotSize() > 0);

    PlaybackSnapshotContext contextOnly;
    PC_CHECK(reader.readSnapshotContextOnly(contextOnly));
    PC_CHECK(contextOnly == expectedCtx);

    RecordedChunkEvents snapEvents;
    RecordingActionSink snapSink(snapEvents);
    PC_CHECK(reader.readSnapshot(snapSink, &err));
    PC_CHECK(snapEvents.snapshotBegins == 1);
    PC_CHECK(snapEvents.snapshotEnds == 1);
    PC_CHECK(snapEvents.contexts.size() == 1 && snapEvents.contexts[0] == expectedCtx);
    PC_CHECK(snapEvents.localPlayers.size() == 1);
    PC_CHECK(snapEvents.localPlayers[0] == std::string("\x01\x02\x03\x04", 4));
    PC_CHECK(snapEvents.configPackets.size() == 2);
    PC_CHECK(snapEvents.configPackets[0].first == PacketIds::StartGame);
    PC_CHECK(snapEvents.configPackets[0].second == "start_payload");
    PC_CHECK(snapEvents.configPackets[1].first == PacketIds::ItemRegistryPacket);
    PC_CHECK(snapEvents.configPackets[1].second == "items_payload");
    PC_CHECK(snapEvents.levelChunks == (std::vector<int32_t>{0, 7}));
    PC_CHECK(snapEvents.subChunks == (std::vector<int32_t>{42}));
    PC_CHECK(snapEvents.unknownActions == 0);

    RecordedChunkEvents tick1Events;
    RecordingActionSink tick1Sink(tick1Events);
    bool                reachedEnd = false;
    PC_CHECK(reader.readUntilNextTick(tick1Sink, reachedEnd, &err));
    PC_CHECK(!reachedEnd);
    PC_CHECK(tick1Events.nextTicks == 1);
    PC_CHECK(tick1Events.gamePackets.size() == 2);
    PC_CHECK(tick1Events.gamePackets[0].first == PacketIds::UpdateBlock);
    PC_CHECK(tick1Events.gamePackets[0].second == "block_delta");
    PC_CHECK(tick1Events.gamePackets[1].first == PacketIds::LevelSoundEvent);
    PC_CHECK(tick1Events.gamePackets[1].second == "sound_delta");
    PC_CHECK(tick1Events.cameraOffsets.size() == 1);
    PC_CHECK(std::abs(tick1Events.cameraOffsets[0].x - 0.1f) < 1e-6f);
    PC_CHECK(std::abs(tick1Events.cameraOffsets[0].y - (-0.2f)) < 1e-6f);
    PC_CHECK(std::abs(tick1Events.cameraOffsets[0].z - 0.3f) < 1e-6f);
    PC_CHECK(std::abs(tick1Events.cameraOffsets[0].fov - 82.5f) < 1e-6f);

    RecordedChunkEvents tick2Events;
    RecordingActionSink tick2Sink(tick2Events);
    PC_CHECK(reader.readUntilNextTick(tick2Sink, reachedEnd, &err));
    PC_CHECK(!reachedEnd);
    PC_CHECK(tick2Events.nextTicks == 1);
    PC_CHECK(tick2Events.gamePackets.size() == 1);
    PC_CHECK(tick2Events.gamePackets[0].first == PacketIds::SetActorData);
    PC_CHECK(tick2Events.gamePackets[0].second == "actor_data");

    RecordedChunkEvents eofEvents;
    RecordingActionSink eofSink(eofEvents);
    PC_CHECK(reader.readUntilNextTick(eofSink, reachedEnd, &err));
    PC_CHECK(reachedEnd);

    // Rewind timeline and re-read tick 1.
    reader.rewindTimeline();
    RecordedChunkEvents rewoundEvents;
    RecordingActionSink rewoundSink(rewoundEvents);
    reachedEnd = false;
    PC_CHECK(reader.readUntilNextTick(rewoundSink, reachedEnd, &err));
    PC_CHECK(!reachedEnd);
    PC_CHECK(rewoundEvents.nextTicks == 1);
    PC_CHECK(rewoundEvents.gamePackets == tick1Events.gamePackets);

    // Malformed magic & truncated chunk rejection.
    PlaybackChunkReader badReader;
    PC_CHECK(!badReader.open("BADMAGIC", &err));
    std::string truncated = chunkBytes.substr(0, 8);
    PC_CHECK(!badReader.open(truncated, &err));
}

void testPacketLifecycleAndIds() {
    using namespace playback::core::protocol;
    using namespace playback::packet;

    auto const rpi = describePacketLifecycle(PacketIds::ResourcePacksInfo);
    PC_CHECK(rpi.lifecycle == PacketLifecycle::PreWorldHandshake);
    PC_CHECK(rpi.startsConfigurationEpoch);
    PC_CHECK(rpi.isConfiguration());
    PC_CHECK(!rpi.keepsSequence());

    auto const sg = describePacketLifecycle(PacketIds::StartGame);
    PC_CHECK(sg.lifecycle == PacketLifecycle::PreWorldHandshake);
    PC_CHECK(!sg.startsConfigurationEpoch);
    PC_CHECK(sg.isConfiguration());

    auto const cmds = describePacketLifecycle(PacketIds::AvailableCommands);
    PC_CHECK(cmds.lifecycle == PacketLifecycle::SnapshotLatest);
    PC_CHECK(cmds.shouldReplayEverySnapshot());
    PC_CHECK(cmds.supersedes.has_value() && *cmds.supersedes == PacketIds::UpdateSoftEnum);

    auto const itemReg = describePacketLifecycle(PacketIds::ItemRegistryPacket);
    PC_CHECK(itemReg.lifecycle == PacketLifecycle::SnapshotLatest);
    PC_CHECK(itemReg.isConfiguration());
    PC_CHECK(!itemReg.keepsSequence());
    PC_CHECK(!itemReg.supersedes.has_value());

    auto const trim = describePacketLifecycle(PacketIds::TrimData);
    PC_CHECK(trim.lifecycle == PacketLifecycle::SnapshotLatest);
    PC_CHECK(trim.isConfiguration());

    auto const craft = describePacketLifecycle(PacketIds::CraftingData);
    PC_CHECK(craft.lifecycle == PacketLifecycle::SnapshotSequence);
    PC_CHECK(craft.keepsSequence());
    PC_CHECK(craft.shouldReplayEverySnapshot());
    PC_CHECK(craft.isConfiguration());

    auto const fullChunk = describePacketLifecycle(PacketIds::FullChunkData);
    PC_CHECK(fullChunk.lifecycle == PacketLifecycle::Timeline);
    PC_CHECK(!fullChunk.isConfiguration());

    auto const movePlayer = describePacketLifecycle(PacketIds::MovePlayer);
    PC_CHECK(movePlayer.lifecycle == PacketLifecycle::Ignore);
    PC_CHECK(!movePlayer.isConfiguration());

    enum class MockPacketEnum : int {
        StartGame  = PacketIds::StartGame,
        Negative   = -1,
        OutOfRange = 70000,
    };
    PC_CHECK(describePacketLifecycle(MockPacketEnum::StartGame).lifecycle == PacketLifecycle::PreWorldHandshake);
    PC_CHECK(describePacketLifecycle(MockPacketEnum::Negative).lifecycle == PacketLifecycle::Timeline);
    PC_CHECK(describePacketLifecycle(MockPacketEnum::OutOfRange).lifecycle == PacketLifecycle::Timeline);

    PC_CHECK(packetLifecycleName(PacketLifecycle::Ignore) == "Ignore");
    PC_CHECK(packetLifecycleName(PacketLifecycle::PreWorldHandshake) == "PreWorldHandshake");
    PC_CHECK(packetLifecycleName(PacketLifecycle::SnapshotLatest) == "SnapshotLatest");
    PC_CHECK(packetLifecycleName(PacketLifecycle::SnapshotSequence) == "SnapshotSequence");
    PC_CHECK(packetLifecycleName(PacketLifecycle::Timeline) == "Timeline");

    PC_CHECK(shouldDropNativeServerPacketDuringReplay(PacketIds::FullChunkData));
    PC_CHECK(shouldDropNativeServerPacketDuringReplay(PacketIds::SubChunkPacket));
    PC_CHECK(shouldDropNativeServerPacketDuringReplay(PacketIds::MovePlayer));
    PC_CHECK(shouldDropNativeServerPacketDuringReplay(PacketIds::GameRulesChanged));
    PC_CHECK(!shouldDropNativeServerPacketDuringReplay(PacketIds::StartGame));
    PC_CHECK(!shouldDropNativeServerPacketDuringReplay(PacketIds::UpdateBlock));
    PC_CHECK(!shouldDropNativeServerPacketDuringReplay(PacketIds::ItemRegistryPacket));

    PC_CHECK(shouldDropClientToServerPacketDuringReplay(PacketIds::SubChunkRequestPacket));
    PC_CHECK(!shouldDropClientToServerPacketDuringReplay(PacketIds::FullChunkData));
}

struct TempArchivePathGuard {
    std::filesystem::path path;

    explicit TempArchivePathGuard(std::string_view stem) {
        auto const stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() / (std::string(stem) + "_" + std::to_string(stamp) + ".playback");
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }

    ~TempArchivePathGuard() {
        if (!path.empty()) {
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
    }

    TempArchivePathGuard(TempArchivePathGuard const&)            = delete;
    TempArchivePathGuard& operator=(TempArchivePathGuard const&) = delete;
};

void testMoveEntitiesV2Decode() {
    using namespace playback::core::action;
    using namespace playback::core::format;

    struct MoveEntitiesTestSink final : public IPlaybackActionSink {
        std::vector<EntityMoveSample> entityMoves;
        int                           nextTicks = 0;

        void onMoveEntities(std::span<EntityMoveSample const> samples) override {
            entityMoves.insert(entityMoves.end(), samples.begin(), samples.end());
        }
        void onNextTick() override { ++nextTicks; }
    };

    PlaybackSnapshotContext ctx{};
    ctx.dimensionId   = 0;
    ctx.dimensionName = "overworld";

    PlaybackChunkWriter writer;
    writer.writeHeader();
    writer.startSnapshot();
    writer.writeSnapshotContext(ctx);
    writer.endSnapshot();

    writer.startAction(ActionNames::MoveEntities);
    writer.stream().writeVarInt(0); // v2 marker
    writer.stream().writeVarInt(2); // entry count

    // Entry 0
    writer.stream().writeVarInt64(1001);
    writer.stream().writeFloat(12.5f);
    writer.stream().writeFloat(64.25f);
    writer.stream().writeFloat(-8.75f);
    writer.stream().writeFloat(-15.0f);
    writer.stream().writeFloat(90.5f);
    writer.stream().writeFloat(92.0f);
    writer.stream().writeFloat(88.5f);
    writer.stream().writeBool(true);

    // Entry 1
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

    std::string const chunkBytes = writer.popBuffer();

    PlaybackChunkReader reader;
    std::string         err;
    PC_CHECK(reader.open(chunkBytes, &err));

    MoveEntitiesTestSink snapSink;
    PC_CHECK(reader.readSnapshot(snapSink, &err));

    MoveEntitiesTestSink tickSink;
    bool                 reachedEnd = false;
    PC_CHECK(reader.readUntilNextTick(tickSink, reachedEnd, &err));
    PC_CHECK(!reachedEnd);
    PC_CHECK(tickSink.nextTicks == 1);
    PC_CHECK(tickSink.entityMoves.size() == 2);

    if (tickSink.entityMoves.size() == 2) {
        auto const& m0 = tickSink.entityMoves[0];
        PC_CHECK(m0.actorUniqueId == 1001);
        PC_CHECK(std::abs(m0.x - 12.5f) < 1e-6f);
        PC_CHECK(std::abs(m0.y - 64.25f) < 1e-6f);
        PC_CHECK(std::abs(m0.z - (-8.75f)) < 1e-6f);
        PC_CHECK(std::abs(m0.pitch - (-15.0f)) < 1e-6f);
        PC_CHECK(std::abs(m0.yaw - 90.5f) < 1e-6f);
        PC_CHECK(std::abs(m0.headYaw - 92.0f) < 1e-6f);
        PC_CHECK(std::abs(m0.bodyYaw - 88.5f) < 1e-6f);
        PC_CHECK(m0.onGround);
        PC_CHECK(!m0.isPlayer);

        auto const& m1 = tickSink.entityMoves[1];
        PC_CHECK(m1.actorUniqueId == -2002);
        PC_CHECK(std::abs(m1.x - (-1.0f)) < 1e-6f);
        PC_CHECK(std::abs(m1.y - 128.0f) < 1e-6f);
        PC_CHECK(std::abs(m1.z - 256.5f) < 1e-6f);
        PC_CHECK(std::abs(m1.pitch - 45.0f) < 1e-6f);
        PC_CHECK(std::abs(m1.yaw - (-180.0f)) < 1e-6f);
        PC_CHECK(std::abs(m1.headYaw - (-175.0f)) < 1e-6f);
        PC_CHECK(std::abs(m1.bodyYaw - (-170.0f)) < 1e-6f);
        PC_CHECK(!m1.onGround);
        PC_CHECK(!m1.isPlayer);
    }

    // Truncated v2 MoveEntities payload must fail cleanly.
    PlaybackChunkWriter badWriter;
    badWriter.writeHeader();
    badWriter.startSnapshot();
    badWriter.writeSnapshotContext(ctx);
    badWriter.endSnapshot();
    badWriter.startAction(ActionNames::MoveEntities);
    badWriter.stream().writeVarInt(0);
    badWriter.stream().writeVarInt(1);
    badWriter.stream().writeVarInt64(99);
    badWriter.stream().writeFloat(1.0f); // truncated before y..onGround
    badWriter.finishAction(ActionNames::MoveEntities);
    badWriter.writeNextTick();

    PlaybackChunkReader badReader;
    PC_CHECK(badReader.open(badWriter.popBuffer(), &err));
    MoveEntitiesTestSink badSnapSink;
    PC_CHECK(badReader.readSnapshot(badSnapSink, &err));
    MoveEntitiesTestSink badTickSink;
    PC_CHECK(!badReader.readUntilNextTick(badTickSink, reachedEnd, &err));
}

void testArchiveWriterReaderRoundTrip() {
    using namespace playback::core::format;
    using namespace playback::core::protocol;

    TempArchivePathGuard tempArchive("pb_roundtrip_test");

    PlaybackSnapshotContext initialCtx{};
    initialCtx.dimensionId        = 0;
    initialCtx.dimensionMinHeight = -64;
    initialCtx.dimensionMaxHeight = 320;
    initialCtx.x                  = 10.0f;
    initialCtx.y                  = 70.0f;
    initialCtx.z                  = -20.0f;
    initialCtx.yaw                = 45.0f;
    initialCtx.pitch              = 10.0f;
    initialCtx.cameraOffsetY      = 1.5f;
    initialCtx.fov                = 75.0f;
    initialCtx.hasView            = true;
    initialCtx.viewX              = 10.0f;
    initialCtx.viewY              = 70.0f;
    initialCtx.viewZ              = -20.0f;
    initialCtx.viewYaw            = 45.0f;
    initialCtx.viewPitch          = 10.0f;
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
    PC_CHECK(writer.isActive());

    // Configuration packets: SnapshotLatest overwrite, supersede check, and SnapshotSequence.
    writer.recordPacket(PacketIds::ItemRegistryPacket, "item_registry_v1");
    writer.recordPacket(PacketIds::ItemRegistryPacket, "item_registry_v2");
    writer.recordPacket(PacketIds::UpdateSoftEnum, "soft_enum_old");
    writer.recordPacket(PacketIds::AvailableCommands, "available_commands_new");
    writer.recordPacket(PacketIds::CraftingData, "crafting_seq_1");
    writer.recordPacket(PacketIds::CraftingData, "crafting_seq_2");

    // Duplicated FullChunkData (58) and SubChunkPacket (174) should deduplicate via XXH3.
    writer.recordPacket(PacketIds::FullChunkData, "level_chunk_alpha");
    writer.recordPacket(PacketIds::FullChunkData, "level_chunk_alpha");
    writer.recordPacket(PacketIds::FullChunkData, "level_chunk_beta");
    writer.recordPacket(PacketIds::SubChunkPacket, "sub_chunk_one");
    writer.recordPacket(PacketIds::SubChunkPacket, "sub_chunk_one");
    writer.recordPacket(PacketIds::SubChunkPacket, "sub_chunk_two");
    PC_CHECK(writer.levelChunkCacheCount() == 2);
    PC_CHECK(writer.subChunkCacheCount() == 2);

    writer.recordCreateLocalPlayer("local_player_payload");

    // 12 ticks at ticksPerChunk=5 -> chunk_0.bin (5), chunk_1.bin (5), chunk_2.bin (2).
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
    PC_CHECK(writer.totalTicks() == 12);

    playback::platform::common::LibzipArchive zip;
    std::string                               err;
    PC_CHECK(writer.finishAndSave(zip, tempArchive.path, &err));
    PC_CHECK(!writer.isActive());

    // Confirm chunk_0..2 exist and chunk_3 does not.
    PC_CHECK(zip.readEntry(tempArchive.path, "chunk_0.bin", 1024 * 1024, &err).has_value());
    PC_CHECK(zip.readEntry(tempArchive.path, "chunk_1.bin", 1024 * 1024, &err).has_value());
    PC_CHECK(zip.readEntry(tempArchive.path, "chunk_2.bin", 1024 * 1024, &err).has_value());
    PC_CHECK(!zip.readEntry(tempArchive.path, "chunk_3.bin", 1024 * 1024, nullptr).has_value());

    PlaybackArchiveReader reader;
    PC_CHECK(reader.open(zip, tempArchive.path, &err));
    PC_CHECK(reader.isOpen());
    PC_CHECK(reader.totalTicks() == 12);
    PC_CHECK(reader.meta().chunks.size() == 3);
    PC_CHECK(reader.meta().chunks.at("chunk_0.bin").duration == 5);
    PC_CHECK(reader.meta().chunks.at("chunk_1.bin").duration == 5);
    PC_CHECK(reader.meta().chunks.at("chunk_2.bin").duration == 2);

    // Load chunk 0 snapshot and verify config + cached chunks + local player.
    std::vector<ReplayPacketEvent> snapPackets;
    PlaybackSnapshotContext        snapCtx{};
    PC_CHECK(reader.loadChunkSnapshot(0, snapPackets, &snapCtx, &err));
    PC_CHECK(snapCtx.dimensionName == "overworld");

    bool                     hasItemRegV2   = false;
    bool                     hasItemRegV1   = false;
    bool                     hasSoftEnum    = false;
    bool                     hasAvailCmds   = false;
    bool                     hasLocalPlayer = false;
    std::vector<std::string> craftingPayloads;
    std::vector<std::string> levelChunkPayloads;
    std::vector<std::string> subChunkPayloads;

    for (auto const& pkt : snapPackets) {
        PC_CHECK(pkt.isSnapshot);
        if (pkt.isLocalPlayer) {
            hasLocalPlayer = (pkt.payload == "local_player_payload");
        } else if (pkt.packetId == PacketIds::ItemRegistryPacket) {
            if (pkt.payload == "item_registry_v2") hasItemRegV2 = true;
            if (pkt.payload == "item_registry_v1") hasItemRegV1 = true;
        } else if (pkt.packetId == PacketIds::UpdateSoftEnum) {
            hasSoftEnum = true;
        } else if (pkt.packetId == PacketIds::AvailableCommands) {
            if (pkt.payload == "available_commands_new") hasAvailCmds = true;
        } else if (pkt.packetId == PacketIds::CraftingData) {
            craftingPayloads.push_back(pkt.payload);
        } else if (pkt.packetId == PacketIds::FullChunkData) {
            levelChunkPayloads.push_back(pkt.payload);
        } else if (pkt.packetId == PacketIds::SubChunkPacket) {
            subChunkPayloads.push_back(pkt.payload);
        }
    }

    PC_CHECK(hasItemRegV2);
    PC_CHECK(!hasItemRegV1);
    PC_CHECK(!hasSoftEnum);
    PC_CHECK(hasAvailCmds);
    PC_CHECK(craftingPayloads == (std::vector<std::string>{"crafting_seq_1", "crafting_seq_2"}));
    PC_CHECK(levelChunkPayloads == (std::vector<std::string>{"level_chunk_alpha", "level_chunk_beta"}));
    PC_CHECK(subChunkPayloads == (std::vector<std::string>{"sub_chunk_one", "sub_chunk_two"}));
    PC_CHECK(hasLocalPlayer);

    // Step across chunk boundaries 0 -> 1 -> 2 for all 12 ticks.
    for (int expectedTick = 0; expectedTick < 12; ++expectedTick) {
        ReplayTickBatch batch;
        bool            reachedEnd = false;
        PC_CHECK(reader.readNextTick(batch, reachedEnd, &err));
        PC_CHECK(!reachedEnd);
        PC_CHECK(batch.tickIndex == expectedTick);
        PC_CHECK(!batch.packets.empty());
        PC_CHECK(batch.packets[0].packetId == PacketIds::UpdateBlock);
        PC_CHECK(batch.packets[0].payload == "block_tick_" + std::to_string(expectedTick));
        PC_CHECK(batch.localCamera.has_value());
        if (batch.localCamera.has_value()) {
            PC_CHECK(std::abs(batch.localCamera->viewX - (10.0f + static_cast<float>(expectedTick))) < 1e-5f);
            PC_CHECK(std::abs(batch.localCamera->fov - (75.0f + static_cast<float>(expectedTick) * 0.5f)) < 1e-5f);
        }
    }

    {
        ReplayTickBatch eofBatch;
        bool            reachedEnd = false;
        PC_CHECK(reader.readNextTick(eofBatch, reachedEnd, &err));
        PC_CHECK(reachedEnd);
    }

    // Forward seek into chunk 1 (tick 7).
    {
        std::vector<ReplayPacketEvent> seekPackets;
        PlaybackSnapshotContext        seekCtx{};
        PC_CHECK(reader.seekToTick(7, seekPackets, &seekCtx, &err));
        PC_CHECK(reader.currentTick() == 7);
        bool sawTick5Catchup = false;
        bool sawTick6Catchup = false;
        for (auto const& pkt : seekPackets) {
            if (!pkt.isSnapshot && pkt.packetId == PacketIds::UpdateBlock) {
                if (pkt.payload == "block_tick_5") sawTick5Catchup = true;
                if (pkt.payload == "block_tick_6") sawTick6Catchup = true;
            }
        }
        PC_CHECK(sawTick5Catchup);
        PC_CHECK(sawTick6Catchup);

        ReplayTickBatch nextBatch;
        bool            reachedEnd = false;
        PC_CHECK(reader.readNextTick(nextBatch, reachedEnd, &err));
        PC_CHECK(!reachedEnd);
        PC_CHECK(nextBatch.tickIndex == 7);
        PC_CHECK(!nextBatch.packets.empty() && nextBatch.packets[0].payload == "block_tick_7");
    }

    // Backward seek into chunk 0 (tick 2).
    {
        std::vector<ReplayPacketEvent> seekPackets;
        PlaybackSnapshotContext        seekCtx{};
        PC_CHECK(reader.seekToTick(2, seekPackets, &seekCtx, &err));
        PC_CHECK(reader.currentTick() == 2);
        bool sawTick0Catchup = false;
        bool sawTick1Catchup = false;
        for (auto const& pkt : seekPackets) {
            if (!pkt.isSnapshot && pkt.packetId == PacketIds::UpdateBlock) {
                if (pkt.payload == "block_tick_0") sawTick0Catchup = true;
                if (pkt.payload == "block_tick_1") sawTick1Catchup = true;
            }
        }
        PC_CHECK(sawTick0Catchup);
        PC_CHECK(sawTick1Catchup);

        ReplayTickBatch nextBatch;
        bool            reachedEnd = false;
        PC_CHECK(reader.readNextTick(nextBatch, reachedEnd, &err));
        PC_CHECK(!reachedEnd);
        PC_CHECK(nextBatch.tickIndex == 2);
        PC_CHECK(!nextBatch.packets.empty() && nextBatch.packets[0].payload == "block_tick_2");
    }

    reader.close();
    PC_CHECK(!reader.isOpen());
}

void testRealSamplePlaybackSmoke() {
    using namespace playback::core::format;
    using namespace playback::core::protocol;

    std::filesystem::path const samplePath("E:\\LeviInstances\\work\\pb-stage-b-mobile-ui\\sample_2620.playback");
    if (!std::filesystem::exists(samplePath)) {
        std::cout << "[PlaybackProtocolCodecTests] Skipping real sample smoke test (missing: " << samplePath.string()
                  << ")\n";
        return;
    }

    playback::platform::common::LibzipArchive zip;
    PlaybackArchiveReader                     reader;
    std::string                               err;
    if (!reader.open(zip, samplePath, &err)) {
        auto const headerProbe = zip.readEntry(samplePath, "chunk_0.bin", 256u * 1024u * 1024u, nullptr);
        if (err.find("PlaybackChunkReader:") != std::string::npos && headerProbe && headerProbe->size() >= 14
            && static_cast<uint8_t>((*headerProbe)[9]) == 0x02) {
            std::cout << "[PlaybackProtocolCodecTests] Skipping legacy pre-dictionary sample (" << samplePath.string()
                      << "): " << err << '\n';
            return;
        }
        std::cerr << "[PlaybackProtocolCodecTests] sample_2620 open err: " << err << '\n';
        PC_CHECK(false);
        return;
    }
    PC_CHECK(reader.isOpen());
    PC_CHECK(reader.totalTicks() == 169);

    std::vector<ReplayPacketEvent> snapPackets;
    PlaybackSnapshotContext        snapCtx{};
    bool const                     snapOk = reader.loadChunkSnapshot(0, snapPackets, &snapCtx, &err);
    if (!snapOk) {
        std::cerr << "[PlaybackProtocolCodecTests] sample_2620 loadChunkSnapshot err: " << err << '\n';
    }
    PC_CHECK(snapOk);
    PC_CHECK(!snapPackets.empty());

    std::size_t snapLevelChunks = 0;
    std::size_t snapSubChunks   = 0;
    std::size_t snapOther       = 0;
    for (auto const& pkt : snapPackets) {
        if (pkt.packetId == PacketIds::FullChunkData) {
            ++snapLevelChunks;
        } else if (pkt.packetId == PacketIds::SubChunkPacket) {
            ++snapSubChunks;
        } else {
            ++snapOther;
        }
    }
    PC_CHECK(snapLevelChunks + snapSubChunks > 0);
    PC_CHECK(snapOther > 0);

    int         ticksRead       = 0;
    std::size_t moveSamples     = 0;
    std::size_t timelinePackets = 0;
    std::size_t cameraSamples   = 0;
    while (true) {
        ReplayTickBatch batch;
        bool            reachedEnd = false;
        bool const      tickOk     = reader.readNextTick(batch, reachedEnd, &err);
        if (!tickOk) {
            std::cerr << "[PlaybackProtocolCodecTests] sample_2620 readNextTick err at tick " << ticksRead << ": "
                      << err << '\n';
            PC_CHECK(tickOk);
            break;
        }
        if (reachedEnd) {
            break;
        }
        ++ticksRead;
        moveSamples     += batch.entityMoves.size();
        timelinePackets += batch.packets.size();
        if (batch.localCamera.has_value()) {
            ++cameraSamples;
        }
    }
    PC_CHECK(ticksRead == 169);
    PC_CHECK(moveSamples > 0);

    std::vector<ReplayPacketEvent> seekPackets;
    PlaybackSnapshotContext        seekCtx{};
    bool const                     seekOk = reader.seekToTick(80, seekPackets, &seekCtx, &err);
    if (!seekOk) {
        std::cerr << "[PlaybackProtocolCodecTests] sample_2620 seekToTick(80) err: " << err << '\n';
    }
    PC_CHECK(seekOk);
    PC_CHECK(reader.currentTick() == 80);
    PC_CHECK(!seekPackets.empty());

    ReplayTickBatch tick80;
    bool            reachedEnd = false;
    PC_CHECK(reader.readNextTick(tick80, reachedEnd, &err));
    PC_CHECK(!reachedEnd);
    PC_CHECK(tick80.tickIndex == 80);

    std::cout << "[PlaybackProtocolCodecTests] sample_2620.playback: snapPackets=" << snapPackets.size()
              << " (levelChunks=" << snapLevelChunks << ", subChunks=" << snapSubChunks << ", other=" << snapOther
              << "), ticks=" << ticksRead << ", moveEntitiesSamples=" << moveSamples
              << ", timelinePackets=" << timelinePackets << ", cameraSamples=" << cameraSamples
              << ", seek80Packets=" << seekPackets.size() << '\n';
}

void testVersionWildcardAndBedrockWireSubChunkCodec() {
    using namespace playback::core::format;
    using namespace playback::core::protocol;

    // 1. Wildcard minor version parsing ("26.Nx")
    PC_CHECK(isGameVersionAtLeast("26.6x", 60));
    PC_CHECK(!isGameVersionAtLeast("26.5x", 60));
    PC_CHECK(isGameVersionAtLeast("26.4x", 40));
    PC_CHECK(!isGameVersionAtLeast("26.2x", 40));
    PC_CHECK(isGameVersionAtLeast("1.26.6x", 60));
    PC_CHECK(!isGameVersionAtLeast("1.26.5x", 60));
    PC_CHECK(isGameVersionAtLeast("26.60.1", 60));
    PC_CHECK(!isGameVersionAtLeast("26.51.0", 60));

    // 2. encodeMinimalAddPlayer 8-byte Cereal empty heldItem check ("Alex", total 119 bytes, bytes 67..74 == 0)
    {
        MinimalAddPlayerSpec spec;
        spec.name                            = "Alex";
        spec.runtimeId                       = kRecordedPlayerRuntimeId;
        spec.uniqueId                        = kRecordedPlayerUniqueId;
        spec.x                               = -526.24f;
        spec.y                               = 63.0f;
        spec.z                               = -125.23f;
        spec.pitch                           = 5.0f;
        spec.yaw                             = 120.0f;
        spec.headYaw                         = 120.0f;
        spec.gameType                        = 0;
        spec.includePassengerOfBlockOptional = true;

        std::string const encoded = encodeMinimalAddPlayer(spec);
        PC_CHECK(encoded.size() == 119u);
        if (encoded.size() >= 75u) {
            for (std::size_t off = 67u; off <= 74u; ++off) {
                PC_CHECK(static_cast<uint8_t>(encoded[off]) == 0x00u);
            }
        }
        auto const header = parseAddPlayerHeader(encoded);
        PC_CHECK(header.has_value());
        if (header) {
            PC_CHECK(header->name == "Alex");
            PC_CHECK(header->runtimeId == kRecordedPlayerRuntimeId);
            PC_CHECK(std::abs(header->x - (-526.24f)) < 1e-3f);
            PC_CHECK(std::abs(header->y - 63.0f) < 1e-3f);
            PC_CHECK(std::abs(header->z - (-125.23f)) < 1e-3f);
        }
    }

    // 3. SubChunkPacket + SubChunkRequestPacket wire round-trip
    {
        // Build a synthetic CerealOnly SubChunkPacket with 2 entries:
        // Entry 0: (dx=1, dy=-1, dz=2) with serialized data + 16-row heightMap + blobId
        // Entry 1: (dx=0, dy=4, dz=-3) with serialized data only (no heightMap, no blobId)
        ByteBuffer subPkt;
        subPkt.writeByte(0u); // cacheEnabled = false
        subPkt.writeVarInt(0);
        subPkt.writeUnsignedInt(static_cast<uint32_t>(int32_t{-33}));
        subPkt.writeUnsignedInt(static_cast<uint32_t>(int32_t{4}));
        subPkt.writeUnsignedInt(static_cast<uint32_t>(int32_t{-8}));
        subPkt.writeUnsignedVarInt(2u);

        // Entry 0
        subPkt.writeByte(static_cast<uint8_t>(int8_t{1}));
        subPkt.writeByte(static_cast<uint8_t>(int8_t{-1}));
        subPkt.writeByte(static_cast<uint8_t>(int8_t{2}));
        std::size_t const tail0Start = static_cast<std::size_t>(subPkt.getWritePointer());
        subPkt.writeByte(1u); // result = Success
        subPkt.writeByte(1u); // hasSerialized = true
        subPkt.writeString(std::string_view("\x09\x01\x02\x03\x04", 5));
        subPkt.writeByte(1u); // heightMapType = HasData
        subPkt.writeByte(1u); // hasHeightMap = true
        for (int row = 0; row < 16; ++row) {
            subPkt.writeString(std::string_view("\x10\x20", 2));
        }
        subPkt.writeByte(0u); // renderHeightMapType = NoData
        subPkt.writeByte(0u); // hasRenderHeightMap = false
        subPkt.writeByte(1u); // hasBlobId = true
        subPkt.writeUnsignedInt64(0x1122334455667788ull);
        std::size_t const tail0End = static_cast<std::size_t>(subPkt.getWritePointer());

        // Entry 1
        subPkt.writeByte(static_cast<uint8_t>(int8_t{0}));
        subPkt.writeByte(static_cast<uint8_t>(int8_t{4}));
        subPkt.writeByte(static_cast<uint8_t>(int8_t{-3}));
        std::size_t const tail1Start = static_cast<std::size_t>(subPkt.getWritePointer());
        subPkt.writeByte(1u); // result = Success
        subPkt.writeByte(1u); // hasSerialized = true
        subPkt.writeString(std::string_view("\xaa\xbb\xcc", 3));
        subPkt.writeByte(0u); // heightMapType
        subPkt.writeByte(0u); // hasHeightMap
        subPkt.writeByte(0u); // renderHeightMapType
        subPkt.writeByte(0u); // hasRenderHeightMap
        subPkt.writeByte(0u); // hasBlobId
        std::size_t const tail1End = static_cast<std::size_t>(subPkt.getWritePointer());

        std::string const expectedTail0(subPkt.view().substr(tail0Start, tail0End - tail0Start));
        std::string const expectedTail1(subPkt.view().substr(tail1Start, tail1End - tail1Start));

        std::vector<IndexedSubChunkEntry> indexed;
        PC_CHECK(parseSubChunkPacketEntries(subPkt.view(), indexed));
        PC_CHECK(indexed.size() == 2u);
        if (indexed.size() == 2u) {
            PC_CHECK((indexed[0].coord == SubChunkCoord{0, -32, 3, -6}));
            PC_CHECK(indexed[0].rawTailAfterOffset == expectedTail0);
            PC_CHECK((indexed[1].coord == SubChunkCoord{0, -33, 8, -11}));
            PC_CHECK(indexed[1].rawTailAfterOffset == expectedTail1);
        }

        // Truncated packet must fail cleanly without mutating output.
        std::vector<IndexedSubChunkEntry> badOut;
        PC_CHECK(!parseSubChunkPacketEntries(subPkt.view().substr(0, subPkt.view().size() - 1u), badOut));
        PC_CHECK(badOut.empty());

        std::unordered_map<SubChunkCoord, std::string, SubChunkCoordHash> index;
        for (auto const& e : indexed) {
            index.emplace(e.coord, e.rawTailAfterOffset);
        }

        // Decode CerealOnly SubChunkRequestPacket (MC 1.26.60+ offsets-before-centerPos) asking for 1 recorded coord +
        // 1 unrecorded coord
        ByteBuffer reqCereal;
        reqCereal.writeVarInt(0);
        reqCereal.writeUnsignedVarInt(2u);
        reqCereal.writeByte(static_cast<uint8_t>(int8_t{0})); // (-32, 3, -6) -> matched Entry 0
        reqCereal.writeByte(static_cast<uint8_t>(int8_t{-1}));
        reqCereal.writeByte(static_cast<uint8_t>(int8_t{0}));
        reqCereal.writeByte(static_cast<uint8_t>(int8_t{5})); // (-27, 6, -6) -> missing -> SuccessAllAir
        reqCereal.writeByte(static_cast<uint8_t>(int8_t{2}));
        reqCereal.writeByte(static_cast<uint8_t>(int8_t{0}));
        reqCereal.writeUnsignedInt(static_cast<uint32_t>(int32_t{-32}));
        reqCereal.writeUnsignedInt(static_cast<uint32_t>(int32_t{4}));
        reqCereal.writeUnsignedInt(static_cast<uint32_t>(int32_t{-6}));

        auto const decodedReq = decodeSubChunkRequestPacket(reqCereal.view());
        PC_CHECK(decodedReq.has_value());
        if (decodedReq) {
            PC_CHECK(decodedReq->dimension == 0);
            PC_CHECK(decodedReq->centerX == -32 && decodedReq->centerY == 4 && decodedReq->centerZ == -6);
            PC_CHECK(decodedReq->offsets.size() == 2u);

            std::size_t       matched  = 0;
            std::size_t       allAir   = 0;
            std::string const response = encodeSubChunkResponsePacket(
                decodedReq->dimension,
                decodedReq->centerX,
                decodedReq->centerY,
                decodedReq->centerZ,
                decodedReq->offsets,
                index,
                &matched,
                &allAir
            );
            PC_CHECK(matched == 1u && allAir == 1u);

            std::vector<IndexedSubChunkEntry> reparsed;
            PC_CHECK(parseSubChunkPacketEntries(response, reparsed));
            PC_CHECK(reparsed.size() == 2u);
            if (reparsed.size() == 2u) {
                PC_CHECK((reparsed[0].coord == SubChunkCoord{0, -32, 3, -6}));
                PC_CHECK(reparsed[0].rawTailAfterOffset == expectedTail0);
                PC_CHECK((reparsed[1].coord == SubChunkCoord{0, -27, 6, -6}));
                std::string const expectedAllAir("\x06\x00\x00\x00\x00\x00\x00", 7);
                PC_CHECK(reparsed[1].rawTailAfterOffset == expectedAllAir);
            }
        }

        // Exact 38-byte live MC 1.26.66.1 capture: dim=0, 8 offsets (2,-4,-3)..(2,3,-3), center=(-33,0,-8)
        std::string const liveCapture38(
            "\x00\x08"
            "\x02\xfc\xfd\x02\xfd\xfd\x02\xfe\xfd\x02\xff\xfd"
            "\x02\x00\xfd\x02\x01\xfd\x02\x02\xfd\x02\x03\xfd"
            "\xdf\xff\xff\xff\x00\x00\x00\x00\xf8\xff\xff\xff",
            38
        );
        auto const decodedLive = decodeSubChunkRequestPacket(liveCapture38);
        PC_CHECK(decodedLive.has_value());
        if (decodedLive) {
            PC_CHECK(decodedLive->dimension == 0);
            PC_CHECK(decodedLive->centerX == -33 && decodedLive->centerY == 0 && decodedLive->centerZ == -8);
            PC_CHECK(decodedLive->offsets.size() == 8u);
            if (decodedLive->offsets.size() == 8u) {
                PC_CHECK(
                    decodedLive->offsets[0].dx == 2 && decodedLive->offsets[0].dy == -4
                    && decodedLive->offsets[0].dz == -3
                );
                PC_CHECK(
                    decodedLive->offsets[7].dx == 2 && decodedLive->offsets[7].dy == 3
                    && decodedLive->offsets[7].dz == -3
                );
            }
        }

        // Secondary center-first Cereal layout fallback
        ByteBuffer reqCenterFirst;
        reqCenterFirst.writeVarInt(0);
        reqCenterFirst.writeUnsignedInt(static_cast<uint32_t>(int32_t{-32}));
        reqCenterFirst.writeUnsignedInt(static_cast<uint32_t>(int32_t{4}));
        reqCenterFirst.writeUnsignedInt(static_cast<uint32_t>(int32_t{-6}));
        reqCenterFirst.writeUnsignedVarInt(1u);
        reqCenterFirst.writeByte(static_cast<uint8_t>(int8_t{1}));
        reqCenterFirst.writeByte(static_cast<uint8_t>(int8_t{-2}));
        reqCenterFirst.writeByte(static_cast<uint8_t>(int8_t{3}));
        auto const decodedCenterFirst = decodeSubChunkRequestPacket(reqCenterFirst.view());
        PC_CHECK(decodedCenterFirst.has_value());
        if (decodedCenterFirst) {
            PC_CHECK(
                decodedCenterFirst->dimension == 0 && decodedCenterFirst->centerX == -32
                && decodedCenterFirst->centerY == 4 && decodedCenterFirst->centerZ == -6
            );
            PC_CHECK(decodedCenterFirst->offsets.size() == 1u);
        }

        // Decode legacy SubChunkRequestPacket layout too
        ByteBuffer reqLegacy;
        reqLegacy.writeVarInt(1);
        reqLegacy.writeVarInt(10);
        reqLegacy.writeVarInt(2);
        reqLegacy.writeVarInt(-5);
        reqLegacy.writeUnsignedInt(1u);
        reqLegacy.writeByte(static_cast<uint8_t>(int8_t{-1}));
        reqLegacy.writeByte(static_cast<uint8_t>(int8_t{3}));
        reqLegacy.writeByte(static_cast<uint8_t>(int8_t{2}));
        auto const decodedLegacy = decodeSubChunkRequestPacket(reqLegacy.view());
        PC_CHECK(decodedLegacy.has_value());
        if (decodedLegacy) {
            PC_CHECK(decodedLegacy->dimension == 1);
            PC_CHECK(decodedLegacy->centerX == 10 && decodedLegacy->centerY == 2 && decodedLegacy->centerZ == -5);
            PC_CHECK(decodedLegacy->offsets.size() == 1u);
            PC_CHECK(
                decodedLegacy->offsets[0].dx == -1 && decodedLegacy->offsets[0].dy == 3
                && decodedLegacy->offsets[0].dz == 2
            );
        }
    }
}

} // namespace

void runPlaybackProtocolCodecTests() {
    testChunkCacheCodecRoundTripAndErrors();
    testPlaybackChunkCodecRoundTripAndErrors();
    testPacketLifecycleAndIds();
    testMoveEntitiesV2Decode();
    testArchiveWriterReaderRoundTrip();
    testRealSamplePlaybackSmoke();
    testVersionWildcardAndBedrockWireSubChunkCodec();
    if (gProtocolCodecFailureCount != 0) {
        std::cerr << gProtocolCodecFailureCount << " PlaybackProtocolCodecTests failure(s)\n";
        std::exit(EXIT_FAILURE);
    }
}
